#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-$SCRIPT_DIR/build}"
BIN="$BUILD_DIR/drogon_bench"
PREFIX="${PREFIX:-/usr/local}"
PORT="${PORT:-8080}"
SERVER_THREADS="${SERVER_THREADS:-}"
BENCH_PATH="${BENCH_PATH:-/}"
BENCH_DURATION="${BENCH_DURATION:-10s}"
WARMUP_DURATION="${WARMUP_DURATION:-5s}"
WRK_THREADS="${WRK_THREADS:-4}"
WRK_CONNECTIONS="${WRK_CONNECTIONS:-100}"
HEY_REQUESTS="${HEY_REQUESTS:-100000}"
SMOKE_ONLY="${SMOKE_ONLY:-0}"
BASE="http://127.0.0.1:$PORT"

SERVER_PID=""
cleanup() {
  if [ -n "${SERVER_PID:-}" ]; then
    kill "$SERVER_PID" 2>/dev/null || true
    wait "$SERVER_PID" 2>/dev/null || true
    SERVER_PID=""
  fi
}
trap cleanup EXIT

echo "=== drogon_bench capture (copy into the stage report) ==="
echo "date_utc: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
echo "host: $(hostname 2>/dev/null || echo unknown)"
uname -a
NPROC="$(nproc 2>/dev/null || echo unknown)"
echo "nproc: $NPROC"
lscpu 2>/dev/null | head -n 20 || true
echo "PREFIX=$PREFIX"
echo "PORT=$PORT SERVER_THREADS=${SERVER_THREADS:-hardware_concurrency}"
echo "BENCH_PATH=$BENCH_PATH BENCH_DURATION=$BENCH_DURATION WARMUP_DURATION=$WARMUP_DURATION"
echo "WRK_THREADS=$WRK_THREADS WRK_CONNECTIONS=$WRK_CONNECTIONS HEY_REQUESTS=$HEY_REQUESTS SMOKE_ONLY=$SMOKE_ONLY"
echo "BUILD_DIR=$BUILD_DIR"

case "$NPROC" in
  ''|*[!0-9]*) BUILD_JOBS=1 ;;
  *) BUILD_JOBS="$NPROC" ;;
esac

mkdir -p "$BUILD_DIR"
cmake -S "$SCRIPT_DIR" -B "$BUILD_DIR" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$PREFIX"
cmake --build "$BUILD_DIR" -j "$BUILD_JOBS"
test -x "$BIN"

SERVER_LOG="$BUILD_DIR/server.log"
if [ -n "$SERVER_THREADS" ]; then
  (cd "$SCRIPT_DIR" && exec "$BIN" "$PORT" "$SERVER_THREADS") >"$SERVER_LOG" 2>&1 &
else
  (cd "$SCRIPT_DIR" && exec "$BIN" "$PORT") >"$SERVER_LOG" 2>&1 &
fi
SERVER_PID=$!

ready=0
for _ in $(seq 1 100); do
  if ! kill -0 "$SERVER_PID" 2>/dev/null; then
    echo "server exited early; log follows:" >&2
    cat "$SERVER_LOG" >&2 || true
    exit 1
  fi
  if curl -fsS "$BASE/health" >/dev/null 2>&1; then
    ready=1
    break
  fi
  sleep 0.2
done
if [ "$ready" != "1" ]; then
  echo "server did not become healthy; log follows:" >&2
  cat "$SERVER_LOG" >&2 || true
  exit 1
fi
echo "--- server log ---"
cat "$SERVER_LOG"

echo "--- curl smoke ---"
printf 'GET /          : '; curl -fsS "$BASE/"; echo
printf 'GET /health    : '; curl -fsS "$BASE/health"; echo
printf 'GET /json      : '; curl -fsS "$BASE/json"; echo
printf 'POST /json-echo: '
curl -fsS -X POST -H 'Content-Type: application/json' \
  --data '{"hello":"world"}' "$BASE/json-echo"; echo
printf 'GET /static    :\n'; curl -fsS "$BASE/static"

bad_status="$(curl -sS -o /dev/null -w '%{http_code}' -X POST \
  -H 'Content-Type: application/json' --data 'not-json' "$BASE/json-echo")"
if [ "$bad_status" != "400" ]; then
  echo "POST /json-echo with invalid JSON: expected HTTP 400, got $bad_status" >&2
  exit 1
fi
echo "POST /json-echo invalid JSON -> HTTP 400 (expected)"
echo "note: WS /ws-echo not exercised by curl/wrk/hey; use a WebSocket client (README.md)"

if [ "$SMOKE_ONLY" = "1" ]; then
  echo "SMOKE_ONLY=1: skipping load client"
elif command -v wrk >/dev/null 2>&1; then
  echo "--- wrk warmup (discarded): -t$WRK_THREADS -c$WRK_CONNECTIONS -d$WARMUP_DURATION $BASE$BENCH_PATH ---"
  wrk -t"$WRK_THREADS" -c"$WRK_CONNECTIONS" -d"$WARMUP_DURATION" --latency "$BASE$BENCH_PATH" >/dev/null
  echo "--- wrk measured: -t$WRK_THREADS -c$WRK_CONNECTIONS -d$BENCH_DURATION --latency $BASE$BENCH_PATH ---"
  wrk -t"$WRK_THREADS" -c"$WRK_CONNECTIONS" -d"$BENCH_DURATION" --latency "$BASE$BENCH_PATH"
elif command -v hey >/dev/null 2>&1; then
  echo "note: hey fallback is request-count based, not duration based; keep -n/-c identical across frameworks"
  echo "--- hey measured: -n$HEY_REQUESTS -c$WRK_CONNECTIONS $BASE$BENCH_PATH ---"
  hey -n "$HEY_REQUESTS" -c "$WRK_CONNECTIONS" "$BASE$BENCH_PATH"
else
  echo "no wrk or hey found: smoke only. Install wrk (preferred) and re-run."
fi

echo "=== done: copy the capture header and results above into the stage report ==="
