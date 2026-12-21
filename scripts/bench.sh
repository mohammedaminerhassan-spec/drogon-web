#!/usr/bin/env bash
# Fair multi-framework HTTP benchmark (Drogon, Actix Web, ntex, Proa, cinatra).
# Every server is measured on the same machine, one at a time, against the same
# wrk load and the same endpoints. RAM/CPU are sampled from /proc while the
# load runs.
set -euo pipefail

# Local API keys (.env is git-ignored; CI passes them as secrets).
if [[ -f .env ]]; then
    set -a
    # shellcheck disable=SC1091
    . ./.env
    set +a
fi

HOST=${HOST:-127.0.0.1}
PORT=${PORT:-8080}
DURATION=${DURATION:-20s}
WARMUP=${WARMUP:-5s}
CONNECTIONS=${CONNECTIONS:-100}
THREADS=${THREADS:-2}
RESULTS=${RESULTS:-results}

SERVERS=(
    "drogon:${DROGON_BIN:-build/drogon_bench_server}"
    "actix:${ACTIX_BIN:-actix-server/target/release/actix-bench-server}"
    "ntex:${NTEX_BIN:-actix-server/target/release/ntex-bench-server}"
    "proa:${PROA_BIN:-actix-server/target/release/proa-bench-server}"
    "cinatra:${CINATRA_BIN:-build/cinatra_bench_server}"
)

read -r -a ENDPOINTS <<< "${ENDPOINTS:-/hello /json /echo?q=benchmark_parameter}"

mkdir -p "$RESULTS"

wait_for_port() { # $1 = pid
    local pid=$1
    for _ in $(seq 1 300); do
        kill -0 "$pid" 2>/dev/null || return 1
        if (exec 3<>"/dev/tcp/$HOST/$PORT") 2>/dev/null; then
            return 0
        fi
        sleep 0.1
    done
    return 1
}

sample_resources() { # $1 = pid, $2 = csv output
    echo "rss_kb,cpu_pct" >"$2"
    local prev_ticks="" ticks rss
    while kill -0 "$1" 2>/dev/null; do
        sleep 1
        kill -0 "$1" 2>/dev/null || break
        ticks=$(awk '{print $14 + $15}' "/proc/$1/stat" 2>/dev/null || echo "")
        rss=$(awk '/VmRSS/ {print $2}' "/proc/$1/status" 2>/dev/null || echo "")
        if [[ -n "$prev_ticks" && -n "$ticks" ]]; then
            # 1 s interval and 100 clock ticks/s => delta ticks == % of one core
            echo "${rss:-0},$((ticks - prev_ticks))" >>"$2"
        fi
        prev_ticks=$ticks
    done
}

BENCH_PID=""
BENCH_SAMPLER=""

start_server() { # $1 = name, $2 = binary
    local name=$1 bin=$2
    local log="$RESULTS/$name-server.log"
    "$bin" >"$log" 2>&1 &
    BENCH_PID=$!
    if ! wait_for_port "$BENCH_PID"; then
        echo "ERROR: $name failed to start on $HOST:$PORT; log follows:" >&2
        cat "$log" >&2 || true
        kill "$BENCH_PID" 2>/dev/null || true
        exit 1
    fi
    sample_resources "$BENCH_PID" "$RESULTS/$name-resources.csv" &
    BENCH_SAMPLER=$!
}

stop_server() {
    kill "$BENCH_PID" 2>/dev/null || true
    wait "$BENCH_PID" 2>/dev/null || true
    kill "$BENCH_SAMPLER" 2>/dev/null || true
    wait "$BENCH_SAMPLER" 2>/dev/null || true
}

declare -A RPS AVG P99 RSS CPU ERRORS
MEASURED=""

idx=0
for ep in "${ENDPOINTS[@]}"; do
    idx=$((idx + 1))
    for pair in "${SERVERS[@]}"; do
        name=${pair%%:*}
        bin=${pair#*:}
        if [[ ! -x "$bin" ]]; then
            echo "skip $name ($bin not built)" >&2
            continue
        fi
        key="$name-$idx"
        if [[ "$idx" -eq 1 ]]; then
            MEASURED="$MEASURED $name"
        fi

        start_server "$name" "$bin"
        wrk -t"$THREADS" -c"$CONNECTIONS" -d"$WARMUP" "http://$HOST:$PORT$ep" >/dev/null 2>&1 || true
        wrk -t"$THREADS" -c"$CONNECTIONS" -d"$DURATION" --latency "http://$HOST:$PORT$ep" \
            >"$RESULTS/$name-wrk-$idx.txt"
        stop_server

        RPS[$key]=$(awk '/Requests\/sec:/ {print $2}' "$RESULTS/$name-wrk-$idx.txt")
        AVG[$key]=$(awk '/^ *Latency +[0-9]/ {print $2; exit}' "$RESULTS/$name-wrk-$idx.txt")
        P99[$key]=$(awk '$1 == "99%" {print $2}' "$RESULTS/$name-wrk-$idx.txt")
        RSS[$key]=$(awk -F, 'NR > 1 && $1 + 0 > m {m = $1 + 0} END {print m + 0}' "$RESULTS/$name-resources.csv")
        CPU[$key]=$(awk -F, 'NR > 1 {s += $2; n++} END {printf "%.0f", n ? s / n : 0}' "$RESULTS/$name-resources.csv")
        ERRORS[$key]=$(awk '/Non-2xx or 3xx responses:/ {print $NF}' "$RESULTS/$name-wrk-$idx.txt")
        echo "$name $ep: ${RPS[$key]} req/s, p99 ${P99[$key]}, non-2xx ${ERRORS[$key]:-0}"
    done
done

summary="$RESULTS/summary.md"
{
    echo "## HTTP framework benchmark"
    echo
    echo "Machine: \`$(uname -srm)\`, $(nproc) vCPU"
    echo
    echo "Load: \`wrk -t$THREADS -c$CONNECTIONS -d$DURATION\` (after ${WARMUP} warmup), keep-alive HTTP/1.1"
    echo
    echo "| Endpoint | Server | Requests/sec | Latency avg | Latency p99 | Peak RSS | Avg CPU | Non-2xx |"
    echo "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |"
    idx=0
    for ep in "${ENDPOINTS[@]}"; do
        idx=$((idx + 1))
        for name in $MEASURED; do
            key="$name-$idx"
            rss_mb=$(( ${RSS[$key]:-0} / 1024 ))
            printf "| \`%s\` | %s | %s | %s | %s | %s MB | %s%% | %s |\n" \
                "$ep" "$name" "${RPS[$key]:-n/a}" "${AVG[$key]:-n/a}" "${P99[$key]:-n/a}" \
                "$rss_mb" "${CPU[$key]:-0}" "${ERRORS[$key]:-0}"
        done
    done
} | tee "$summary"

if [[ -n "${GITHUB_STEP_SUMMARY:-}" ]]; then
    cat "$summary" >>"$GITHUB_STEP_SUMMARY"
fi
