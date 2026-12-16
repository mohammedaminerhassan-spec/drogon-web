#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <random>
#include <thread>

namespace drogon
{
namespace nosql
{
// Exponential reconnect backoff with jitter for the built-in Redis clients.
// The previous fixed 2.0s reconnect delay turned a down server plus many
// connections into a constant retry storm (every connection retrying in
// lockstep, forever). The schedule below doubles per consecutive failed
// attempt, caps at kReconnectMaxDelaySeconds, and applies +/-25% jitter so
// retries desynchronize.
//
// reconnectBackoffSeconds() is pure (deterministic for a given
// (attempt, jitter) pair) so it is unit-testable; nextReconnectBackoffSeconds()
// supplies the jitter from a thread-local RNG.
inline constexpr double kReconnectBaseDelaySeconds = 2.0;
inline constexpr double kReconnectMaxDelaySeconds = 60.0;
inline constexpr int kReconnectMaxBackoffExponent = 5;

inline double reconnectBackoffSeconds(int attempt, double jitter) noexcept
{
    if (attempt < 0)
    {
        attempt = 0;
    }
    if (attempt > kReconnectMaxBackoffExponent)
    {
        attempt = kReconnectMaxBackoffExponent;
    }
    double delay = kReconnectBaseDelaySeconds *
                   static_cast<double>(1u << attempt);
    if (delay > kReconnectMaxDelaySeconds)
    {
        delay = kReconnectMaxDelaySeconds;
    }
    if (jitter < 0.0)
    {
        jitter = 0.0;
    }
    else if (jitter > 1.0)
    {
        jitter = 1.0;
    }
    // Jitter window [0.75, 1.25] around the scheduled delay.
    return delay * (0.75 + 0.5 * jitter);
}

inline double nextReconnectBackoffSeconds(int attempt) noexcept
{
    thread_local std::mt19937_64 rng(
        std::random_device{}() ^
        static_cast<uint64_t>(std::chrono::steady_clock::now()
                                  .time_since_epoch()
                                  .count()) ^
        static_cast<uint64_t>(
            std::hash<std::thread::id>{}(std::this_thread::get_id())));
    const double jitter =
        static_cast<double>(rng()) /
        static_cast<double>((std::numeric_limits<uint64_t>::max)());
    return reconnectBackoffSeconds(attempt, jitter);
}
}
}