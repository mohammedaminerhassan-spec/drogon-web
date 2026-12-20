#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>

#include <ultrantor/utils/NonCopyable.h>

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
    std::size_t failureThreshold{5};
    std::chrono::milliseconds resetTimeout{30000};
    std::size_t successThreshold{1};
};
class CircuitBreaker : public ultrantor::NonCopyable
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
        const auto now = std::chrono::steady_clock::now();
        if (state_ == CircuitState::Open &&
            now - openedAt_ >= config_.resetTimeout)
        {
            state_ = CircuitState::HalfOpen;
            halfOpenInFlight_ = 0;
            halfOpenSuccesses_ = 0;
            // openedAt_ doubles as the Half-Open episode start; it is unused
            // while Half-Open (openLocked() refreshes it when re-opening).
            openedAt_ = now;
        }
        else if (state_ == CircuitState::HalfOpen && halfOpenInFlight_ > 0)
        {
            // Reclaim Half-Open probes that allow() granted but that were
            // never reported back (e.g., async callers that drop their
            // completion). Without this, a single leaked probe can wedge the
            // breaker in permanent reject once halfOpenInFlight_ reaches
            // successThreshold. Legitimately slow probes may be
            // over-admitted after a reclaim; recordSuccess()/recordFailure()
            // are guarded against underflow, so late reports stay benign.
            auto probeWindow = config_.resetTimeout;
            if (probeWindow < std::chrono::milliseconds{100})
                probeWindow = std::chrono::milliseconds{100};
            if (now - openedAt_ >= probeWindow)
            {
                halfOpenInFlight_ = 0;
                openedAt_ = now;  // restart the reclaim window
            }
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

}
