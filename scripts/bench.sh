#!/usr/bin/env bash
# Fair multi-framework HTTP benchmark (ultrantor, Drogon, Actix Web, ntex,
# Proa, cinatra).
# - Isolates wrk and server CPUs via taskset when >= 4 vCPUs are available so
#   the client and server stop contending on the same cores.
# - Runs an HTTP status sanity check before measuring each server/endpoint.
# - Samples RAM/CPU strictly during the measured window (after warmup) using
#   monotonic timestamps and CLK_TCK for accurate CPU% and Peak RSS.
# - Reports RPS, RPS/core, Avg/P99 latency, Peak RSS (0.1 MB), Avg CPU,
#   Non-2xx responses, and Socket errors.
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
    "ultrantor:${ULTRANTOR_BIN:-build/ultrantor_bench_server}:epoll"
    "ultrantor-uring:${ULTRANTOR_BIN:-build/ultrantor_bench_server}:uring"
    "drogon:${DROGON_BIN:-build/drogon_bench_server}:epoll"
    "drogon-uring:${DROGON_BIN:-build/drogon_bench_server}:uring"
    "actix:${ACTIX_BIN:-actix-server/target/release/actix-bench-server}:default"
    "ntex:${NTEX_BIN:-actix-server/target/release/ntex-bench-server}:default"
    "proa:${PROA_BIN:-actix-server/target/release/proa-bench-server}:default"
    "cinatra:${CINATRA_BIN:-build/cinatra_bench_server}:default"
)

NCPUS=$(nproc 2>/dev/null || echo 1)
CLK_TCK=$(getconf CLK_TCK 2>/dev/null || echo 100)
USE_TASKSET=0
WRK_CPUS=""
SERVER_CPUS=""
SERVER_THREADS="${BENCH_THREADS:-$THREADS}"
if [[ "$NCPUS" -ge 4 ]] && command -v taskset >/dev/null 2>&1; then
    USE_TASKSET=1
    WRK_CPUS="${WRK_CPUS_OVERRIDE:-0,1}"
    SERVER_CPUS="${SERVER_CPUS_OVERRIDE:-2,3}"
    if [[ -z "${BENCH_THREADS:-}" ]]; then
        SERVER_THREADS=2
    fi
fi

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

read_proc_stat() { # $1 = pid -> prints "<ticks> <rss_kb> <ns>"
    local pid=$1
    local ticks rss ns
    # Strip through ") " so process names containing spaces never shift fields.
    # After ") ", field 12 is utime ($14 overall) and field 13 is stime ($15).
    ticks=$(awk -F') ' 'NF >= 2 { split($2, f, " "); print f[12] + f[13] }' "/proc/$pid/stat" 2>/dev/null || echo "-")
    rss=$(awk '/VmRSS:/ {print $2}' "/proc/$pid/status" 2>/dev/null || echo "0")
    ns=$(date +%s%N 2>/dev/null || echo "0")
    echo "${ticks:--} ${rss:-0} ${ns:-0}"
}

sample_resources() { # $1 = pid, $2 = csv output
    echo "rss_kb,cpu_pct" >"$2"
    local prev_ticks="" prev_ns="" ticks rss ns dt_ns d_ticks cpu_pct
    read -r prev_ticks rss prev_ns < <(read_proc_stat "$1")
    while kill -0 "$1" 2>/dev/null; do
        sleep 1
        kill -0 "$1" 2>/dev/null || break
        read -r ticks rss ns < <(read_proc_stat "$1")
        if [[ "$prev_ticks" =~ ^[0-9]+$ && "$ticks" =~ ^[0-9]+$ && "$ns" =~ ^[0-9]+$ && "$prev_ns" =~ ^[0-9]+$ && "$ns" -gt "$prev_ns" ]]; then
            dt_ns=$((ns - prev_ns))
            d_ticks=$((ticks - prev_ticks))
            # cpu_pct = (d_ticks / CLK_TCK) / (dt_ns / 1e9) * 100
            cpu_pct=$(awk -v dt="$dt_ns" -v tk="$d_ticks" -v hz="$CLK_TCK" \
                'BEGIN { printf "%.1f", (tk * 1e11) / (hz * dt) }')
            echo "${rss:-0},${cpu_pct}" >>"$2"
        fi
        prev_ticks=$ticks
        prev_ns=$ns
    done
}

check_endpoint_status() { # $1 = endpoint -> prints HTTP status code or "err"
    local ep=$1
    if command -v curl >/dev/null 2>&1; then
        curl -sS -m 5 -o /dev/null -w "%{http_code}" "http://$HOST:$PORT$ep" 2>/dev/null || echo "err"
    else
        echo "skip"
    fi
}

BENCH_PID=""
BENCH_SAMPLER=""

start_server() { # $1 = name, $2 = binary, $3 = mode
    local name=$1 bin=$2 mode=$3
    local log="$RESULTS/$name-server.log"
    local -a prefix=()
    if [[ "$USE_TASKSET" -eq 1 ]]; then
        prefix=(taskset -c "$SERVER_CPUS")
    fi
    local -a env_args=("BENCH_THREADS=$SERVER_THREADS")
    if [[ "$mode" == "epoll" ]]; then
        env_args+=("ULTRANTOR_USE_IO_URING=0")
    elif [[ "$mode" == "uring" ]]; then
        env_args+=("ULTRANTOR_USE_IO_URING=1" "ULTRANTOR_IO_URING_SINGLE_ISSUER=1" "ULTRANTOR_IO_URING_RECV_MULTISHOT=1")
    fi
    env "${env_args[@]}" ${prefix[@]+"${prefix[@]}"} "$bin" >"$log" 2>&1 &
    BENCH_PID=$!
    if ! wait_for_port "$BENCH_PID"; then
        echo "ERROR: $name failed to start on $HOST:$PORT; log follows:" >&2
        cat "$log" >&2 || true
        kill "$BENCH_PID" 2>/dev/null || true
        exit 1
    fi
}

start_sampler() { # $1 = csv output
    sample_resources "$BENCH_PID" "$1" &
    BENCH_SAMPLER=$!
}

stop_sampler() {
    if [[ -n "$BENCH_SAMPLER" ]]; then
        kill "$BENCH_SAMPLER" 2>/dev/null || true
        wait "$BENCH_SAMPLER" 2>/dev/null || true
        BENCH_SAMPLER=""
    fi
}

stop_server() {
    stop_sampler
    if [[ -n "$BENCH_PID" ]]; then
        kill "$BENCH_PID" 2>/dev/null || true
        wait "$BENCH_PID" 2>/dev/null || true
        BENCH_PID=""
    fi
}

trap stop_server EXIT

declare -A RPS RPS_CORE AVG P99 RSS CPU ERRORS SOCKERR STATUS_CODE
MEASURED=""

idx=0
for ep in "${ENDPOINTS[@]}"; do
    idx=$((idx + 1))
    for entry in "${SERVERS[@]}"; do
        IFS=':' read -r name bin mode <<< "$entry"
        if [[ ! -x "$bin" ]]; then
            echo "skip $name ($bin not built)" >&2
            continue
        fi
        key="$name-$idx"
        if [[ "$idx" -eq 1 ]]; then
            MEASURED="$MEASURED $name"
        fi

        local_wrk=(wrk)
        if [[ "$USE_TASKSET" -eq 1 ]]; then
            local_wrk=(taskset -c "$WRK_CPUS" wrk)
        fi
        res_csv="$RESULTS/$name-resources-$idx.csv"
        wrk_txt="$RESULTS/$name-wrk-$idx.txt"

        start_server "$name" "$bin" "$mode"
        STATUS_CODE[$key]=$(check_endpoint_status "$ep")
        if [[ "${STATUS_CODE[$key]}" != "200" && "${STATUS_CODE[$key]}" != "skip" ]]; then
            echo "WARN: $name $ep returned HTTP ${STATUS_CODE[$key]} (expected 200)" >&2
        fi
        "${local_wrk[@]}" -t"$THREADS" -c"$CONNECTIONS" -d"$WARMUP" "http://$HOST:$PORT$ep" >/dev/null 2>&1 || true

        # Sample strictly during the measured wrk run (exclude startup/warmup).
        start_sampler "$res_csv"
        "${local_wrk[@]}" -t"$THREADS" -c"$CONNECTIONS" -d"$DURATION" --latency "http://$HOST:$PORT$ep" \
            >"$wrk_txt"
        stop_sampler
        stop_server

        RPS[$key]=$(awk '/Requests\/sec:/ {print $2; found=1} END {if (!found) print "0"}' "$wrk_txt")
        AVG[$key]=$(awk '/^ *Latency +[0-9]/ {print $2; found=1; exit} END {if (!found) print "n/a"}' "$wrk_txt")
        P99[$key]=$(awk '$1 == "99%" {print $2; found=1} END {if (!found) print "n/a"}' "$wrk_txt")
        RSS[$key]=$(awk -F, 'NR > 1 && $1 + 0 > m {m = $1 + 0} END {print m + 0}' "$res_csv")
        CPU[$key]=$(awk -F, 'NR > 1 {s += $2; n++} END {printf "%.1f", n ? s / n : 0}' "$res_csv")
        RPS_CORE[$key]=$(awk -v r="${RPS[$key]}" -v c="${CPU[$key]}" \
            'BEGIN { if (c + 0 > 0) printf "%.0f", r / (c / 100.0); else print "n/a" }')
        ERRORS[$key]=$(awk '/Non-2xx or 3xx responses:/ {print $NF; found=1} END {if (!found) print "0"}' "$wrk_txt")
        SOCKERR[$key]=$(awk '/Socket errors:/ {print $0; found=1} END {if (!found) print "0"}' "$wrk_txt" \
            | sed 's/^ *Socket errors: //')

        echo "$name $ep [HTTP ${STATUS_CODE[$key]}]: ${RPS[$key]} req/s (${RPS_CORE[$key]}/core), avg ${AVG[$key]}, p99 ${P99[$key]}, cpu ${CPU[$key]}%, non-2xx ${ERRORS[$key]}"
    done
done

summary="$RESULTS/summary.md"
{
    echo "## HTTP framework benchmark"
    echo
    echo "Machine: \`$(uname -srm)\`, ${NCPUS} vCPU (CLK_TCK=${CLK_TCK})"
    echo
    echo "Load: \`wrk -t$THREADS -c$CONNECTIONS -d$DURATION\` (after ${WARMUP} warmup), keep-alive HTTP/1.1"
    if [[ "$USE_TASKSET" -eq 1 ]]; then
        echo
        echo "CPU pinning: wrk on \`$WRK_CPUS\`, server on \`$SERVER_CPUS\` (\`BENCH_THREADS=$SERVER_THREADS\`)"
    fi
    if [[ -n "${BENCH_NOTES:-}" ]]; then
        echo
        echo "Notes: ${BENCH_NOTES}"
    fi
    echo
    echo "| Endpoint | Server | HTTP | Requests/sec | RPS/core | Latency avg | Latency p99 | Peak RSS | Avg CPU | Non-2xx | Socket err |"
    echo "| --- | --- | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |"
    idx=0
    for ep in "${ENDPOINTS[@]}"; do
        idx=$((idx + 1))
        for name in $MEASURED; do
            key="$name-$idx"
            rss_mb=$(awk -v k="${RSS[$key]:-0}" 'BEGIN { printf "%.1f", k / 1024.0 }')
            printf "| \`%s\` | %s | %s | %s | %s | %s | %s | %s MB | %s%% | %s | %s |\n" \
                "$ep" "$name" "${STATUS_CODE[$key]:-n/a}" "${RPS[$key]:-n/a}" \
                "${RPS_CORE[$key]:-n/a}" "${AVG[$key]:-n/a}" "${P99[$key]:-n/a}" \
                "$rss_mb" "${CPU[$key]:-0}" "${ERRORS[$key]:-0}" "${SOCKERR[$key]:-0}"
        done
    done
} | tee "$summary"

if [[ -n "${GITHUB_STEP_SUMMARY:-}" ]]; then
    cat "$summary" >>"$GITHUB_STEP_SUMMARY"
fi
