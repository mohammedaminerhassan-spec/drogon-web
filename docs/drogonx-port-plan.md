# DrogonX to main-framework port plan (design only)

Status: design document. No runtime code in `experimental/drogonx/` was
changed for this plan, and nothing here is implemented by the plan itself.
Each item names the DrogonX source design, the exact insertion point in
the main framework, and the invariant that must hold after the port.
Implementation belongs to the owning domains (ultrantor = M1/M2, HTTP
server = M3, HttpClient = M4, WS/SSE/H2/H3 = M5, ORM = M7, NoSQL = M8);
this document only fixes the mapping so the ports do not diverge.
`experimental/drogonx/` is an experimental runtime foundation and is not part
of the shipped drogon-web product or its layering (see
[architecture](architecture.md)).

Conventions: paths are repo-relative. Line numbers were read at tip
`a0360cd` plus the B4-2 working tree; symbols are the stable anchor if
lines drift.

## 0. Status at B4-3

Landed in the main framework (each in its owning domain, not by this
document):

- Bounded MPMC queue (section 1): landed in ultrantor
  (`ultrantor/ultrantor/utils/LockFreeQueue.h`, B4-2 M1) with a ticket
  spill path; `EventLoop` gained a fairness budget in the same batch.
- Bounded executor with surfaced overload (section 2, main side):
  landed for the NoSQL HTTP clients as
  `nosql_lib/BoundedExecutor.h` (`trySubmit` returns `false` on
  full/stopped; callers surface an overload error, never a silent
  drop). The matching HTTP-handler executor with a real 503 response
  in `lib/src/HttpServer.cc` is **still pending** (M3 domain,
  checkpointed backlog).
- Header arena views + lazy materialization (M3, B4-2) landed in the
  main request path; this was a main-side design, not a DrogonX port.
- Affinity-by-index (section 3, first gap): already present before
  B4-2 in `ultrantor/ultrantor/utils/ThreadAffinity.h` and
  `EventLoopThreadPool::start()`; B4-2 M1 kept it. It remains plain
  index order — **NUMA-aware CPU ordering and `mbind` memory binding
  are still experimental-only** (`numa_topology.hpp`,
  `http1_server_group.hpp`) with no main-framework equivalent.
- On the DrogonX side, the bounded-pool 503 rejection already existed
  in `experimental/drogonx/include/drogonx/http/http1_server.hpp`
  (`reject_overloaded`, pool-full at the `async_pool_->submit` site);
  B4-3 M10 added the `Retry-After: 1` header to that response and
  extended `test_http_server_async_overload` in
  `experimental/drogonx/tests/runtime_tests.cpp` to assert the header
  and the `overload_responses` stats counter. Verification of DrogonX
  code runs in the separate `drogonx-runtime` workflow on `main`
  (dispatch from `codex` alone returns 404, as before).
- Fuzz smoke (section 5): implemented in B4-3, see below.

## 1. Bounded MPMC queue

DrogonX design:

- `experimental/drogonx/include/drogonx/runtime/bounded_mpmc_queue.hpp:11`
  `BoundedMpmcQueue<T, Capacity>`: Vyukov sequence-cell ring,
  power-of-two capacity enforced by `static_assert`, trivially-copyable
  values only.
- `bounded_mpmc_queue.hpp:34` `try_push` returns `false` when the ring
  is full (never blocks, never allocates). `try_pop` at line 61 is the
  mirror image. `size_approx()` is an enqueue/dequeue difference clamp,
  for metrics only.

Main-framework insertion points:

- `ultrantor/ultrantor/utils/LockFreeQueue.h` is the existing header-only
  queue surface (installed public header, listed in `CMakeLists.txt`
  `ultrantor_public_utils_headers`). A bounded ring belongs there or in a
  sibling header, because `EventLoop` functor queues and `TcpClient`
  connect queues consume it.
- The load-shedding decision must live at the submit site, not inside
  the queue: the queue contract is "false means full", and each caller
  decides between drop, reject-with-503 (section 2), or spill to the
  existing unbounded deque under an explicit byte budget.

Invariant: capacity is a compile-time constant per instantiation and
push/pop stay allocation-free and `noexcept`. Any port that needs
heap-backed functors (type-erased `std::function`) must keep the
trivially-copyable task struct pattern of section 2 instead of pushing
the `std::function` itself into the ring.

## 2. Bounded worker pool with 503 overload rejection

DrogonX design:

- `experimental/drogonx/include/drogonx/runtime/bounded_worker_pool.hpp:14`
  `BoundedWorkerPool<QueueCapacity = 1024>`. Tasks are
  `{ void (*)(void*) noexcept, void* }` pairs (line 20 area), which is
  what makes them trivially copyable for the section-1 ring.
- `bounded_worker_pool.hpp:51` `submit()` returns `false` when stopping
  or when the ring is full; `pending()` (lines 87-89) is an atomic
  counter incremented before push (line 56) and decremented in
  `complete_one()` (lines 101-103), with `wait_idle()` for tests.
- Overload path in the HTTP layer:
  `experimental/drogonx/include/drogonx/http/http1_server.hpp:690` calls
  `async_pool_->submit(...)`; on `false` it calls
  `reject_overloaded(connection)` (line 692), defined at line 710: it
  increments `overload_responses_` (line 1293), writes a fixed
  `HTTP/1.1 503 Service Unavailable` response with `Connection: close`,
  and closes after the write. The counter is exported in the stats
  snapshot at line 289.

Main-framework insertion points:

- Handler execution today: `lib/src/HttpServer.cc:1079` and `:1179`
  invoke `binder->handleRequest(...)` on the IO loop thread. There is
  no off-loop executor for blocking handlers in the main framework, so
  the pool port is additive: an opt-in async-executor config on
  `HttpAppFramework` next to `setThreadNum`
  (`lib/inc/drogon/HttpAppFramework.h:332`, implemented in
  `lib/src/HttpAppFrameworkImpl.cc:330`), default off, so existing
  loop-thread handler semantics do not change.
- The 503 rejection must be produced through the normal response path
  (`HttpResponse::newHttpResponse` with status 503) at the HttpServer
  submit site, not as a raw byte string, so response filters, logging
  and metrics still apply. DrogonX can use raw bytes because it has no
  filter chain.
- Metrics: expose submitted/rejected/completed counters through the
  existing Prometheus exporter surface (`lib/src/PromExporter.cc`)
  rather than a DrogonX-style stats struct.

Invariant: `submit() == false` must never drop a request silently. The
bounded-pool contract is load shedding with an explicit 503 plus a
counter increment, mirroring `http1_server.hpp:710-711`.

## 3. CPU affinity and NUMA-aware placement

What main already has (do not re-port):

- `ultrantor/ultrantor/utils/ThreadAffinity.h:79` `pinCurrentThreadToCpu`,
  `:56` `onlineCpuIds()` (from `sched_getaffinity`), `:93`
  `clearCurrentThreadAffinity`, and `:21`
  `affinityDisabledByEnvironment()` (`TRANTOR_NO_AFFINITY`).
- `ultrantor/ultrantor/net/EventLoopThreadPool.cc:13` `start()` applies
  affinity on Linux when not configured and not disabled by the
  environment (`:19` `setCpuAffinity(true)`), with the public setters
  at `:51` and `:63`. Loop creation/indexing happens in
  `lib/src/HttpAppFrameworkImpl.cc:633-640` (pool construction, then
  `setIndex(i)` per loop, main loop gets `threadNum_`).

Gaps worth porting from DrogonX:

- Node-aware CPU ordering. DrogonX `discover_numa_topology()` parses
  `/sys/devices/system/node/*/cpulist` (`numa_topology.hpp:73`, list
  parser at `:35`), and `Http1ServerGroup` interleaves CPUs across
  nodes when assigning worker CPUs
  (`experimental/drogonx/include/drogonx/http/http1_server_group.hpp:70-100`).
  Main currently pins by plain index order over `onlineCpuIds()`. Port
  shape: compute the ordered CPU list once in
  `EventLoopThreadPool::start()` (ultrantor domain), keep the existing
  environment opt-out and the `setCpuAffinityMask` override winning
  over discovery.
- Memory binding. DrogonX `NumaArena`
  (`numa_topology.hpp:109`) is a `std::pmr::memory_resource` that binds
  allocations with `mbind` under a `NumaBindPolicy`
  (`best_effort` vs `require_bound`). Main has no NUMA memory policy at
  all. This is the largest and riskiest port: it touches allocation
  sites across ultrantor buffers and the JSON arena, so it should land
  as an opt-in `std::pmr` resource behind a CMake option (default off),
  never as a default allocator change.
- Pinned-worker primitive: DrogonX `PinnedWorker`
  (`pinned_worker.hpp:15`) pins its own thread at start (line 71 calls
  `pin_current_thread`, `cpu_topology.hpp:90`, using
  `pthread_setaffinity_np` at `:124`) and reports an `AffinityResult`.
  Main equivalent is `pinCurrentThreadToCpu` returning `bool`; the port
  value is only the structured result, and only if ultrantor adopts it
  for the pool-start path. Low priority.

Invariant: affinity stays best-effort and Linux-only at runtime;
discovery failure (no sysfs NUMA nodes, single-socket machines) must
fall back to current index-order pinning, byte-for-byte identical
behavior to today when NUMA data is absent.

## 4. Sequencing and ownership

1. Bounded queue (section 1) first: ultrantor domain, no behavior change
   until a caller opts in.
2. Bounded pool + 503 (section 2): HTTP server domain, opt-in config,
   requires the queue. Depends on the B4-2 bounded-executor work in the
   NoSQL HTTP clients (M8 domain) sharing one executor type instead of
   growing a second one.
3. NUMA CPU ordering (section 3, first gap): ultrantor domain, depends
   on nothing above, measurable only on multi-socket hardware.
4. NUMA memory binding: separate milestone, opt-in CMake option,
   needs its own benchmark evidence on multi-socket hardware before
   any default discussion.

Explicitly not part of this port: DrogonX HTTP/1 parser/writer, TLS
policy, radix router and WebSocket code stay reference-only in
`experimental/`. The main framework already has production equivalents
for each, and replacing them is a different decision from porting the
runtime primitives above.

## 5. Fuzz smoke (implemented in B4-3)

Before B4-3 the main library had no fuzz harness; only
`experimental/drogonx/fuzz/` existed, following the libFuzzer pattern in
`experimental/drogonx/fuzz/http_request_fuzz.cpp`
(`LLVMFuzzerTestOneInput`, input-size cap, postcondition trap) built by
`experimental/drogonx/CMakeLists.txt` `DROGONX_BUILD_FUZZERS` block with
`-fsanitize=fuzzer,address,undefined`. Those targets are exercised by
the separate DrogonX workflow, not by `drogon-web-ci.yml`; the
main-library drivers below follow the same pattern.

As implemented in B4-3 (deviations from the original sketch noted):

- Isolated harness under `benchmarks/fuzz/`, gated by the new
  `DROGON_BUILD_FUZZ` option (default OFF, opt-in tool target like
  `DROGON_BUILD_EXAMPLES`), **not** by `DROGON_BUILD_BENCHMARKS`: the
  top-level `CMakeLists.txt` adds `benchmarks/fuzz` whenever the option
  is ON, independent of `drogon_bench`.
- Two drivers, one `LLVMFuzzerTestOneInput` each, inputs capped at
  64 KiB: `fuzz_json_parse` feeds the public entries
  `JsonValue::tryParse` and `JsonValue::tryParseOnDemand` (plus a
  writer round-trip postcondition); `fuzz_http_request_parse` feeds
  the socket-free `MultiPartParser::parse` entry. The wire-level
  `HttpRequestParser` is deliberately not driven: its constructor
  dereferences the connection (`lib/src/HttpRequestParser.cc:330`),
  so there is no in-process socket-free entry; the driver comment
  records this.
- Compile/link flags copied from
  `experimental/drogonx/CMakeLists.txt` `DROGONX_BUILD_FUZZERS` block
  (`-fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer`,
  `-Wall -Wextra -Wpedantic`); with a non-Clang compiler the targets
  skip with a STATUS message instead of failing configure.
- Permanent `fuzz-smoke` CI job in
  `.github/workflows/drogon-web-ci.yml` (not marker-gated): Clang +
  `-DDROGON_BUILD_FUZZ=ON -DDROGON_SANITIZE_ASAN=ON`, builds only the
  two fuzz targets, runs each against its seed corpus
  (`benchmarks/fuzz/corpus/{json,http}/`, valid + edge seeds, CRLF in
  the HTTP seeds) with `-max_total_time=30 -timeout=10`, and uploads
  corpus + `crash-*` inputs as `fuzz-crashes` on failure.
- First CI run is still the proof: this batch is no-local-build, so
  the job is green-by-construction only in shape (sibling-job command
  style); a harness bug would surface as a red first run with the
  crashing input in the artifact.
