# DrogonX Runtime Foundation (experimental)

This directory is an isolated experimental foundation for a future high-performance
runtime alongside the existing Drogon/Trantor implementation.

**It is not wired into the production Drogon target and makes no performance claim.**
The root CMakeLists.txt, main branch, and existing Drogon behavior remain unchanged.

## First milestone

- Discover CPUs allowed to the current process (Linux affinity mask; Windows process
  affinity mask; portable hardware-concurrency fallback elsewhere).
- Pin the calling worker thread to an explicitly selected CPU. CPU assignment policy
  remains with the caller; this avoids hidden global state shared by thread pools.
- Provide a fixed-capacity SPSC queue with no runtime allocation, bounded memory,
  cache-line-separated producer/consumer counters, and acquire/release publication.
- Provide a fixed-buffer PMR resource that never grows or falls back to the heap.\n- Provide a pinned worker with a bounded SPSC task queue, no task-queue allocation, C++20 atomic wait/notify, and drain-on-stop semantics.
- Test queue semantics, wraparound, concurrent transfer, bounded allocation,
  alignment, reset behavior, and CPU discovery.

## Build and test

From this directory:

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build --parallel
    ctest --test-dir build --output-on-failure

Linux affinity support uses the process's actual sched affinity mask and dynamically
sized CPU sets. Windows support uses the process affinity mask and current processor
group; multi-group placement needs a later group-aware implementation. Other platforms
report affinity as unsupported rather than pretending pinning succeeded.

## Contracts and limitations

- BoundedSpscQueue<T, N> is strictly single-producer/single-consumer. Calling try_push
  from multiple producers or try_pop from multiple consumers is invalid.
- T must be trivially copyable; capacity must be a power of two.
- A full queue returns false; it never silently allocates or grows.
- FixedBufferResource is monotonic: deallocate is a no-op. Call reset only after every
  object allocated from it has been destroyed and no pointer is retained.
- pin_current_thread() pins only the calling thread. It does not choose CPUs, reserve
  cores, or alter other thread pools.
- Affinity is not automatically faster. Pinning can hurt when it ignores NUMA, SMT
  siblings, container quotas, or the workload's I/O behavior.

## Roadmap

1. Validate this foundation with Linux/Windows CI and sanitizers.
2. Add a worker topology planner (NUMA nodes, physical cores, SMT siblings, reserved
   CPUs, and cpuset/cgroup constraints).
3. Add bounded MPSC/MPMC submission only where measurements justify it.
4. Integrate an opt-in runtime adapter with Trantor through explicit ownership and
   backpressure boundaries; do not run two schedulers on the same cores by default.
5. Build reproducible HTTP, HTTP-client, JSON, database, WebSocket, and memory
   benchmarks against Drogon, Actix Web, and other baselines.

The goal is best-in-class latency, throughput, and resource efficiency. Numbers such
as 20 million HTTP requests/second are workload- and hardware-dependent targets, not
guarantees. No throughput claim is made until reproducible benchmarks exist.
