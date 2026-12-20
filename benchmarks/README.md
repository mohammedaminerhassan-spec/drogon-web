# drogon_bench

Reproducible benchmark driver for drogon-web. One binary, seven modes:
the five drogon targets (`server`, `client`, `wsclient`, `db`, `redis`)
plus the dedicated `ultrantor_server`/`ultrantor_client` pair.
Every mode prints `key=value` summary lines (throughput, latency
percentiles for network modes, peak RSS and CPU seconds on Linux) so
runs can be captured, diffed and published with the exact command used.

Benchmarks are only comparable under identical hardware, compiler,
payload, connection policy and load. There is no pass/fail threshold;
publish raw numbers with the commands that produced them.

## Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20 \
      -DDROGON_BUILD_BENCHMARKS=ON
cmake --build build --parallel --target drogon_bench
```

The server and client are separate processes on purpose: a client
sharing cores with the server measures contention, not the server.

## HTTP server throughput (drogon target)

Terminal 1:

```bash
./build/benchmarks/drogon_bench server --port=18080 --threads=4
```

Terminal 2:

```bash
./build/benchmarks/drogon_bench client --host=127.0.0.1 --port=18080 \
    --path=/json --requests=200000 --concurrency=100
```

Vary one dimension at a time: `--concurrency` (in-flight window),
`--path=/` (smallest response), `--path=/big --body-size=0` with
`--path=/big?bytes=65536`, and `--threads` on the server.

The `ultrantor_server` and `ultrantor_client` modes accept the same
`--host/--port/--path/--method/--body-size/--requests/--concurrency/
--loops/--timeout/--warmup/--threads` flags and drive the pure-ultrantor
HTTP server/client exercised by the TechEmpower-style CI jobs and the
FULL benchmark run.

## HTTP client throughput

Point `client` at any HTTP server with the same parameters. To compare
against nginx serving a static file:

```bash
# nginx on 8080 serving /usr/share/nginx/html/index.html as /
./build/benchmarks/drogon_bench client --host=127.0.0.1 --port=8080 \
    --path=/ --requests=200000 --concurrency=100
```

## Media upload

```bash
./build/benchmarks/drogon_bench client --host=127.0.0.1 --port=18080 \
    --method=POST --path=/upload --body-size=1048576 \
    --requests=2000 --concurrency=20
```

The bench server accepts bodies up to 256 MiB and replies with the
received byte count; the client counts any non-200 reply as an error.

## WebSocket

```bash
./build/benchmarks/drogon_bench wsclient --host=127.0.0.1 --port=18080 \
    --path=/echo --clients=20 --messages=5000
```

Ping-pong per connection: the next message is sent only after the echo
of the previous one, so latency is round-trip per message.

## SQLite database

```bash
./build/benchmarks/drogon_bench db --file=bench.db --ops=50000
```

Reports three separate phases: synchronous single-row inserts,
primary-key selects, and transactional batch inserts (1000/batch).

## Redis

Needs a running Redis (`redis-server --daemonize yes` for a local run):

```bash
./build/benchmarks/drogon_bench redis --host=127.0.0.1 --port=6379 --ops=50000
```

Reports SET and GET throughput through the synchronous client API
(4 pooled connections). If Redis support was not compiled in, the mode
prints a `skipped` line and exits successfully.

## Memory and CPU

Each client/db/redis run ends with `*.peak_rss_kb` (process peak RSS)
and `*.cpu_seconds` from `getrusage`. For the server, watch its RSS/CPU
with your usual tools while the client runs, or read
`/proc/<server pid>/status` (`VmHWM`) afterwards.

## Full benchmark reruns (GitHub Actions)

A push whose head commit message starts with `[full-benchmark]` and
that touches a CI trigger path (e.g. `benchmarks/**`) runs the
marker-gated `FULL drogon_bench run` and `drogon_bench ASan upload
diagnosis` jobs in `.github/workflows/drogon-web-ci.yml`, alongside the
permanent build/test jobs. Publish the raw `key=value` lines from the
run log with the exact commands above; numbers are only comparable
under identical runner hardware.

Rerun requested 2026-12-16 after vendoring `ultrantor/` in-tree
(single-repo layout, no submodule checkout) to confirm the full suite
still passes and to record fresh numbers for that layout.

## Recorded numbers and external reference (December 2026)

GitHub Actions run 50295123268 (commit `5e3d187`, shared 4-core
`ubuntu-latest`, client and server on the same box, loopback) recorded:

| Workload | Throughput | p50 | p99 | Errors |
|---|---|---|---|---|
| GET /json conc=50 | 263,236 rps | 66 us | 1,711 us | 0 |
| GET /json conc=200 | 260,203 rps | 361 us | 4,175 us | 0 |
| GET /json conc=1000 | 230,705 rps | 4,111 us | 9,824 us | 0 |
| GET / (smallest) | 262,734 rps | 332 us | 4,439 us | 0 |
| GET /big 64 KiB | 50,793 rps (~3.33 GB/s) | 967 us | 2,269 us | 0 |
| POST /upload 1 MiB | 4,324 rps (~4.54 GB/s) | 1,963 us | 6,009 us | 0 |
| POST /upload 64 KiB | 56,335 rps (~3.69 GB/s) | 608 us | 3,312 us | 0 |
| POST /echo 1 KiB | 250,190 rps | 140 us | 3,051 us | 0 |
| WebSocket (20 x 60000) | 198,129 msg/s | 97 us | 206 us | 0 |
| SQLite insert / select / tx-batch | 85,184 / 137,078 / 129,083 ops/s | - | - | 0 |
| Redis SET / GET | 19,272 / 19,543 ops/s | - | - | 0 |

Reference figures supplied for 2026 (TechEmpower-style dedicated-harness
runs, **not** the same hardware or load policy as the numbers above):

- Single query, round 23: leader `drogon` at ~2.45 M req/s (100%), followed
  by `phlox` ~2.35 M (96%), `uWebSockets.js` ~2.02 M (94%), `lily`
  ~1.91 M (86%), `actix-web` ~1.83 M (86%), `axum` ~1.58 M (75%),
  `fastify` ~1.32 M (68%).
- Pipeline QPS: `c++ (cinatra)` 6,777,495 versus `rust` 4,256,619.

Reading: on raw req/s these external harness numbers are roughly 8-26x
the loopback numbers above, so a direct ranking is not scientifically
valid. The only defensible statement is that this framework belongs to
the `drogon` C++ lineage that leads the cited single-query chart; it has
not been entered in that round, and no same-hardware head-to-head run has
been performed. Publish the table above with its runner context, not as
a world ranking.
