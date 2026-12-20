# drogon-web — Test and Benchmark Results Record

Last updated: 2026-12-19
Benchmarked code tip: `61c5413` on `codex/drogonx-runtime-foundation`
(the docs commit recording these runs sits directly on top of it).
Earlier records below (`584c97c`, `06c62d6`, `62a694b`, `c93fe92`).

> Branding note: `ultrantor` is drogon-web's internal networking engine, not a
> separate product. The `ultrantor_server`/`ultrantor_client` drogon_bench
> modes exercise that engine directly as an internal performance reference;
> application code builds on the drogon-web framework API (see
> [architecture](architecture.md)).
CI runs: **50612482529** (#151, all jobs green, FULL benchmark on
`61c5413`) and **50539984671** (#150, all jobs green, final benchmark on
the complete optimization set) and **50532304743** (#149, all jobs green; the marker-gated
FULL benchmark was skipped by design because the 8 retention/safety
fixes in `90c89bf..f9df353` make no throughput claim) and
**50523155741** (#148, all jobs green, final validation) and
**50518425993** (#147, all jobs green) and **50513087067**
(#143, all jobs green) and **50517495044** (#146, one libstdc++ chrono
conversion compile error in the new MCP deadline, fixed in `8956fd3`)
and **50510291153** (#141, all jobs green) and **50508382161**
(#140, all jobs green) and **50506635544** (#139, builds and FULL
benchmark green; one stale test expectation failed and was fixed in
`35956b1`) — optimization rounds on top of **50503042844** — memory-leak fixes plus hot-path audits
(incremental chunked decoding, slab/buffer retention fixes, HTTP
backpressure), Clang/LLVM build with an explicit zero-error/zero-warning
gate (Ubuntu clang 21.1.8), all jobs green, FULL drogon_bench with
errors=0 everywhere plus new pure-ultrantor server/client sections and
chunked-upload smokes. Earlier: **50082551610** — first fully green run of the repair series
(every build job compiles the whole framework + tests + drogon_bench +
drogon_ctl with `-Wall -Wextra -Werror` and zero warning lines; all 29
test suites pass in the Linux Release, ASan/UBSan and io_uring jobs;
FULL drogon_bench green with errors=0) — **50085579059**, the scaled-up
(3x workloads, ~5.4M operations) FULL benchmark run — and **50128255463**
(the same scaled recipes after the hot-path allocation/copy removal
audits, also fully green with errors=0; see the perf section below).

## Run #151 (commit `61c5413`, CI run 50612482529)

All jobs green; FULL drogon_bench succeeded. `61c5413` adds more
optimizations on top of #150: 64 KiB readFd ext buffer with the iov_len
fix, runtime AVX2 WebSocket masking, SWAR outbound control-byte scan,
strict chunked trailers, a BoundedWorkerPool wakeup fence, and a native
-O3 benchmark build.

| Workload | #151 | p50 | #150 (ref) |
|---|---:|---:|---:|
| drogon /json c50 | 143,560 rps | 118 us | 182,780 |
| drogon /json c200 | 150,811 rps | 956 us | 189,048 |
| drogon /json c1000 | 138,755 rps | 6,103 us | 168,715 |
| drogon GET / | 154,152 rps | 969 us | 193,446 |
| drogon /big 64 KiB | 44,338 rps | 744 us | 37,565 |
| drogon upload 64 KiB | 41,859 rps | 858 us | 47,317 |
| drogon upload 1 MiB | 3,848 rps | 2,446 us | 3,446 |
| drogon echo 1 KiB | 143,639 rps | 306 us | 182,488 |
| drogon WebSocket | 101,054 msg/s | 189 us | 139,251 |
| ultrantor /json c50 | 213,710 rps | 71 us | 271,103 |
| ultrantor /json c200 | 212,697 rps | 932 us | 285,963 |
| ultrantor GET / | 213,569 rps | 899 us | 297,833 |
| ultrantor /big 64 KiB | 94,011 rps | 236 us | 98,885 |
| ultrantor echo 1 KiB | 197,649 rps | 310 us | 267,734 |
| ultrantor upload 64 KiB | 91,490 rps | 400 us | 99,733 |
| ultrantor upload 1 MiB | 10,507 rps | 757 us | 7,118 |
| SQLite insert/select/tx | 52,201 / 57,499 / 57,096 ops/s | - | 35,746 / 39,802 / 37,717 |
| Redis SET/GET | 17,231 / 17,053 ops/s | - | 14,256 / 14,394 |

RSS: drogon VmRSS 56,560 kB / VmHWM 58,856 kB; ultrantor
49,720 / 58,668 kB. Chunked smokes 100,000 bytes on both servers.

Honest reading: this is a mixed sample. The runner-speed proxy
(SQLite/Redis, untouched by the commit) is *faster* than in #150, yet
every small-response HTTP and WebSocket row is ~20-30% lower. Either
the network path on this runner instance was slower (shared-runner
variance documented at +/-40%) or the new commit regressed the HTTP hot
path; a single sample cannot tell them apart, and no regression claim
is made either way. A repeat FULL run on the same commit is needed to
disambiguate. Bulk rows were not lower (/big 44,338 vs 37,565;
ultrantor upload 1 MiB 10,507 vs 7,118).

## Final benchmark (commit `7548b6a`, CI run #150)

All jobs green on the complete optimization set (memory-leak fixes,
hot-path audits, poller dirty-list, flat `JsonValue::Object`, bulk sorted
object build, pooled/timed MCP and ClickHouse clients). Same shared
4-core `ubuntu-latest` runner, loopback, client and server on the same
box, errors=0 everywhere. This sample drew a normal runner (untouched
SQLite 35,746 / 39,802 / 37,717 ops/s, Redis 14,256 / 14,394 - the
middle-lower band), so it is the fairest single sample to compare with
the pre-optimization record.

| Workload | #136 (before) | #150 (after) | Delta |
|---|---:|---:|---:|
| GET /json conc=50 | 148,912 rps | 182,780 rps | +23% |
| GET /json conc=200 | 150,733 rps | 189,048 rps | +25% |
| GET /json conc=1000 | 127,579 rps | 168,715 rps | +32% |
| GET / (smallest) | 159,306 rps | 193,446 rps | +21% |
| GET /big 64 KiB | 36,353 rps | 37,565 rps | +3% |
| POST /upload 1 MiB | 3,341 rps | 3,446 rps | +3% |
| POST /upload 64 KiB | 39,137 rps | 47,317 rps | +21% |
| POST /echo 1 KiB | 143,418 rps | 182,488 rps | +27% |
| WebSocket (20 x 60000) | 97,932 msg/s | 139,251 msg/s | +42% |

Ultrantor server/client rows (#136 was their first baseline):

| Workload | #136 | #150 | Delta |
|---|---:|---:|---:|
| GET /json conc=50 | 211,504 rps | 271,103 rps | +28% |
| GET /json conc=200 | 215,419 rps | 285,963 rps | +33% |
| GET / (smallest) | 213,914 rps | 297,833 rps | +39% |
| GET /big 64 KiB | 92,393 rps | 98,885 rps | +7% |
| POST /echo 1 KiB | 194,759 rps | 267,734 rps | +37% |
| POST /upload 64 KiB | 92,497 rps | 99,733 rps | +8% |
| POST /upload 1 MiB | 10,674 rps | 7,118 rps | -33% |

Server RSS: drogon VmRSS 53,880 kB / VmHWM 57,160 kB; ultrantor
48,176 / 59,604 kB. Chunked smokes 100,000 bytes on both servers.

Honest reading: every small-response HTTP, POST echo and WebSocket row
is up 20-40% against the pre-optimization sample, and the runner-speed
proxy (SQLite/Redis) is not faster in #150 than in #136 on the HTTP rows
that did not change, which strengthens the case that these deltas are
real rather than runner luck. Bulk rows moved little (+3-8%). The one
consistent exception is ultrantor POST /upload 1 MiB, which measured
7.1k-9.1k across #139-#150 versus 10,674 in #136: the upload receive
path is not directly touched by these changes, so it is recorded as an
unresolved discrepancy rather than attributed. Absolute numbers remain
shared-runner indicative; the comparison against Actix/Axum/nginx on
dedicated hardware is still the open item (see honesty rules below).

## Final validation (commit `9c64468`, CI run #148)

All executed jobs green. Change since #147: `JsonValue::Object` storage
is now a flat sorted vector (`entries`) instead of `std::map` — same
iteration order, comparisons, serialization, and the map-subset
interface (`find`/`lower_bound`/`emplace_hint`/`insert_or_assign`/
`operator[]`/`at`/`erase`/...), with member definitions out of line
after the class. Parsing no longer allocates a tree node per object
member. Verified locally with a functional test (document-order parse
with sorted iteration, cross-order equality, overwrite/insert,
5,000-member reverse-order bulk insert) in addition to the CI suites.

Run #148 (another fast runner draw — untouched SQLite at best-recorded
levels, so treat as a fast sample, not isolated JsonValue attribution;
drogon_bench /json serves a static body and does not exercise JSON
parsing directly): drogon /json 255,643 / 257,990 / 237,118 rps
(c50/c200/c1000), GET / 267,637, /big 53,380 (~3.50 GB/s), upload
1 MiB 4,454, upload 64 KiB 59,921, echo 252,853, WebSocket 200,114
msg/s, SQLite 80,005 / 131,779 / 121,887 ops/s, Redis 18,594 / 18,836
ops/s. Ultrantor: /json c50 391,299, c200 420,893, GET / 408,168,
/big 131,853 (~8.65 GB/s), echo 368,499, upload 64 KiB 137,150, upload
1 MiB 9,130. Chunked smokes 100,000 bytes on both servers. RSS:
drogon VmRSS 53,644 kB / VmHWM 57,120 kB; ultrantor 48,788 / 59,768 kB.
Errors=0 everywhere. The structural reading (fewer allocations on the
JSON parse path) is the defensible claim; throughput attribution
still needs dedicated hardware (see the honesty rules below).

## Final rounds (commits `f774357..8956fd3`, CI runs #143/#146/#147)

Further changes on top of the optimization rounds below: per-connection
inline header arena trimmed 64 -> 16 (overflow via `extraHeaders`
unchanged); WebSocket payload allocations reused via
`TemporaryBuffer::resizeInPlace` when uniquely owned; `AsyncStream::
alive()` (+ `ResponseStream::alive()`) so live-stream polling releases
dead peers (timer and congestion reservation) instead of leaking them
on idle channels; ClickHouse streaming clients pooled (max 4,
exclusive check-out with RAII check-in, callback cleared on release);
shared HttpClient pool swept across all keys on release; MCP stdio
per-request deadlines (30 s default in `McpProcessOptions`, 0 disables)
reaped with `kTimeout` from the reader poll loop (100 ms) and on send;
EpollPoller coalesces enable/disable toggles through a dirty list
flushed once per loop turn (registrations stay immediate, dirty state
cleared on remove/destroy/fork). Run #146 failed exactly one TU
(libstdc++ rejects `duration<double>` -> `steady_clock::time_point` in
the new MCP deadline); fixed by building the deadline from
milliseconds in `8956fd3`. #143 and #147 are fully green (Clang
zero-warning gate, ASan/UBSan, fuzz, io_uring, FULL bench, errors=0).

Run #147 drogon rows (rps): /json c50 148,288; c200 151,387; c1000
119,265; / 154,529; /big 34,463; upload 1 MiB 3,178; upload 64 KiB
36,890; echo 148,320; WebSocket 101,539 msg/s; SQLite 52,756 / 58,895 /
54,789 ops/s; Redis 17,345 / 16,734 ops/s. Ultrantor rows: /json c50
209,531; c200 214,147; / 207,431; /big 89,165; echo 198,512; upload
64 KiB 85,437; upload 1 MiB 10,075. Chunked smokes 100,000 bytes on
both servers. RSS #147: drogon VmRSS 54,236 kB / VmHWM 57,076 kB;
ultrantor 47,492 / 58,164 kB.

Medians across the five optimized samples (#139, #140, #141, #143,
#147) vs #136: drogon /json c50 163,283 rps (+10%), c200 178,759
(+19%), c1000 172,236 (+35%), GET / 184,396 (+16%), WebSocket 129,010
msg/s (+32%); ultrantor small-response rows +24%..+38% (medians:
c50 262,405, c200 283,192, GET / 277,613, echo 261,175 rps). Run #143
drew a slow runner (untouched SQLite 34k/38k/41k, Redis ~10.4k) and
#141 a fast one (SQLite ~79k/136k/129k), which is the documented
+/-40% variance again: post-threshold ultrantor bulk (/big) reads
134k (#141, fast), 69k (#143, slow), 89k (#147, normal) vs 92k in
#136 — i.e. back to roughly baseline once runner speed is accounted
for, not proven above it. No superiority claim is made from these
numbers (see the honesty rules below); the defensible gains remain
structural (coalesced epoll_ctl, fewer copies/allocations, bounded
retention everywhere, dead-peer cleanup) with medians at or above the
historical band on the targeted paths.

## Optimization rounds (commits `ee76567..9b98946`, CI runs #139/#140/#141)

Changes: cached responses take the appendToIovecs slice path (one slice
over the rendered `httpString_`, no full copy per hit); static-file
cache stores one-time gzip/brotli/zstd variants next to the identity
entry so hits skip per-request compression and the response clone;
`getHeaderBy` materializes only the requested header; the static
containment check skips `filesystem::absolute()` for already-absolute
targets; the ultrantor response writer defers payloads under 32 KiB to
a header+body `sendv` (payload copied at most once), larger bodies keep
the contiguous-buffer path. Run #139 failed exactly one check
(`phase_b42_m3_tests` expected the old `appendToIovecs == 0` contract
for cached responses); the expectation was updated to the new slice
contract and #140/#141 are fully green (Clang zero-warning gate,
ASan/UBSan, fuzz, io_uring, FULL drogon_bench, errors=0 everywhere).

Drogon server, median of #139-#141 vs run #136 (shared runner):

| Workload | #136 | #139-#141 median | Delta |
|---|---:|---:|---:|
| GET /json conc=50 | 148,912 rps | 183,061 rps | +23% |
| GET /json conc=200 | 150,733 rps | 186,936 rps | +24% |
| GET /json conc=1000 | 127,579 rps | 174,916 rps | +37% |
| GET / (smallest) | 159,306 rps | 192,133 rps | +21% |
| GET /big 64 KiB | 36,353 rps | 39,294 rps | +8% |
| POST /upload 1 MiB | 3,341 rps | 3,374 rps | ~0% |
| POST /upload 64 KiB | 39,137 rps | 46,047 rps | +18% |
| POST /echo 1 KiB | 143,418 rps | 177,641 rps | +24% |
| WebSocket (20 x 60000) | 97,932 msg/s | 129,962 msg/s | +33% |

Ultrantor server/client, median of #139-#141 vs its first baseline
(#136 sections): /json c50 277,275 rps (+31%), c200 285,042 (+32%),
GET / 280,206 (+31%), POST /echo 267,907 (+38%), POST /upload 64 KiB
102,919 (+11%). Two honest exceptions: (1) ultrantor bulk download
(/big 64 KiB) measured 61-64k rps in #139/#140 with unrestricted
deferral vs 92,393 in #136; after the 32 KiB threshold (#141) it
measured 134,341 rps — directionally restored, but #141 drew a fast
runner (untouched SQLite 79k/136k/129k ops/s in #141 vs 38-55k in
#139/#140, i.e. roughly 2x), so the threshold effect cannot be
isolated from this single sample. (2) ultrantor POST /upload 1 MiB
measured 7.3k-8.6k rps across #139-#141 vs 10,674 in #136; the upload
direction is untouched by these changes, so this is recorded as
unresolved variance rather than attributed.

Server RSS in #141: drogon VmRSS 52,344 kB / VmHWM 57,124 kB;
ultrantor VmRSS 49,340 kB / VmHWM 59,660 kB. Chunked smokes:
100,000 bytes on both servers in every run.

Reading: against the historical band documented below, the optimized
medians sit at or above the top of the band on small-response HTTP and
WebSocket. The untouched SQLite/Redis rows swung -11%..-25% between
#136 and #139/#140 and ~2x up in #141, which sets the noise floor for
this runner class: single-run deltas under ~20% are not evidence
either way. The defensible claim is structural (fewer copies and
allocations on the cached/static/header paths, bounded retention,
zero-warning green builds) plus medians consistently above the #136
sample on the targeted paths. No superiority claim versus Actix,
Axum, or nginx is made from these numbers (see the honesty rules
below).

## Latest verification (commit `3f108b7`, CI run 50503042844, #136)

All executed jobs green: Linux Release Clang++ build + full test suite,
ASan/UBSan, libFuzzer smoke, io_uring, drogon_bench smoke, FULL
drogon_bench and the ASan upload diagnosis (`perf-profile` skipped by
design: marker-gated on `[perf-profile]`). Toolchain recorded in the
log: `Ubuntu clang version 21.1.8 (6ubuntu1)`. The new zero-warning gate
step fails the Clang jobs if `build.log` contains any `error:` or
`warning:` line; it passed (the strict-warnings `-Werror` flags were
already in force via `cmake/StrictWarnings.cmake`). Code changes in
this tip: incremental chunked-body decoding in the ultrantor parser
(formerly O(n^2) re-decode per read), read-buffer retention policy and
slab reuse in `MemBufferNode`, write-queue backpressure in the ultrantor
`HttpServer`, header-duplicate hash check, self-cycle leak fixes
(webhook notifier, multipart S3), transaction self-cycle break on dead
connections, bounded `QueryCache` invalidation epochs, pre-instantiation
Wasm limits, and an `SseParser` dangling-view fix.

FULL drogon_bench from run 50503042844 (4 server threads, shared
4-core `ubuntu-latest` runner, loopback, client and server on the same
box, errors=0 everywhere):

| Workload | Throughput | p50 | p99 | Errors |
|---|---|---|---|---|
| GET /json conc=50 | 148,912 rps | 131 us | 3,075 us | 0 |
| GET /json conc=200 | 150,733 rps | 1,193 us | 5,531 us | 0 |
| GET /json conc=1000 | 127,579 rps | 6,994 us | 15,326 us | 0 |
| GET / (smallest) | 159,306 rps | 834 us | 5,278 us | 0 |
| GET /big 64 KiB | 36,353 rps (~2.38 GB/s) | 1,355 us | 3,296 us | 0 |
| POST /upload 1 MiB | 3,341 rps (~3.50 GB/s) | 1,787 us | 14,013 us | 0 |
| POST /upload 64 KiB | 39,137 rps | 1,072 us | 4,029 us | 0 |
| POST /echo 1 KiB | 143,418 rps | 278 us | 4,289 us | 0 |
| WebSocket (20 x 60000) | 97,932 msg/s | 203 us | 491 us | 0 |
| SQLite insert-sync | 50,314 ops/s | - | - | 0 |
| SQLite select by id | 54,217 ops/s | - | - | 0 |
| SQLite tx-batch (1000) | 55,346 ops/s | - | - | 0 |
| Redis SET (sync) | 16,747 ops/s | - | - | 0 |
| Redis GET (sync) | 16,880 ops/s | - | - | 0 |

Chunked-upload smokes (100,000 bytes, `Transfer-Encoding: chunked`):
drogon server returned 100000, ultrantor server returned 100000 —
the incremental decoder is exercised end to end in CI.

New pure-ultrantor sections (ultrantor_server + pipelined
ultrantor_client, same runner; first baseline, no earlier record):

| Workload | Throughput | p50 | p99 | Errors |
|---|---|---|---|---|
| GET /json conc=50 | 211,504 rps | 81 us | 2,195 us | 0 |
| GET /json conc=200 | 215,419 rps | 900 us | 3,973 us | 0 |
| GET / (smallest) | 213,914 rps | 913 us | 3,681 us | 0 |
| GET /big 64 KiB | 92,393 rps (~6.06 GB/s) | 402 us | 2,426 us | 0 |
| POST /echo 1 KiB | 194,759 rps | 337 us | 2,977 us | 0 |
| POST /upload 64 KiB | 92,497 rps | 348 us | 2,658 us | 0 |
| POST /upload 1 MiB | 10,674 rps (~11.19 GB/s loopback) | 935 us | 2,943 us | 0 |

Caveat on the bulk-transfer gap vs the drogon rows above: the
ultrantor client pipelines while the drogon bench client does not, so
part of the delta is client-side. Treat the ultrantor rows as a
baseline for this stack, not as a like-for-like server ranking.

Server RSS after load: drogon VmRSS 50,668 kB, VmHWM 57,200 kB
(utime 1392 + stime 4181 ticks); ultrantor VmRSS 50,192 kB,
VmHWM 60,652 kB (utime 206 + stime 2029 ticks).

Reading against the records below: run 50295123268 (next section) was
an outlier-fast sample on this runner class — its SQLite rates were
also 1.6-2.3x the historical band — so the -25%..-50% deltas against
that single run are not regression evidence. Against the historical
band (#66: /json 115k/135k/115k, WS 81k; Phase-1 medians: /json
131k/143k/131k, WS 86k), this run sits inside the band, at or above
the median on HTTP and WebSocket. No improvement or regression claim
is made from this single shared-runner sample; the provable wins of
this tip are structural (O(n) chunked decoding, bounded retention,
leak/cycle fixes) and the fully green zero-warning Clang build.

## Latest verification (commit `5e3d187`, CI run 50295123268)

Build repaired: `WasmCapability` is a scoped enum and the plugin used
`capabilities |= ...` without a compound-assignment operator. Added
`operator|=` / `operator&=` in `lib/inc/drogon/wasm/WasmRuntime.h`. With
that fix, 7 of the 8 executed framework-CI jobs are green (Linux Release
build + full test suite, ASan/UBSan, libFuzzer, drogon_bench smoke, FULL
drogon_bench, bench-ASan diagnosis), with zero compiler warning lines and
`errors=0` in every benchmark workload. The `perf-profile` job is
marker-gated on `[perf-profile]` and was skipped, not failed.

The `io_uring` job exposed a separate correctness bug: commit `e3e0853`
made `IORING_SETUP_SINGLE_ISSUER` the default, but ultrantor pollers are
often constructed on one thread and driven on another (and re-armed after
fork). `io_uring_submit()` then fails with `EEXIST`, hanging
`phase3_tests` (600 s timeout) and failing `phase_b42_m4_tests`. The flag
is restored to opt-in via `ULTRANTOR_IO_URING_SINGLE_ISSUER`; deployments
that guarantee a single issuer thread can still enable it.

FULL drogon_bench from run 50295123268 (4 server threads, shared
4-core `ubuntu-latest` runner, loopback, client and server on the same
box):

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
| SQLite insert-sync | 85,184 ops/s | - | - | 0 |
| SQLite select by id | 137,078 ops/s | - | - | 0 |
| SQLite tx-batch (1000) | 129,083 ops/s | - | - | 0 |
| Redis SET (sync) | 19,272 ops/s | - | - | 0 |
| Redis GET (sync) | 19,543 ops/s | - | - | 0 |

Server after load: VmRSS 54,228 kB (~53 MB), VmHWM 56,896 kB (~56 MB),
CPU utime 976 + stime 2,208 ticks (HZ=100).

These numbers are not comparable to dedicated-hardware TechEmpower
results: the client shares the 4 vCPUs with the server. See the
comparison note in `benchmarks/README.md`.

## Current state (commit `584c97c`, runs 50082551610 + 50085579059 + 50128255463)

### Build: green, zero warnings

Every build job (Linux Release/Clang++, io_uring/GCC, ASan+UBSan/GCC,
libFuzzer/Clang, drogon_bench/Clang, drogon_ctl) compiles the entire
framework — drogon, ultrantor, orm, nosql, grpc, all 29 test executables
and drogon_bench — under `-Wall -Wextra -Werror` with **no warning and
no error lines**. The two documented GCC-15 libstdc++ false-positive
suppressions (`-Wno-array-bounds`, `-Wno-maybe-uninitialized`) are
scoped to the ASan job only and documented in the workflow; the
Release/io_uring/fuzz jobs carry no suppressions.

### FULL drogon_bench (scaled 3x) — run 50085579059, errors = 0 everywhere

Server: 4 threads. Client: loopback, 4-core shared runner. ~5.4M
operations total (600k requests per /json concurrency level, 1.2M
WebSocket messages, 300k SQLite ops, 150k Redis ops). Indicative only
(shared-runner variance is large; see the historical table).

| Workload | Throughput | p50 | p99 | Errors |
|---|---|---|---|---|
| GET /json conc=50 | 227,441 rps | 76 us | 2,431 us | 0 |
| GET /json conc=200 | 237,172 rps | 417 us | 4,347 us | 0 |
| GET /json conc=1000 | 211,027 rps | 4,658 us | 9,515 us | 0 |
| GET / (smallest) | 242,873 rps | 781 us | 3,162 us | 0 |
| GET /big 64 KiB | 48,153 rps (~3.16 GB/s) | 1,026 us | 2,661 us | 0 |
| POST /upload 1 MiB | 4,281 rps (~4.49 GB/s) | 1,752 us | 7,277 us | 0 |
| POST /upload 64 KiB | 56,305 rps (~3.69 GB/s) | 768 us | 3,046 us | 0 |
| POST /echo 1 KiB | 225,661 rps | 161 us | 3,388 us | 0 |
| WebSocket ping-pong (20x60000) | 175,559 msg/s | 63 us | 519 us | 0 |
| SQLite insert-sync | 75,308 ops/s | - | - | 0 |
| SQLite select by id | 135,856 ops/s | - | - | 0 |
| SQLite tx-batch (1000) | 120,347 ops/s | - | - | 0 |
| Redis SET (sync) | 17,640 ops/s | - | - | 0 |
| Redis GET (sync, all matched) | 17,104 ops/s | - | - | 0 |

### Hot-path audits (run 50128255463 vs 50085579059, same 3x recipes)

Three parallel audits removed per-request/per-message allocations and
copies from the hot paths (SafeStringMap transparent lookup, single
header materialization per client send, stack IoSlice gather for
unmasked WebSocket frames, resize_and_overwrite receive, batch mask
pool, etc.). The code is structurally leaner (fewer heap operations
per request/message), but the shared-runner measurement cannot prove
a throughput delta: the two samples sit inside each other's noise
band (±30-40% run-to-run variance, see the historical table below),
and single-run deltas under 20% are not regression or improvement
evidence. Server RSS held steady (54.3 MB vs 54.7 MB). The real
benefit will show on dedicated hardware under production-shaped load,
not on this noisy shared runner; the audits remain correct and are
kept.

Server process after load (run 50128255463): VmRSS 54.3 MB, VmHWM
58.6 MB, CPU ticks utime 1128 + stime 2700 (HZ=100).

### Tests: 29/29 suites pass in every test job

All 29 suites pass under Linux Release (Clang++), ASan/UBSan (GCC) and
io_uring (GCC) in runs 50082551610 and 50085579059. Getting here took
one full repair series (each fix verified by the next CI run); the
load-bearing ones:

- `phase_ub16_querycache_tests`: assertion miscount corrected
  (dbExecutions counts the failed execution too: 4, not 3).
- `phase_ub13_httpcore_tests`: idempotency clients now bind their
  source IP explicitly — without it the kernel picks 127.0.0.1 for
  both loopback destinations and the remote-IP scoping could never
  engage; filter-chain hand-off in `doFilterChains` fixed (a pass
  filter followed by an answering filter delivered nothing).
- `phase_ub14_kafka_tests`: synchronization fixed (destructor drain
  waits; executor saturation completion counter instead of
  dequeue-only check that raced stack lifetimes under ASan).
- `phase_ub14_grpc_tests` + library: `GrpcServer::start()` now
  supplies a frequently-polled listener CQ when no registered service
  has sync/callback methods (grpc++ otherwise refuses to start), and
  `shutdown()` drains it before destroying the server object
  (draining after segfaulted in `UnimplementedAsyncRequest`
  finalization).
- `phase_b42_m1`/`phase_ub10` fork tests under io_uring:
  `IoUringPoller::resetAfterFork` never restored `ringValid_` after
  re-initializing the ring, so the child slept in the invalid-ring
  path and no timer ever fired; now assigned from `initRing()`.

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
| 2 | phase_b42_m1_tests | Ultrantor loop: bounded MPMC ring, fairness budget, timer slab, affinity, fork safety |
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
| P1-S1 | Phase-1 (10-agent audit fixes) | 81.9k | 95.5k | 84.0k | 21.8k (1.43 GB/s) | 63.3k | 48.0 MB |
| P1-S2 | Phase-1 sample 2 | 84.4k | 88.0k | 73.6k | 20.7k (1.36 GB/s) | 70.5k | 47.2 MB |
| P1-S3 | Phase-1 sample 3 | 189.4k | 213.6k | 179.4k | 45.8k (3.01 GB/s) | 135.1k | 48.1 MB |
| P1-S4 | Phase-1 sample 4 | 178.1k | 190.4k | 177.3k | 39.5k (2.60 GB/s) | 100.9k | 48.0 MB |

Reading: the shared runner varies by roughly +/-40% between runs, so
single-run deltas are not regression evidence. Across B4-2/B4-3 runs the
framework sits in the ~115-167k rps /json band on this hardware with
zero errors; bulk transfer improved from ~1.5 GB/s (B4-1 era) to the
~2.0-3.0 GB/s band. Server RSS grew from ~34 MB to ~39 MB (retained
parser ceilings and pools account for a few MB; still bounded).

### Phase-1 four-sample record (runs 49661613109 / 49662950579 /
### 49663020948 / 49665502358, all FULL jobs green, errors=0)

Methodology changed with Phase-1: drogon_bench now runs a warmup
phase (--warmup, default min(1000, requests/10)) excluded from the
timed window and stamps latency after request construction, and
the client-side request-deadline entry leak (retained for the full
30 s timeout per request) was fixed. Phase-1 numbers are therefore
not directly comparable to #66 methodology.

Medians across the four Phase-1 samples (identical code; only
comment-only commits differ): /json c50 131k (samples 82k/84k/189k/
178k), c200 143k, c1000 131k, GET / 149k, /big 30.7k (2.0 GB/s),
upload 1MiB 2.78k rps (2.9 GB/s), upload 64KiB 37.4k, echo 1KiB
135k, WS 85.7k msg/s, SQLite insert-sync 40.2k / select 46.5k /
tx-batch 45.6k ops/s, Redis SET 12.3k / GET 12.9k ops/s. Server
VmHWM ~48 MB across all four samples (was 39.0 MB at #66).

Honest reading: identical code swung 82k -> 189k rps on /json c50
between samples, i.e. this runner's load variance (~2x) dwarfs any
code delta. Phase-1 medians sit inside the historical band (HTTP
medians modestly above the single #66 sample, Redis/SQLite below
it). No improvement or regression claim is made from these runs;
the Phase-1 wins that are provable are structural (deadline-leak
removal, zero-copy/slab/alloc fixes) and functional (10/10 suites
in Release and ASan/UBSan, fuzz smoke clean, zero compiler
warnings in the Release job). One ASan m4 first-request flake
(sample 3) passed on re-run (sample 4) with unchanged code.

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
./drogon_bench-linux-x64 server --threads=4 &
./drogon_bench-linux-x64 client --host=127.0.0.1 --port=8912 --path=/json --loops=4
```

See `benchmarks/README.md` for all modes (server, ultrantor_server,
client, ultrantor_client, wsclient, db, redis) and the nginx comparison
recipe.

## Remaining known limits (documented, not hidden)

- H3 server is not wired into the framework listener manager (decision
  pending); HTTP/3 client pooling exists but needs a live QUIC peer to
  exercise end-to-end (no fixture in CI).
- Poller dirty-list redesign, full timer-slab heap packing, and the
  chunk/slab consumption in more paths are designed but staged.
- SAML exclusive C14N / with-comments / mixed content fail closed;
  hiredis has no public bulk-length reader cap (post-parse guard only).
- No same-hardware Actix/Axum comparison has been run yet.
