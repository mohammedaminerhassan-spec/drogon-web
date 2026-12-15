# drogon-web — Test and Benchmark Results Record

Last updated: 2026-12-15
Code tip: `c93fe92` (Batch B4-3, on `main` and `codex/drogonx-runtime-foundation`)
CI run: drogon-web-ci #66 (all jobs green), main promotion run #57+ (see below)

## How to read this document (honesty rules)

- All benchmark numbers come from the shared GitHub `ubuntu-latest` runners
  (4 cores, client and server on the same box, loopback). They are
  **indicative only**: run-to-run variance is large (see the historical
  table). No superiority claim versus Actix, Axum, or nginx is made from
  these numbers.
- A publishable comparison needs dedicated hardware, a separate client
  machine, and identical workloads. Use the `drogon_bench-linux-x64`
  artifact from any successful drogon-web-ci run (or build `drogon_bench`
  yourself) and run the same recipes against Actix/Axum/nginx on the
  same host. See `benchmarks/README.md`.
- Tests and warnings below are exact records of the cited CI run.

## CI jobs (run #66, commit `c93fe92`)

| Job | Result |
|---|---|
| Linux Release build and phase3_tests | success |
| ASan/UBSan build and tests (permanent) | success |
| libFuzzer smoke (permanent) | success |
| drogon_bench build and loopback smoke | success |
| FULL drogon_bench run (marker-gated) | success |
| drogon_bench ASan upload diagnosis (marker-gated) | success |

Additional verification on the B4-3 base commit (`6749746`):
DrogonX runtime workflow run #188 — 10/10 jobs success (Linux ASan+UBSan,
Windows Release/Debug, clang libFuzzer smoke, HTTP benchmark smoke,
PostgreSQL integration, install/consumer). The later B4-3 fix commits do
not touch `experimental/drogonx/`, so that result still covers the
experimental tree at this tip.

## Test suites (10/10 passed in Release AND ASan/UBSan jobs)

| # | Suite | Covers |
|---|---|---|
| 1 | phase3_tests | Full framework: JSON, HTTP, WS, ORM, security hardening, integration |
| 2 | phase_b42_m1_tests | Trantor loop: bounded MPMC ring, fairness budget, timer slab, affinity, fork safety |
| 3 | phase_b42_m2_tests | Buffers: slab nodes, zerocopy serialization, io_uring dup guard, sendfile offsets, SPEC-C sendv, SPEC-D pendingBytes |
| 4 | phase_b42_m3_tests | HTTP server: header arena views, binder `from_chars`, router prefix skip, stack slices, static known-size |
| 5 | phase_b42_m4_tests | HttpClient: deadline heap, stream deadlines, redirects, SSL cache behavior, cookie/DNS bounds, H3 cache |
| 6 | phase_b42_m5_tests | WS/SSE/H2/H3: zlib reuse, masked gather, SSE caps + probe, ResponseStream passthrough |
| 7 | phase_b42_m6_tests | JSON: parser governance (grow-only depth/size, retained ceiling), unified writers, JsonReader binding |
| 8 | phase_b42_m7_tests | ORM: byte-budgeted queues, binder arena, Field parsing layers, Mapper deadlines, DbConfig |
| 9 | phase_b42_m8_tests | NoSQL: BoundedExecutor, Redis caps/batch/tunables, Kafka watermark, Rabbit reconnect defaults |
| 10 | phase_b42_m9_tests | Security: SecureString, EVP_PKEY cache, atomic snapshots, SAML C14N verifier, WebAuthn COSE cache, TenantContext generations |

## Warnings

**Zero compiler warning lines in the full run #66 logs** (GCC and Clang,
all jobs). Notes:

- The Release job builds with `-Werror` as before.
- The permanent ASan/UBSan job suppresses one proven libstdc++ false
  positive (`-Wno-array-bounds`, GCC 15 `shared_ptr_base.h`, hits a TU
  that uses no `shared_ptr` directly). Scoped to that job only,
  documented in the workflow.
- Node `DEP*` deprecation notices in logs come from GitHub's own
  actions tooling, not from project code.

## FULL benchmark — latest run (#66, errors = 0 everywhere)

Server: 4 threads. Client: 4 loop threads. ~1.77M requests total.

| Workload | Throughput | p50 | p99 | Errors |
|---|---|---|---|---|
| GET /json conc=50 | 115,214 rps | 148 us | 3,389 us | 0 |
| GET /json conc=200 | 134,919 rps | 1,454 us | 4,769 us | 0 |
| GET /json conc=1000 | 114,608 rps | 8,141 us | 17,072 us | 0 |
| GET / (smallest) | 137,094 rps | 1,293 us | 5,227 us | 0 |
| GET /big 64 KiB | 37,005 rps (~2.43 GB/s) | 1,095 us | 4,488 us | 0 |
| POST /upload 1 MiB | 2,733 rps (~2.87 GB/s) | 2,373 us | 13,914 us | 0 |
| POST /upload 64 KiB | 35,142 rps (~2.30 GB/s) | 1,085 us | 4,406 us | 0 |
| POST /echo 1 KiB | 129,065 rps | 624 us | 3,647 us | 0 |
| WebSocket ping-pong (20x20000) | 81,108 msg/s | 133 us | 1,629 us | 0 |
| SQLite insert-sync | 50,458 ops/s | - | - | 0 |
| SQLite select by id | 54,305 ops/s | - | - | 0 |
| SQLite tx-batch (1000) | 54,746 ops/s | - | - | 0 |
| Redis SET (sync) | 19,570 ops/s | - | - | 0 |
| Redis GET (sync, all matched) | 20,235 ops/s | - | - | 0 |

Server process after load: VmRSS 39.0 MB, VmHWM 43.3 MB,
CPU ticks utime 487 + stime 1539 (HZ=100).

## Historical comparison (same shared-runner setup, indicative only)

| Run | Code state | /json c50 | /json c200 | /json c1000 | /big 64KiB | WS msg/s | Server RSS |
|---|---|---|---|---|---|---|---|
| #43 | Batch B1 | 81k | 95k | 82.7k | 23.3k (1.52 GB/s) | 64.6k | 34.0 MB |
| #47 | Batch B2+B3 | 123.7k | 133.5k | 98k | 27.6k (1.81 GB/s) | 99.3k | 34.7 MB |
| #49 | Batch B4-1 | 84.9k | 93.7k | 82.4k | 23.0k (1.50 GB/s) | 65.2k | 34.6 MB |
| #51 | Batch B4-2 | 167.2k | 162.3k | 145.7k | 46.2k (3.03 GB/s) | 93.5k | 38.7 MB |
| #56 | Batch B4-2 final | 126.8k | 136.1k | 97.3k | 30.9k (2.02 GB/s) | 80.8k | 39.7 MB |
| #66 | Batch B4-3 | 115.2k | 134.9k | 114.6k | 37.0k (2.43 GB/s) | 81.1k | 39.0 MB |

Reading: the shared runner varies by roughly +/-40% between runs, so
single-run deltas are not regression evidence. Across B4-2/B4-3 runs the
framework sits in the ~115-167k rps /json band on this hardware with
zero errors; bulk transfer improved from ~1.5 GB/s (B4-1 era) to the
~2.0-3.0 GB/s band. Server RSS grew from ~34 MB to ~39 MB (retained
parser ceilings and pools account for a few MB; still bounded).

## Bugs found by the new permanent sanitizer/fuzz coverage (B4-3 cycles)

- ASan: `padded_input(string_view)` views could read into ASan redzones
  in the JSON bridge (fixed in B4-2, caught because the permanent
  sanitizer job now runs the test suites).
- ASan: `RedisConnection` destroyed mid Channel event batch
  (use-after-free in `Channel::handleEventSafely`); fixed with
  `Channel::tie()` (B4-3), exposed by the new Sentinel watcher churn.
- Clang: passing `std::string` through variadic Redis exec templates
  (UB, latent under GCC); fixed with explicit char-pointer conversion.
- Clang/libstdc++15: `vector<pair<incomplete>>` members in WebAuthn
  CBOR and GraphQL value trees; fixed with forward-declared node structs.
- Real logic bug (B4-2): JWT EVP cache skipped `EVP_DigestInit_ex`, so
  no key could ever load through the cache path.

## Reproduce

```bash
# Full benchmark on GitHub Actions: push a commit whose subject starts
# with [full-benchmark] and that touches a path-filtered file.
# Locally (any Linux box):
./drogon_bench-linux-x64 server --threads 4 &
./drogon_bench-linux-x64 client --loops 4 --url http://127.0.0.1:8912/json
```

See `benchmarks/README.md` for all modes (client, wsclient, db, redis)
and the nginx comparison recipe.

## Remaining known limits (documented, not hidden)

- H3 server is not wired into the framework listener manager (decision
  pending); HTTP/3 client pooling exists but needs a live QUIC peer to
  exercise end-to-end (no fixture in CI).
- Poller dirty-list redesign, full timer-slab heap packing, and the
  chunk/slab consumption in more paths are designed but staged.
- SAML exclusive C14N / with-comments / mixed content fail closed;
  hiredis has no public bulk-length reader cap (post-parse guard only).
- No same-hardware Actix/Axum comparison has been run yet.
