# DrogonX — experimental high-performance C++ framework

DrogonX is an isolated C++20 framework/runtime effort under this directory. It is
developed alongside the repository's existing Drogon/Trantor implementation and does
not replace that implementation or modify the root production CMake project.

**Current status: bounded runtime primitives, timer heap, NUMA topology/arena primitives,
a Linux non-blocking HTTP/1 server and connection state, response writing and chunked
decoding primitives, exact method/path routing, Linux epoll reactor, WebSocket frame
parsing, generic bounded database pool, and an optional simdjson DOM adapter. It is not
yet a finished production framework.**

## Implemented components

### Runtime and resource management
- Process-allowed CPU discovery and explicit current-thread affinity.
- Linux NUMA node discovery from sysfs, intersected with process-allowed CPUs.
- Linux mmap-backed monotonic PMR arena with optional explicit MPOL_BIND policy;
  best-effort fallback is reported, while strict policy fails instead of claiming success.
- Fixed-capacity SPSC queue, pinned workers, and fixed-topology round-robin scheduler.
- Fixed-buffer monotonic PMR resource with no heap fallback.
- Fixed-capacity timer min-heap with schedule, cancel, next-deadline and expiry callbacks.

### HTTP/1 server and client-side foundations
- Linux non-blocking IPv4 TCP acceptor and epoll-driven HTTP/1 server.
- Fixed per-connection receive and transmit storage; capacity is chosen at compile time.
- Content-Length request parsing, persistent HTTP/1.1 connections, pipelined requests,
  partial writes, and explicit close policy.
- Response writer derives Content-Length and writes into caller-provided bounded storage.
- Chunked transfer decoder with bounded output and trailer validation; it is not yet
  integrated into the live connection state machine.
- HTTP request views are zero-copy and valid only while the owning connection buffer
  remains stable.
- The server currently supports IPv4/Linux and synchronous user handlers on its event
  loop. It does not yet provide an HTTP client, TLS, HTTP/2 or HTTP/3.

### Networking and routing
- Character-trie exact method/path router; registration allocates, lookup does not.
- Linux epoll + eventfd reactor. Registration objects are caller-owned and must outlive
  registration. Register/modify/remove/run operations are single-owner; wake is
  cross-thread safe.

### WebSocket
- Single-frame parser with canonical length validation, RSV/opcode checks, control
  frame limits, masking policy and bounded unmasking.
- Fragmentation, UTF-8, ping/pong, close handshake, extension negotiation and connection
  flow control still need a protocol state machine and live socket integration.

### Database and JSON
- Generic bounded blocking connection pool with RAII leases, timeout acquisition,
  close notification and outstanding-lease lifetime safety.
- Optional simdjson DOM adapter enabled when a compatible CMake package is found.
  Parser instances are stateful and must be owned by one thread.

## Build and test

    cmake -S experimental/drogonx -B build/drogonx -DCMAKE_BUILD_TYPE=Release
    cmake --build build/drogonx --parallel
    ctest --test-dir build/drogonx --output-on-failure

GitHub Actions builds Linux and Windows Debug/Release and runs Linux ASan + UBSan.
Linux NUMA, epoll and HTTP server primitives are built/tested on Linux only.

## Contracts

- SPSC queue, worker and scheduler submission each have single-producer contracts.
- Stop workers only after producers stop submitting; task context remains caller-owned.
- NUMA binding is not assumed successful: inspect binding_status and binding_error.
- Destroy arena objects and release all arena pointers before reset.
- Publish router only after registration is complete; do not mutate during lookup.
- HTTP request views refer to connection-owned input and expire when that storage moves,
  changes or is released.
- Full connection buffers close/reject input rather than grow without a bound.
- HTTP user handlers execute synchronously on the server's event-loop thread. They must
  not block; offload slow work to bounded workers and hand results back to the loop.
- Database acquisition blocks or times out intentionally; it does not make a driver
  asynchronous.
- WebSocket frame parsing is not a complete WebSocket connection.

## Remaining end-to-end work

1. HTTP async handler completion, bounded worker handoff, overload policy and
   application-level backpressure.
2. HTTP client, DNS resolver, connect timeout, retries and TLS/kTLS integration.
3. io_uring backend with runtime feature detection, fallback and correctness tests.
4. Chunked decoding integrated into incremental connections and broader HTTP validation.
5. WebSocket connection state machine and live socket integration.
6. HTTP/2 and HTTP/3 support through audited protocol implementations and tests.
7. simdjson-enabled CI dependency and request/response JSON APIs.
8. Database driver adapters, transactions, cancellation policy and async completion.
9. Observability, fuzzing, graceful overload tests, and reproducible performance
   benchmarks against Drogon/Trantor, Actix Web and relevant alternatives.

The goal is best-in-class latency and resource efficiency, not a predetermined benchmark
claim. Targets such as 20 million requests/second depend on hardware, protocol, payload,
connection model and measurement method; they are not guarantees. Publish numbers only
with reproducible workloads and raw results.
