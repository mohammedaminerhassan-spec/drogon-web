#pragma once

#include <ultrantor/utils/NonCopyable.h>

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

namespace ultrantor
{
inline bool affinityDisabledByEnvironment()
{
    const char *value = std::getenv("ULTRANTOR_NO_AFFINITY");
    if (value == nullptr || value[0] == '\0')
        return false;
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
        return true;
    return !(std::strcmp(lowered, "0") == 0 ||
             std::strcmp(lowered, "false") == 0 ||
             std::strcmp(lowered, "no") == 0 ||
             std::strcmp(lowered, "off") == 0);
}
inline unsigned hardwareConcurrencyPerCore()
{
    return std::thread::hardware_concurrency();
}
inline int currentCore()
{
#if defined(__linux__)
    const int cpu = ::sched_getcpu();
    return cpu;
#else
    return -1;
#endif
}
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
inline bool clearCurrentThreadAffinity()
{
#if defined(__linux__)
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

}
