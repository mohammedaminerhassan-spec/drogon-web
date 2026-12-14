# DrogonX — experimental high-performance framework

DrogonX is being developed as an isolated C++20 runtime and networking framework
alongside the existing Drogon/Trantor code. The existing production implementation,
root CMake project, and `main` branch are not replaced or modified by this work.

**Status: runtime and HTTP parsing foundations only. This is not yet a complete
HTTP server, client, database layer, WebSocket stack, or production-ready framework.
No throughput or memory-efficiency superiority is claimed.**

## Implemented components

### Runtime

- Process-allowed CPU discovery (Linux affinity mask, Windows process mask, portable
  hardware-concurrency fallback).
- Explicit current-thread CPU affinity.
- Fixed-capacity SPSC queue with cache-line-separated counters and acquire/release
  publication.
- Fixed-buffer monotonic PMR resource that never grows or falls back to the heap.
- `PinnedWorker`: one pinned worker, bounded task queue, C++20 atomic wait/notify,
  and drain-on-stop behavior.
- `PinnedScheduler`: fixed worker topology, round-robin queue selection, bounded
  submission, and no allocation on the submission path.

### HTTP foundation

- Zero-copy HTTP/1.x request-head and Content-Length body views.
- Bounded header count, header bytes, and body bytes.
- Strict request-line and header-token validation.
- Duplicate Host and Content-Length rejection; HTTP/1.1 Host requirement.
- Explicit rejection of Transfer-Encoding until a separately tested streaming
  decoder is implemented.
- Reports the exact consumed byte count, allowing a connection layer to retain
  pipelined bytes for the next parse.

The parser returns views into the caller's input buffer. The caller must keep that
buffer alive and unchanged while using the request view.

## Build and test

From this directory:

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build --parallel
    ctest --test-dir build --output-on-failure

The dedicated GitHub Actions workflow builds Linux and Windows Debug/Release
configurations and runs Linux ASan + UBSan.

## Contracts and limitations

- `BoundedSpscQueue<T, N>` is strictly single-producer/single-consumer. Multiple
  producers or consumers are invalid.
- `PinnedWorker::submit` and `PinnedScheduler::submit` each have one-producer
  contracts. Stop only after the producer has stopped submitting.
- Task context lifetime remains the caller's responsibility until task execution.
- Full queues reject work; they do not allocate, grow, or silently drop accepted work.
- `FixedBufferResource` is monotonic. Destroy all allocated objects and release all
  pointers before calling `reset()`.
- CPU pinning is explicit and not automatically faster. NUMA locality, SMT siblings,
  cpusets, quotas, interrupts, and I/O behavior must inform the final placement policy.
- The HTTP parser currently supports Content-Length framing only. It does not yet
  implement chunked decoding, connection management, TLS, HTTP/2, or HTTP/3.

## Roadmap

1. NUMA-aware topology discovery and per-node memory arenas.
2. Scheduler lifecycle, cancellation, timers, work stealing, and justified MPSC
   submission paths, each with concurrency and sanitizer tests.
3. Incremental HTTP connection state machine, safe pipelining, chunked decoding,
   response writer, backpressure, and socket transport.
4. HTTP server and client with Linux io_uring/epoll paths and a portable fallback.
5. simdjson integration behind a stable JSON API, with allocation and throughput tests.
6. WebSocket, TLS/kTLS where supported, database pools, and bounded async I/O.
7. Reproducible benchmarks against Drogon/Trantor, Actix Web, and other baselines.

The ambition is best-in-class latency, throughput, and resource efficiency. Targets
such as 20 million HTTP requests/second depend on hardware, protocol, payload,
connections, and benchmark methodology; they are not guarantees. Publish numbers
only with reproducible workloads, raw results, and correctness checks.
