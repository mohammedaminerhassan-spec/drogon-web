# DrogonX — experimental high-performance C++ framework

DrogonX is an isolated C++20 framework/runtime experiment under this directory. It is
developed alongside the repository's existing Drogon/Trantor implementation; it does
not replace that implementation or modify the root production CMake project.

**Current status: runtime primitives, HTTP/1 parsing/writing/framing, a radix-style
exact-path router, a Linux epoll reactor primitive, WebSocket frame parsing, a bounded
generic connection pool, and optional simdjson adapter. This is not yet a complete
production HTTP server or a finished replacement for Drogon.**

## Implemented components

### Runtime
- Process-allowed CPU discovery and explicit current-thread affinity.
- Fixed-capacity SPSC queue with cache-line-separated counters and acquire/release
  publication.
- Fixed-buffer monotonic PMR resource with no heap fallback.
- Pinned worker with bounded task submission, C++20 atomic wait/notify, and drain-on-stop.
- Fixed worker topology scheduler with round-robin submission.

### HTTP/1 foundation
- Zero-copy request parsing with bounded headers and Content-Length bodies.
- Exact consumed-byte reporting to preserve pipelined input boundaries.
- Response writer that emits a derived Content-Length into caller-provided storage.
- Chunked transfer decoder with bounded output, trailer validation, and framing-header
  rejection in trailers.
- The request parser intentionally rejects Transfer-Encoding until the connection layer
  can safely combine it with the chunk decoder.

### Networking and routing
- Character-trie exact method/path router. Registration allocates; lookup does not.
- Linux epoll + eventfd reactor primitive. Registration objects are caller-owned and
  must outlive their registration. The loop's registration operations are single-owner;
  wake is cross-thread safe.

### WebSocket
- RFC 6455 single-frame parser with canonical extended-length validation, RSV/opcode
  validation, control-frame limits, mask-direction policy, and bounded payload copy.
- Fragmentation sequencing, UTF-8 validation, ping/pong scheduling, and close-handshake
  management still belong in a higher-level connection state machine.

### Database and JSON
- Generic bounded blocking connection pool with RAII leases, timeout acquisition,
  close notification, and state lifetime retained by outstanding leases.
- Optional simdjson DOM adapter is enabled when a compatible CMake package target is
  discoverable. Each parser instance is stateful and must be owned by one thread.

## Build and test

    cmake -S experimental/drogonx -B build/drogonx -DCMAKE_BUILD_TYPE=Release
    cmake --build build/drogonx --parallel
    ctest --test-dir build/drogonx --output-on-failure

The dedicated Actions workflow builds Linux and Windows Debug/Release configurations
and runs Linux ASan + UBSan. The Linux epoll component is compiled and tested only on
Linux; other platforms do not expose that Linux-specific class.

## Important contracts

- SPSC queue, worker and scheduler submission each have a single-producer contract.
  Stop only after producers have stopped submitting.
- Task context memory remains caller-owned until execution completes.
- Fixed-buffer resource reset is legal only after all allocated objects are destroyed
  and no pointer into the arena remains in use.
- Router registration is not concurrent with lookup. Build routes before publishing
  the router to request-processing threads.
- HTTP parser views reference caller-owned input and become invalid when that storage
  moves, changes, or is released.
- ResponseWriter writes one response per caller-provided output buffer. It controls
  Content-Length and Connection framing; callers must not inject those headers.
- Chunked decoder restarts from the beginning when called with a larger accumulated
  input. Integrate it with a per-connection state machine before serving chunked traffic.
- Database pool acquisition blocks or times out by design; database I/O itself is not
  made non-blocking by the pool.
- The WebSocket parser handles frames, not the complete WebSocket protocol state machine.

## Remaining framework work

The next engineering milestones are not cosmetic wrappers; they need complete
implementations and end-to-end tests:

1. NUMA topology discovery, cgroup/cpuset awareness, per-node arenas, and memory policy.
2. A bounded per-connection HTTP state machine, keep-alive, pipelining, safe chunked
   integration, response queues, read/write backpressure, and connection lifecycle.
3. A real non-blocking TCP acceptor and HTTP server integrated with epoll, plus an
   io_uring backend with feature detection and a supported fallback.
4. HTTP client, DNS/resolver behavior, connect timeout, TLS, and verified kTLS paths.
5. WebSocket connection state machine: fragmentation, UTF-8, control frames, ping/pong,
   close handshake, limits, and backpressure.
6. simdjson-enabled request/response API and tests using the actual dependency in CI.
7. Database driver adapters, cancellation/timeouts, pool health, transaction policy,
   and async completion integration.
8. Timers, cancellation, graceful shutdown, observability, and bounded overload behavior.
9. Reproducible correctness, fuzz, sanitizer, latency, throughput, and memory benchmarks
   against Drogon/Trantor and other baselines.

The ambition is best-in-class performance and resource efficiency. No performance
superiority is claimed yet. Targets such as 20 million requests/second are workload-
and hardware-dependent goals, not guarantees; publish a number only with reproducible
hardware, configuration, workload, correctness validation, and raw results.
