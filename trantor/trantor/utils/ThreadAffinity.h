#pragma once

#include <trantor/utils/NonCopyable.h>

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <pthread.h>
#include <sched.h>
#endif

namespace trantor
{

// Thread-per-core helpers for event-loop threads.
//
// On Linux these wrap sched_getcpu() and pthread_setaffinity_np().
// On every other platform they are harmless no-ops: pinning always
// returns false and currentCore() returns -1, so callers can use
// them unconditionally and simply continue without affinity.
//
// Intent: one event-loop thread per core.  A pool sized with
// hardwareConcurrencyPerCore() loop threads can pin each thread to
// a distinct core (see EventLoopThread) to keep its poller, timers
// and buffers cache-local.  Affinity is an optimization only:
// every helper here fails soft and callers must keep working when
// pinning is refused (for example inside a restrictive cpuset).

// Returns true when the TRANTOR_NO_AFFINITY environment variable
// holds a truthy value ("1", "true", "on", "yes", or any other
// non-empty value except "0", "false", "no" and "off").  This is
// the opt-out switch for the default per-core pinning of
// EventLoopThreadPool loop threads on Linux.
inline bool affinityDisabledByEnvironment()
{
    const char *value = std::getenv("TRANTOR_NO_AFFINITY");
    if (value == nullptr || value[0] == '\0')
        return false;
    // Case-insensitive comparison against the common false values.
    char lowered[16];
    size_t i = 0;
    for (; value[i] != '\0' && i + 1 < sizeof(lowered); ++i)
    {
        char c = value[i];
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        lowered[i] = c;
    }
    lowered[i] = '\0';
    if (value[i] != '\0')
        return true;  // longer than any false value
    return !(std::strcmp(lowered, "0") == 0 ||
             std::strcmp(lowered, "false") == 0 ||
             std::strcmp(lowered, "no") == 0 ||
             std::strcmp(lowered, "off") == 0);
}

// Number of logical cores the host reports.  Used as the intent
// for per-core sizing: one loop thread per core up to this count.
inline unsigned hardwareConcurrencyPerCore()
{
    return std::thread::hardware_concurrency();
}

// CPU the calling thread is currently running on, or -1 when the
// platform (or the kernel) cannot report it.
inline int currentCore()
{
#if defined(__linux__)
    const int cpu = ::sched_getcpu();
    return cpu;
#else
    return -1;
#endif
}

// CPUs in the calling thread affinity mask, ascending.  Falls
// back to 0..hardware_concurrency-1 when the mask cannot be read.
inline std::vector<int> onlineCpuIds()
{
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    if (::sched_getaffinity(0, sizeof(set), &set) == 0)
    {
        std::vector<int> cpus;
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
        {
            if (CPU_ISSET(cpu, &set))
                cpus.push_back(cpu);
        }
        if (!cpus.empty())
            return cpus;
    }
#endif
    const unsigned count = std::thread::hardware_concurrency();
    std::vector<int> cpus;
    for (unsigned cpu = 0; cpu < count; ++cpu)
        cpus.push_back(static_cast<int>(cpu));
    return cpus;
}

// Pin the calling thread to a single cpu.  Returns false without
// side effects on non-Linux platforms, for out-of-range cpus, or
// when the kernel refuses the request.
inline bool pinCurrentThreadToCpu(int cpu)
{
#if defined(__linux__)
    if (cpu < 0 || cpu >= CPU_SETSIZE)
        return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return ::pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#else
    (void)cpu;
    return false;
#endif
}

// Remove any single-cpu pin from the calling thread by restoring
// the full online-cpu mask.  No-op outside Linux.
inline bool clearCurrentThreadAffinity()
{
#if defined(__linux__)
    // onlineCpuIds() reads the current mask, which after pinning
    // holds only the pinned cpu, so it cannot restore the
    // original mask.  Ask the kernel for every cpu instead and
    // fall back to the reported core range if that is rejected.
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
        CPU_SET(cpu, &set);
    if (::sched_setaffinity(0, sizeof(set), &set) == 0)
        return true;
    unsigned count = std::thread::hardware_concurrency();
    if (count == 0)
        count = 1;
    CPU_ZERO(&set);
    for (unsigned cpu = 0; cpu < count && cpu < CPU_SETSIZE; ++cpu)
        CPU_SET(static_cast<int>(cpu), &set);
    return ::sched_setaffinity(0, sizeof(set), &set) == 0;
#else
    return false;
#endif
}

}  // namespace trantor
