#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>

#include <trantor/utils/NonCopyable.h>

namespace drogon
{

enum class CircuitState
{
    Closed,
    Open,
    HalfOpen
};

struct CircuitBreakerConfig
{
    // Consecutive failures in Closed state that trip the breaker to Open.
    std::size_t failureThreshold{5};
    // How long the breaker stays Open before a probe is allowed.
    std::chrono::milliseconds resetTimeout{30000};
    // Consecutive probe successes in HalfOpen state that close the breaker.
    std::size_t successThreshold{1};
};

// Thread-safe circuit breaker with Closed, Open, and HalfOpen states.
//
// Usage contract:
// - Call allow() before every attempt. In Closed state it always returns
//   true. In Open state it returns false until resetTimeout has elapsed,
//   after which the breaker moves to HalfOpen. In HalfOpen state allow()
//   reserves one probe slot and returns true while fewer than
//   successThreshold probes are in flight; extra calls return false.
// - Pair every allowed attempt with exactly one recordSuccess() or
//   recordFailure() call. In HalfOpen state a reserved probe slot is held
//   until its outcome is recorded.
// - recordFailure() in Closed state increments the consecutive failure
//   counter; reaching failureThreshold opens the breaker. Any success in
//   Closed state resets that counter. A failure in HalfOpen reopens the
//   breaker immediately. Outcomes recorded while Open (late completions
//   of attempts started before the breaker opened) are ignored.
//
// Concurrency: state transitions and counters are guarded by a short
// internal mutex that is never held while user code runs. The rejected
// counter is a lock-free atomic.
class CircuitBreaker : public trantor::NonCopyable
{
  public:
    explicit CircuitBreaker(CircuitBreakerConfig config = {})
        : config_(normalize(config))
    {
    }

    bool allow() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        refreshLocked();
        switch (state_)
        {
            case CircuitState::Closed:
                return true;
            case CircuitState::HalfOpen:
                if (halfOpenInFlight_ < config_.successThreshold)
                {
                    ++halfOpenInFlight_;
                    return true;
                }
                rejectedCount_.fetch_add(1, std::memory_order_relaxed);
                return false;
            case CircuitState::Open:
                rejectedCount_.fetch_add(1, std::memory_order_relaxed);
                return false;
        }
        return false;
    }

    // Alias for allow(), without the probe reservation semantics change:
    // it behaves exactly like allow().
    bool canExecute() noexcept
    {
        return allow();
    }

    void recordSuccess() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        refreshLocked();
        switch (state_)
        {
            case CircuitState::Closed:
                consecutiveFailures_ = 0;
                return;
            case CircuitState::HalfOpen:
                if (halfOpenInFlight_ > 0)
                    --halfOpenInFlight_;
                consecutiveFailures_ = 0;
                ++halfOpenSuccesses_;
                if (halfOpenSuccesses_ >= config_.successThreshold)
                {
                    closeLocked();
                }
                return;
            case CircuitState::Open:
                return;
        }
    }

    void recordFailure() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        refreshLocked();
        switch (state_)
        {
            case CircuitState::Closed:
                ++consecutiveFailures_;
                if (consecutiveFailures_ >= config_.failureThreshold)
                {
                    openLocked();
                }
                return;
            case CircuitState::HalfOpen:
                openLocked();
                return;
            case CircuitState::Open:
                return;
        }
    }

    // Current state. Calling state() can perform the lazy Open-to-HalfOpen
    // transition once resetTimeout has elapsed.
    CircuitState state() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        refreshLocked();
        return state_;
    }

    CircuitState getState() const noexcept
    {
        return state();
    }

    std::size_t consecutiveFailures() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return consecutiveFailures_;
    }

    uint64_t rejectedCount() const noexcept
    {
        return rejectedCount_.load(std::memory_order_relaxed);
    }

    const CircuitBreakerConfig &config() const noexcept
    {
        return config_;
    }

    void reset() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closeLocked();
    }

    // Runs fn() only when allow() returns true. Records success when fn()
    // returns normally and failure when fn() throws (the exception is
    // rethrown). Returns false without calling fn() when the breaker
    // rejects the call.
    template <typename F>
    bool executeIfAllowed(F &&fn)
    {
        if (!allow())
            return false;
        try
        {
            fn();
        }
        catch (...)
        {
            recordFailure();
            throw;
        }
        recordSuccess();
        return true;
    }

    // Runs fn() when allowed and fallback() otherwise. Outcome recording
    // matches executeIfAllowed(). Returns true when fn() ran.
    template <typename F, typename Fallback>
    bool executeOrFallback(F &&fn, Fallback &&fallback)
    {
        if (!allow())
        {
            fallback();
            return false;
        }
        try
        {
            fn();
        }
        catch (...)
        {
            recordFailure();
            throw;
        }
        recordSuccess();
        return true;
    }

  private:
    static CircuitBreakerConfig normalize(CircuitBreakerConfig config)
    {
        if (config.failureThreshold == 0)
            config.failureThreshold = 1;
        if (config.successThreshold == 0)
            config.successThreshold = 1;
        if (config.resetTimeout < std::chrono::milliseconds{0})
            config.resetTimeout = std::chrono::milliseconds{0};
        return config;
    }

    void refreshLocked() const
    {
        if (state_ == CircuitState::Open &&
            std::chrono::steady_clock::now() - openedAt_ >=
                config_.resetTimeout)
        {
            state_ = CircuitState::HalfOpen;
            halfOpenInFlight_ = 0;
            halfOpenSuccesses_ = 0;
        }
    }

    void openLocked()
    {
        state_ = CircuitState::Open;
        openedAt_ = std::chrono::steady_clock::now();
        halfOpenInFlight_ = 0;
        halfOpenSuccesses_ = 0;
        consecutiveFailures_ = config_.failureThreshold;
    }

    void closeLocked()
    {
        state_ = CircuitState::Closed;
        consecutiveFailures_ = 0;
        halfOpenInFlight_ = 0;
        halfOpenSuccesses_ = 0;
    }

    CircuitBreakerConfig config_;
    mutable std::mutex mutex_;
    mutable CircuitState state_{CircuitState::Closed};
    mutable std::chrono::steady_clock::time_point openedAt_{};
    mutable std::size_t consecutiveFailures_{0};
    mutable std::size_t halfOpenInFlight_{0};
    mutable std::size_t halfOpenSuccesses_{0};
    std::atomic<uint64_t> rejectedCount_{0};
};

}  // namespace drogon
