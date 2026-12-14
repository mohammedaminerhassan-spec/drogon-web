#pragma once

#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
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

// Returns CPUs allowed to this process, not merely hardware_concurrency().
[[nodiscard]] inline std::vector<CpuId> available_cpus()
{
    std::vector<CpuId> result;
#if defined(__linux__)
    const long configured = ::sysconf(_SC_NPROCESSORS_CONF);
    if (configured <= 0)
        return result;
    const int count = static_cast<int>(configured);
    const std::size_t bytes = CPU_ALLOC_SIZE(count);
    cpu_set_t *set = CPU_ALLOC(count);
    if (set == nullptr)
        return result;
    CPU_ZERO_S(bytes, set);
    if (::sched_getaffinity(0, bytes, set) == 0)
    {
        for (int cpu = 0; cpu < count; ++cpu)
            if (CPU_ISSET_S(cpu, bytes, set))
                result.push_back(static_cast<CpuId>(cpu));
    }
    CPU_FREE(set);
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

// Pins only the calling thread. Assignment and reservation remain caller-owned.
[[nodiscard]] inline AffinityResult pin_current_thread(CpuId cpu) noexcept
{
#if defined(__linux__)
    const long configured = ::sysconf(_SC_NPROCESSORS_CONF);
    if (configured <= 0 || cpu >= static_cast<CpuId>(configured))
        return {AffinityStatus::invalid_cpu, EINVAL};
    const int count = static_cast<int>(configured);
    const std::size_t bytes = CPU_ALLOC_SIZE(count);
    cpu_set_t *set = CPU_ALLOC(count);
    if (set == nullptr)
        return {AffinityStatus::system_error, ENOMEM};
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
} // namespace drogonx::runtime
