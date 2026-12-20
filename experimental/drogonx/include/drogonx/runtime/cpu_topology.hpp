#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
// Exclude the legacy winsock.h that windows.h would otherwise pull in:
// it conflicts with the winsock2.h pulled in via ws2tcpip.h by net/tls.hpp
// when both headers appear in one translation unit.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__linux__)
#include <algorithm>
#include <cerrno>
#include <sched.h>
#include <unistd.h>
#include <pthread.h>
#endif

namespace drogonx::runtime
{
using CpuId = std::uint32_t;

enum class AffinityStatus { applied, invalid_cpu, unsupported, system_error };

struct AffinityResult
{
    AffinityStatus status{AffinityStatus::unsupported};
    int native_error{0};
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return status == AffinityStatus::applied;
    }
};

[[nodiscard]] inline std::vector<CpuId> available_cpus()
{
    std::vector<CpuId> result;
#if defined(__linux__)
    const long configured = ::sysconf(_SC_NPROCESSORS_CONF);
    if (configured <= 0)
        return result;

    std::size_t count = static_cast<std::size_t>(configured);
    for (unsigned attempt = 0; attempt < 8; ++attempt)
    {
        if (count > static_cast<std::size_t>(std::numeric_limits<int>::max()))
            return result;
        const int cpu_count = static_cast<int>(count);
        const std::size_t bytes = CPU_ALLOC_SIZE(cpu_count);
        cpu_set_t *set = CPU_ALLOC(cpu_count);
        if (set == nullptr)
            return result;

        CPU_ZERO_S(bytes, set);
        const int rc = ::sched_getaffinity(0, bytes, set);
        if (rc == 0)
        {
            for (int cpu = 0; cpu < cpu_count; ++cpu)
                if (CPU_ISSET_S(cpu, bytes, set))
                    result.push_back(static_cast<CpuId>(cpu));
            CPU_FREE(set);
            return result;
        }
        const int error = errno;
        CPU_FREE(set);
        if (error != EINVAL || count > static_cast<std::size_t>(std::numeric_limits<int>::max()) / 2)
            return result;
        count *= 2;
    }
#elif defined(_WIN32)
    DWORD_PTR process_mask = 0;
    DWORD_PTR system_mask = 0;
    if (::GetProcessAffinityMask(::GetCurrentProcess(), &process_mask, &system_mask))
    {
        constexpr unsigned width = sizeof(DWORD_PTR) * 8U;
        for (unsigned cpu = 0; cpu < width; ++cpu)
            if ((process_mask & (static_cast<DWORD_PTR>(1) << cpu)) != 0)
                result.push_back(static_cast<CpuId>(cpu));
    }
#else
    const unsigned count = std::thread::hardware_concurrency();
    result.reserve(count);
    for (unsigned cpu = 0; cpu < count; ++cpu)
        result.push_back(static_cast<CpuId>(cpu));
#endif
    return result;
}

[[nodiscard]] inline AffinityResult pin_current_thread(CpuId cpu) noexcept
{
#if defined(__linux__)
    if (cpu > static_cast<CpuId>(std::numeric_limits<int>::max()))
        return {AffinityStatus::invalid_cpu, EINVAL};
    const long configured = ::sysconf(_SC_NPROCESSORS_CONF);
    if (configured <= 0)
        return {AffinityStatus::system_error, errno};

    const std::size_t count = std::max(static_cast<std::size_t>(configured),
                                       static_cast<std::size_t>(cpu) + 1U);
    if (count > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return {AffinityStatus::invalid_cpu, EINVAL};
    const int cpu_count = static_cast<int>(count);
    const std::size_t bytes = CPU_ALLOC_SIZE(cpu_count);
    cpu_set_t *set = CPU_ALLOC(cpu_count);
    if (set == nullptr)
        return {AffinityStatus::system_error, ENOMEM};

    CPU_ZERO_S(bytes, set);
    if (::sched_getaffinity(0, bytes, set) != 0)
    {
        const int error = errno;
        CPU_FREE(set);
        return {AffinityStatus::system_error, error};
    }
    if (!CPU_ISSET_S(static_cast<int>(cpu), bytes, set))
    {
        CPU_FREE(set);
        return {AffinityStatus::invalid_cpu, EINVAL};
    }

    CPU_ZERO_S(bytes, set);
    CPU_SET_S(static_cast<int>(cpu), bytes, set);
    const int rc = ::pthread_setaffinity_np(::pthread_self(), bytes, set);
    CPU_FREE(set);
    return rc == 0 ? AffinityResult{AffinityStatus::applied, 0}
                   : AffinityResult{AffinityStatus::system_error, rc};
#elif defined(_WIN32)
    constexpr unsigned width = sizeof(DWORD_PTR) * 8U;
    if (cpu >= width)
        return {AffinityStatus::invalid_cpu, ERROR_INVALID_PARAMETER};
    const DWORD_PTR mask = static_cast<DWORD_PTR>(1) << cpu;
    if (::SetThreadAffinityMask(::GetCurrentThread(), mask) == 0)
        return {AffinityStatus::system_error, static_cast<int>(::GetLastError())};
    return {AffinityStatus::applied, 0};
#else
    (void)cpu;
    return {AffinityStatus::unsupported, 0};
#endif
}
}
