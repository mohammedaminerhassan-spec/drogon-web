# DrogonX to main-framework port plan (design only)

Status: design document. No runtime code in `experimental/drogonx/` was
changed for this plan, and nothing here is implemented by the plan itself.
Each item names the DrogonX source design, the exact insertion point in
the main framework, and the invariant that must hold after the port.
Implementation belongs to the owning domains (trantor = M1/M2, HTTP
server = M3, HttpClient = M4, WS/SSE/H2/H3 = M5, ORM = M7, NoSQL = M8);
this document only fixes the mapping so the ports do not diverge.

Conventions: paths are repo-relative. Line numbers were read at tip
`a0360cd` plus the B4-2 working tree; symbols are the stable anchor if
lines drift.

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

- `trantor/trantor/utils/LockFreeQueue.h` is the existing header-only
  queue surface (installed public header, listed in `CMakeLists.txt`
  `trantor_public_utils_headers`). A bounded ring belongs there or in a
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

- `trantor/trantor/utils/ThreadAffinity.h:79` `pinCurrentThreadToCpu`,
  `:56` `onlineCpuIds()` (from `sched_getaffinity`), `:93`
  `clearCurrentThreadAffinity`, and `:21`
  `affinityDisabledByEnvironment()` (`TRANTOR_NO_AFFINITY`).
- `trantor/trantor/net/EventLoopThreadPool.cc:13` `start()` applies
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
  `EventLoopThreadPool::start()` (trantor domain), keep the existing
  environment opt-out and the `setCpuAffinityMask` override winning
  over discovery.
- Memory binding. DrogonX `NumaArena`
  (`numa_topology.hpp:109`) is a `std::pmr::memory_resource` that binds
  allocations with `mbind` under a `NumaBindPolicy`
  (`best_effort` vs `require_bound`). Main has no NUMA memory policy at
  all. This is the largest and riskiest port: it touches allocation
  sites across trantor buffers and the JSON arena, so it should land
  as an opt-in `std::pmr` resource behind a CMake option (default off),
  never as a default allocator change.
- Pinned-worker primitive: DrogonX `PinnedWorker`
  (`pinned_worker.hpp:15`) pins its own thread at start (line 71 calls
  `pin_current_thread`, `cpu_topology.hpp:90`, using
  `pthread_setaffinity_np` at `:124`) and reports an `AffinityResult`.
  Main equivalent is `pinCurrentThreadToCpu` returning `bool`; the port
  value is only the structured result, and only if trantor adopts it
  for the pool-start path. Low priority.

Invariant: affinity stays best-effort and Linux-only at runtime;
discovery failure (no sysfs NUMA nodes, single-socket machines) must
fall back to current index-order pinning, byte-for-byte identical
behavior to today when NUMA data is absent.

## 4. Sequencing and ownership

1. Bounded queue (section 1) first: trantor domain, no behavior change
   until a caller opts in.
2. Bounded pool + 503 (section 2): HTTP server domain, opt-in config,
   requires the queue. Depends on the B4-2 bounded-executor work in the
   NoSQL HTTP clients (M8 domain) sharing one executor type instead of
   growing a second one.
3. NUMA CPU ordering (section 3, first gap): trantor domain, depends
   on nothing above, measurable only on multi-socket hardware.
4. NUMA memory binding: separate milestone, opt-in CMake option,
   needs its own benchmark evidence on multi-socket hardware before
   any default discussion.

Explicitly not part of this port: DrogonX HTTP/1 parser/writer, TLS
policy, radix router and WebSocket code stay reference-only in
`experimental/`. The main framework already has production equivalents
for each, and replacing them is a different decision from porting the
runtime primitives above.

## 5. Fuzz smoke design (flagged, not implemented)

The main library has no fuzz harness today; only
`experimental/drogonx/fuzz/` exists, following the libFuzzer pattern in
`experimental/drogonx/fuzz/http_request_fuzz.cpp`
(`LLVMFuzzerTestOneInput`, input-size cap, postcondition trap) built by
`experimental/drogonx/CMakeLists.txt:126-133` with
`-fsanitize=fuzzer,address,undefined`. Those targets are exercised by
the separate DrogonX workflow, not by `drogon-web-ci.yml`.

Exact design for a main-library fuzz smoke job, when its owner picks it
up (unproven by construction until first CI run, hence not added in
B4-2):

- New isolated harness under `benchmarks/` (builds only with
  `-DDROGON_BUILD_BENCHMARKS=ON`), one `LLVMFuzzerTestOneInput` per
  surface, mirroring the DrogonX shape: HTTP request parser input,
  HTTP response parser input, chunked-body decoder input. Each caps
  input size at 64 KiB and checks consumed-bytes postconditions like
  `http_request_fuzz.cpp`.
- Compile flags copied from `experimental/drogonx/CMakeLists.txt:129-133`
  (`-fsanitize=fuzzer,address,undefined`), gated by a new
  `DROGON_BUILD_FUZZ_SMOKE` option defaulting ON only in the sense of
  the B4-2 option invariant; if libFuzzer is unavailable the targets
  must skip with a STATUS message, never fail configure.
- CI job shape mirrors the permanent `sanitizer-tests` job in
  `.github/workflows/drogon-web-ci.yml` (same dependency list), then
  runs each harness with a short `-max_total_time=60` budget and a seed
  corpus directory checked into `benchmarks/fuzz-corpus/`. A failure
  uploads the crashing input as an artifact.
- Blocker today: the harness sources do not exist and this batch is
  no-local-build, so any job added now would be unproven. The
  sanitizer job that did land (ASan/UBSan build + full `ctest`) covers
  the proven subset until the harness exists.
