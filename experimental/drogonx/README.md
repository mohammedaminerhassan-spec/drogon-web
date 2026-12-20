# DrogonX — experimental high-performance C++ framework

DrogonX is an isolated C++20 framework/runtime effort under this directory. It is
developed alongside the repository's existing Drogon/Trantor implementation and does
not replace that implementation or modify the root production CMake project.

**Current status:** bounded runtime primitives, Linux NUMA discovery/arena, Linux
non-blocking HTTP/1 server and synchronous HTTP/1 client, HTTP/1 request/response
parsers and serializers, per-connection framing including Content-Length and bounded
chunked request bodies, exact method/path routing, Linux epoll reactor, WebSocket frame
and bounded message-session primitives, generic bounded DB connection pool, and an
optional simdjson DOM adapter. It is not yet a complete production framework.

## Implemented components

### Runtime and memory
- Process-allowed CPU discovery and explicit current-thread affinity.
- Linux NUMA node discovery from sysfs, intersected with process-allowed CPUs.
- Linux mmap-backed monotonic PMR arena with optional explicit MPOL_BIND policy;
  best-effort fallback is reported, and strict binding fails if unavailable.
- Fixed-capacity SPSC and lock-free MPMC queues; MPMC is stress-tested with four
  concurrent producers and consumers.
- Bounded MPMC worker pool with fixed queue capacity, no-allocation submission,
  queue-full backpressure, drain-on-stop and wait-until-idle support.
- Pinned workers and the fixed-topology pinned scheduler retain explicit
  single-producer contracts.
- Fixed-capacity timer min-heap.
- Fixed-buffer monotonic PMR resource with no heap fallback.

### HTTP/1
- Linux non-blocking IPv4 TCP acceptor and epoll-driven HTTP/1 server, with optional
  OpenSSL TLS and WebSocket Upgrade/message handling.
- Fixed per-connection HTTP receive/transmit storage; capacities are selected at compile
  time. A server may receive a caller-owned `std::pmr::memory_resource` for its
  connection table; that resource must outlive the server. Connection slots are drawn
  from a preallocated O(1) free-list; accept and slot release do not scan the whole
  connection table. Larger WebSocket reassembly/output storage is allocated once per
  successful Upgrade, not reserved in every ordinary HTTP connection slot.
- Content-Length and chunked request framing, persistent HTTP/1.1 connections,
  pipelined requests, partial writes and explicit close policy.
- Chunked decoding occurs inside bounded connection state; decoded body is stored in
  a fixed per-connection arena and consumed bytes preserve the next pipelined request.
- Chunked trailer validation rejects framing headers such as Content-Length and Host.
- Request writer and response parser/serializer use caller-provided bounded buffers.
- Response parser supports Content-Length, chunked bodies, HEAD/no-body statuses and
  close-delimited responses at EOF. The client decodes chunked bodies into a fixed
  output buffer and validates trailers; unsupported transfer codings are rejected.
- `HttpRouter` registers exact method/path handlers before start, strips query strings
  for path lookup, performs allocation-free dispatch, and emits a bounded 404 response
  for unknown paths. `Http1Server` can be constructed directly from the router.
- HTTP request/response views point into caller/connection-owned buffers and expire
  when those buffers are moved, mutated or released.
- `set_idle_timeout()` closes inactive keep-alive and WebSocket connections; the
  default is 60 s (so idle peers cannot hold fixed connection slots forever) and
  zero disables it (call before start). Connections with an active async handler
  are not reclaimed while worker code owns their request views.
- `stats()` returns relaxed atomic counters for accepted/rejected/closed/active
  connections, parsed/malformed requests, overload responses, bytes in/out, TLS
  handshakes and WebSocket activity. Fields are independently sampled, not a
  transactionally consistent snapshot.
- By default, user handlers execute synchronously on the event-loop thread and must not block.
- Optional `enable_async_workers(n)` executes handlers on a bounded MPMC worker pool;
  handlers must be thread-safe. While a worker owns a request view, the server pauses
  socket reads for that connection. Completed responses enter a preallocated MPMC
  completion ring and wake the event loop; normal completion processing is proportional
  to completions rather than the full connection table. If the ring fills, an atomic
  overflow flag triggers a bounded recovery scan using per-connection completion state.
  Task-queue saturation returns a bounded `503 Service Unavailable` response and closes
  that connection; queues never grow. Task/completion capacity is fixed at compile time.
- Http1Client is a bounded synchronous client with one-shot `perform()` /
  `perform_tls()` methods and sequential persistent `perform_keep_alive()` /
  `perform_tls_keep_alive()` methods. Keep-Alive reuses one exclusive socket only for
  the same host, port and TLS context; response framing and Connection headers are
  checked before reuse. `disconnect()` closes it explicitly. It does not pipeline or
  multiplex concurrent requests. DNS uses the system resolver and may block outside
  the I/O timeout.
- `Http1ClientPool<N>` preconstructs a fixed client array and hands out exclusive
  move-only leases from a bounded free-list. Different leases can run concurrently;
  each client can reuse its own sequential HTTP/TLS Keep-Alive connection. Acquisition
  uses a mutex/condition variable and blocks or times out; never acquire on an event-loop
  thread. `close()` wakes waiters and disconnects idle clients immediately. Checked-out
  leases remain valid and disconnect their client when returned after pool close.

### TLS
- Optional OpenSSL TLS context/session with TLS 1.2 minimum, compression and
  renegotiation disabled, client certificate-chain and peer identity verification by
  default, DNS SNI/hostname checks, IPv4/IPv6 IP-SAN checks, caller-provided trust
  anchors, and non-blocking WANT_READ/WANT_WRITE result states.
- Linux CI performs a local TLS handshake with a generated self-signed certificate,
  explicitly adds it to the client trust store, validates the localhost SAN, and
  exchanges encrypted application data.
- HTTPS is exercised end-to-end over loopback TCP in Linux CI: both the low-level TLS
  session and Http1Client::perform_tls() verify the test certificate and localhost SAN
  before encrypted HTTP exchange.

### Networking and routing
- Character-trie exact method/path router; registration allocates, lookup does not.
- Linux epoll + eventfd reactor.
- `Http1ServerGroup` starts independent event loops/listeners pinned across allowed CPUs.
  Its listeners share the selected port with `SO_REUSEPORT`; initial Workers are selected
  round-robin across available NUMA nodes before additional CPUs are taken from a node.
  Each worker owns its own fixed connection table, reactor and atomic metrics. When sysfs
  exposes the CPU's NUMA node, the connection table is allocated from a per-worker
  `NumaArena`. The constructor accepts `NumaBindPolicy::best_effort` (default) or
  `NumaBindPolicy::require_bound`; strict mode rejects missing node mappings or denied
  `mbind` rather than silently falling back. `worker_affinity()` reports the CPU, NUMA
  node, binding status and native error. Application handlers and shared contexts must
  be thread-safe; memory capacity scales with worker count. The group also exposes
  `stop_gracefully(timeout)` to drain all worker listeners together.
- Low-level single-owner io_uring ring with SQE/CQE mapping, accept/recv/send/close/cancel preparation, submission, waiting and
  completion consumption. It is independently tested with a NOP operation when the
  kernel and environment permit it; the HTTP server still uses epoll, not io_uring.
  Registration objects are caller-owned and must outlive
  registration. Register/modify/remove/run operations are single-owner; wake is
  cross-thread safe.

### WebSocket
- Frame parser validates canonical lengths, RSV/opcode rules, control-frame limits,
  masking policy and bounded payload copying.
- Bounded receive session validates continuation order, allows interleaved control
  frames, reassembles fragments, validates UTF-8 and close codes, and bounds message
  size.
- Frame encoder writes into caller storage. Client masking keys must be generated by
  the caller using a secure random source.
- RFC 6455 HTTP/1.1 opening-handshake validation and 101 response generation use
  OpenSSL SHA-1/Base64 and enforce method, version, Upgrade/Connection tokens,
  canonical 16-byte client keys and singleton handshake headers.
- Optional live WebSocket Upgrade is integrated into the HTTP server. It accepts
  masked client frames, reassembles bounded messages, invokes a synchronous callback,
  sends unmasked server frames, automatically answers Ping with Pong, and echoes Close.
  Text replies are UTF-8 validated; application callbacks are synchronous and must not
  block. Message/input/output capacities are fixed at compile time.
- Linux CI exercises a real loopback Upgrade, text echo, Ping/Pong and Close handshake.
  Subprotocol/extension negotiation, fragmented outbound messages, async callbacks
  and per-message compression remain unsupported.

### Database and JSON
- Generic bounded blocking connection pool with RAII leases, timeout acquisition,
  close notification and outstanding-lease lifetime safety.
- Optional SQLite adapter with prepared statements, typed bindings, text/blob/null
  reads, busy timeout and explicit transactions; Linux CI runs an in-memory SQL test.
- Optional libpq PostgreSQL adapter with parameterized sync queries, bounded parameter
  storage, explicit transactions and non-blocking send/flush/consume/result APIs.
  A dedicated CI service job verifies sync queries, rollback and async completion.
- simdjson DOM adapter is built and exercised in Linux CI when the system package is
  available; Windows retains a clean optional fallback when no package is installed.
  Parser instances are stateful and must be owned by one thread.
- SQLite and PostgreSQL adapters are optional system-library integrations; production
  credentials, migrations, connection-pool wiring and operational policies remain
  application responsibilities.

## Benchmarks

Build the standalone HTTP/1 Keep-Alive benchmark:

    cmake -S experimental/drogonx -B build/drogonx-bench -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DDROGONX_BUILD_BENCHMARKS=ON
    cmake --build build/drogonx-bench --parallel
    ./build/drogonx-bench/drogonx_http1_bench --threads 8 --requests 50000

The benchmark runs persistent HTTP/1.1 loopback clients against the epoll server and
reports completed requests, failures, elapsed time, requests/second and P50/P95/P99
latency in microseconds. Use `--workers 1` for a single listener or `--workers N` for
an `Http1ServerGroup` with N SO_REUSEPORT listeners and independent event loops. Results
depend on CPU, kernel, compiler, power policy, client/server thread counts and loopback
contention. It sets
no pass/fail throughput threshold and is not a comparison against Drogon/Trantor;
compare implementations on the same machine with the same compiler, payload,
connection policy and client load.

## Fuzzing

With Clang and libFuzzer installed:

    cmake -S experimental/drogonx -B build/drogonx-fuzz -DCMAKE_CXX_COMPILER=clang++ -DBUILD_TESTING=OFF -DDROGONX_BUILD_FUZZERS=ON
    cmake --build build/drogonx-fuzz --parallel
    ./build/drogonx-fuzz/drogonx_fuzz_http_request -runs=10000
    ./build/drogonx-fuzz/drogonx_fuzz_http_response -runs=10000
    ./build/drogonx-fuzz/drogonx_fuzz_chunked_body -runs=10000
    ./build/drogonx-fuzz/drogonx_fuzz_websocket_frame -runs=10000
    ./build/drogonx-fuzz/drogonx_fuzz_websocket_session -runs=10000

Dedicated CI jobs compile the benchmark, run a small loopback smoke test and execute
bounded libFuzzer smoke runs for HTTP request/response parsing, chunked decoding,
WebSocket frame parsing and WebSocket session state. They validate build/runtime safety
only; they do not produce publishable performance claims.

## Build, install and consume

Build and test from the repository:

    cmake -S experimental/drogonx -B build/drogonx -DCMAKE_BUILD_TYPE=Release
    cmake --build build/drogonx --parallel
    ctest --test-dir build/drogonx --output-on-failure

Install a reusable CMake package:

    cmake --install build/drogonx --prefix /your/prefix

Then consume it from another CMake project:

    find_package(DrogonX 0.2 CONFIG REQUIRED)
    target_link_libraries(your_target PRIVATE
        DrogonX::Runtime DrogonX::HTTP DrogonX::Server
        DrogonX::Client DrogonX::TLS DrogonX::WebSocket
        DrogonX::DB DrogonX::SQLite DrogonX::Postgres DrogonX::Json)

Optional external dependencies are discovered by the installed package config only
when they were available while configuring the DrogonX build. Linux additionally
exports the `DrogonX::IoUring` target.

GitHub Actions builds Linux and Windows Debug/Release and runs Linux ASan + UBSan.
Linux NUMA, epoll, HTTP server and synchronous client primitives are Linux-only.

## Important contracts

- SPSC queue, worker and scheduler submission each have single-producer contracts.
- Stop workers only after producers stop submitting; task context remains caller-owned.
- NUMA binding is not assumed successful: inspect binding_status and binding_error.
- Destroy arena objects and release all arena pointers before reset.
- Publish router only after registration is complete; do not mutate during lookup.
- HTTP request/response views refer to backing buffers and must not outlive them.
- Full connection buffers reject more input rather than silently grow.
- HTTP user handlers run synchronously on the event-loop thread. They must not block.
- The synchronous client timeout covers socket connect/send/read but not blocking DNS
  resolver time.
- WebSocket session payload spans refer to internal session buffers and may be
  overwritten by a later next() call; consume/copy each event before advancing.
- Database acquisition blocks or times out intentionally; it does not make a driver
  asynchronous.

## Remaining production milestones

1. A persistent/non-blocking HTTP client with connection pooling, robust cancellation,
   bounded DNS resolution and request pipelining policy.
2. Integrate io_uring as an optional HTTP transport backend with runtime feature
   detection, epoll fallback, cancellation and full socket-level correctness tests.
3. HTTP/2 support, then HTTP/3/QUIC only after protocol and dependency audits.
4. Public JSON request/response APIs with explicit ownership/lifetime rules, typed
   serialization and simdjson-enabled tests.
5. Production database pool wiring, migrations, transaction-scoped leases, cancellation,
   reconnect/backoff and non-blocking PostgreSQL integration with the event loop.
6. WebSocket subprotocol negotiation, fragmented outbound messages, bounded asynchronous
   callbacks, graceful close deadlines and optional extension negotiation.
7. Production configuration, structured logging, metrics/tracing hooks, graceful server
   shutdown, signal integration, certificate reload and resource-limit controls.
8. Broader fuzz corpora, longer-running sanitizer/fuzzer campaigns, multi-client stress,
   slow-client/backpressure tests and fault injection.
9. Reproducible benchmark suites for latency percentiles, throughput, CPU, allocations,
   RSS and scaling against Drogon/Trantor, Actix Web and other comparable servers on
   identical hardware and workload configurations.

The goal is best-in-class latency and resource efficiency, not a predetermined benchmark
claim. Targets such as 20 million requests/second depend on hardware, protocol, payload,
connection model and measurement method; they are not guarantees. Publish numbers only
with reproducible workloads and raw results.
