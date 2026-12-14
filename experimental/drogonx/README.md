# DrogonX — experimental high-performance C++ framework

DrogonX is an isolated C++20 framework/runtime effort under this directory. It is
developed alongside the repository's existing Drogon/Trantor implementation and does
not replace that implementation or modify the root production CMake project.

**Current status: bounded runtime primitives, timers, HTTP/1 request parsing and
connection state, response writing and chunked decoding, exact method/path routing,
Linux epoll reactor, WebSocket frame parsing, generic bounded database pool, and an
optional simdjson DOM adapter. It is not yet a finished production framework.**

## Implemented components

### Runtime and resource management
- Process-allowed CPU discovery and explicit current-thread affinity.
- Fixed-capacity SPSC queue and pinned workers.
- Fixed-topology pinned scheduler with round-robin bounded submission.
- Fixed-buffer monotonic PMR resource with no heap fallback.
- Fixed-capacity timer min-heap with schedule, cancel, next-deadline, and expiry
  callbacks; no dynamic allocation after construction.

### HTTP/1
- Zero-copy request parser with bounded headers and Content-Length framing.
- Bounded per-connection state with fixed receive/transmit buffers.
- Partial response writes and pipeline boundary preservation between requests.
- Response writer that derives Content-Length and writes to caller-provided storage.
- Chunked transfer decoder with bounded output and trailer validation.
- The connection state currently uses Content-Length framing. Integrating chunked
  decoding into incremental connections and enforcing keep-alive/close policy remain
  separate tasks.

### Networking and routing
- Character-trie exact method/path router; registration allocates, lookup does not.
- Linux epoll + eventfd reactor primitive. Registration objects are caller-owned and
  must outlive registration. Register/modify/remove/run operations are single-owner;
  wake is safe from another thread.

### WebSocket
- Single-frame parser with canonical length validation, RSV/opcode checks, control
  frame limits, masking policy, and bounded unmasking.
- Fragmentation, UTF-8, ping/pong, close handshake, extension negotiation and
  per-connection flow control still need a protocol state machine.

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
Linux epoll is built/tested on Linux only.

## Contracts

- SPSC queue, worker and scheduler submission each have single-producer contracts.
- Stop workers only after producers stop submitting; task context remains caller-owned
  until execution completes.
- Destroy all arena objects and release all arena pointers before PMR reset.
- Publish router only after registration is complete; do not mutate it during lookup.
- HTTP request views refer to caller-owned input and expire when that storage moves,
  changes, or is released.
- The HTTP connection state copies into fixed buffers. When capacity is exhausted it
  reports backpressure instead of growing.
- Database acquisition blocks or times out intentionally; it does not make the
  database driver itself asynchronous.
- WebSocket frame parsing is not equivalent to a complete WebSocket connection.

## Remaining end-to-end work

1. NUMA topology, cpuset/cgroup awareness, per-node arenas and memory placement.
2. Complete HTTP transport: non-blocking TCP acceptor, connection lifecycle,
   keep-alive/close policy, chunked integration, overload/backpressure and graceful
   shutdown.
3. HTTP server/client, DNS resolver, connect timeouts and TLS/kTLS.
4. io_uring backend with runtime feature detection, fallback and correctness tests.
5. Complete WebSocket state machine and connection integration.
6. Real simdjson CI dependency and request/response JSON APIs.
7. Database driver adapters, transaction/cancellation policy and asynchronous completion.
8. Observability, metrics, tracing, error handling, fuzzing and load tests.
9. Reproducible latency, throughput, CPU and memory benchmarks against Drogon/Trantor,
   Actix Web and relevant alternatives.

The goal is best-in-class latency and resource efficiency, not a predetermined benchmark
claim. Targets such as 20 million requests/second depend on hardware, protocol,
payload, connection model and measurement method; they are not guarantees. Publish
numbers only with a reproducible workload and raw results.
