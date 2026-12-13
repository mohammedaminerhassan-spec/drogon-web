#pragma once

#include <drogon/utils/CircuitBreaker.h>
#include <drogon/utils/Deadline.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>

#if defined(__cpp_impl_coroutine)
#include <drogon/utils/coroutine.h>
#include <exception>
#include <memory>
#include <optional>
#include <utility>
#endif

namespace drogon
{

// AdaptiveConcurrencyLimiter is a client-side adaptive concurrency limiter
// in the style of the TCP Vegas / gradient algorithms (the same family as
// Netflix concurrency-limits): an additive-increase, latency-gradient
// AIMD limiter over a floating point limit.
//
// Algorithm (per completed sample):
// - shortRttMs is an exponentially smoothed RTT with factor smoothing.
// - longRttMs is a long-window RTT estimate decayed by
//   1 - exp(-dt / longWindowSeconds) between samples.
// - gradient = longRttMs / shortRttMs, clamped to [0.5, 1.0]. Rising
//   latency (queueing) makes shortRttMs exceed longRttMs and shrinks the
//   limit; steady latency keeps the gradient at 1.0.
// - target = limit * gradient + queueSizeFactor * sqrt(limit), and the
//   limit moves toward the target by smoothing. The result is clamped to
//   [minLimit, maxLimit].
//
// tryAcquire() is lock-free (CAS loop over the atomic in-flight counter
// against the atomic limit). recordSample() takes a short internal mutex;
// no user code runs under it.
//
// This limiter is standalone client-side state. The server-side
// CongestionControl plugin implements the same gradient idea internally;
// the two are intentionally not shared, because wiring a second limiter
// object into the plugin would maintain parallel limit state.
class AdaptiveConcurrencyLimiter
{
  public:
    struct Config
    {
        double initialLimit{100.0};
        double minLimit{1.0};
        double maxLimit{10000.0};
        double smoothing{0.2};
        double longWindowSeconds{60.0};
        double queueSizeFactor{1.0};
    };

    // RAII admission permit. Destroying a held permit releases the slot
    // without recording a sample. Call complete(rttMs) to record the
    // sample latency and release, or release() to release without a
    // sample. A permit releases at most once. Movable, not copyable.
    class Permit
    {
        friend class AdaptiveConcurrencyLimiter;

      public:
        Permit() noexcept = default;
        explicit Permit(AdaptiveConcurrencyLimiter *limiter) noexcept
            : limiter_(limiter)
        {
        }
        Permit(Permit &&other) noexcept
            : limiter_(other.limiter_), held_(other.held_)
        {
            other.limiter_ = nullptr;
            other.held_ = false;
        }
        Permit &operator=(Permit &&other) noexcept
        {
            if (this == &other)
                return *this;
            release();
            limiter_ = other.limiter_;
            held_ = other.held_;
            other.limiter_ = nullptr;
            other.held_ = false;
            return *this;
        }
        Permit(const Permit &) = delete;
        Permit &operator=(const Permit &) = delete;
        ~Permit()
        {
            release();
        }

        bool valid() const noexcept
        {
            return held_;
        }
        explicit operator bool() const noexcept
        {
            return held_;
        }

        void release() noexcept
        {
            if (held_ && limiter_ != nullptr)
                limiter_->release();
            held_ = false;
            limiter_ = nullptr;
        }

        void complete(double rttMs) noexcept
        {
            if (held_ && limiter_ != nullptr)
                limiter_->onComplete(rttMs);
            held_ = false;
            limiter_ = nullptr;
        }

      private:
        AdaptiveConcurrencyLimiter *limiter_{nullptr};
        bool held_{false};
    };

    // Default construction goes through a delegating constructor:
    // a `= {}` default argument here would need Config's NSDMIs
    // before the enclosing class is complete (rejected by GCC).
    AdaptiveConcurrencyLimiter() : AdaptiveConcurrencyLimiter(Config{})
    {
    }

    explicit AdaptiveConcurrencyLimiter(Config config)
        : minLimit_(config.minLimit < 1.0 ? 1.0 : config.minLimit),
          maxLimit_(config.maxLimit < minLimit_
                        ? minLimit_
                        : config.maxLimit),
          smoothing_((config.smoothing > 0.0 && config.smoothing <= 1.0)
                         ? config.smoothing
                         : 0.2),
          longWindowSeconds_(config.longWindowSeconds > 0.0
                                 ? config.longWindowSeconds
                                 : 60.0),
          queueSizeFactor_(config.queueSizeFactor < 0.0
                               ? 1.0
                               : config.queueSizeFactor)
    {
        double initial = config.initialLimit;
        if (initial < minLimit_)
            initial = minLimit_;
        if (initial > maxLimit_)
            initial = maxLimit_;
        limitDouble_.store(initial);
    }

    AdaptiveConcurrencyLimiter(const AdaptiveConcurrencyLimiter &) = delete;
    AdaptiveConcurrencyLimiter &operator=(const AdaptiveConcurrencyLimiter &) =
        delete;

    // Attempts to take one admission slot. Returns false (without side
    // effects) when the in-flight count has reached admissionLimit().
    bool tryAcquire() noexcept
    {
        const auto limit = admissionLimit();
        auto current = inFlight_.load(std::memory_order_relaxed);
        while (true)
        {
            const auto occupied =
                current > 0 ? static_cast<std::size_t>(current) : 0;
            if (occupied >= limit)
                return false;
            if (inFlight_.compare_exchange_weak(
                    current,
                    current + 1,
                    std::memory_order_acq_rel,
                    std::memory_order_relaxed))
            {
                return true;
            }
        }
    }

    // Acquires a slot and wraps it in a Permit. Check permit.valid()
    // before use; an invalid permit holds no slot.
    Permit acquire() noexcept
    {
        Permit permit(this);
        permit.held_ = tryAcquire();
        if (!permit.held_)
            permit.limiter_ = nullptr;
        return permit;
    }

    // Releases one slot, clamped so the counter never goes negative.
    void release() noexcept
    {
        auto current = inFlight_.load(std::memory_order_relaxed);
        while (current > 0 &&
               !inFlight_.compare_exchange_weak(
                   current,
                   current - 1,
                   std::memory_order_acq_rel,
                   std::memory_order_relaxed))
        {
        }
    }

    // Records one latency sample (milliseconds) and adapts the limit.
    // Non-positive or non-finite samples are ignored.
    void recordSample(double rttMs) noexcept
    {
        if (!(rttMs > 0.0) || !std::isfinite(rttMs))
            return;
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(mutex_);
        if (!hasSample_)
        {
            shortRttMs_ = rttMs;
            longRttMs_ = rttMs;
            hasSample_ = true;
            lastSampleAt_ = now;
            return;
        }
        const double dtSeconds =
            std::chrono::duration<double>(now - lastSampleAt_).count();
        lastSampleAt_ = now;
        if (dtSeconds > 0.0 && longWindowSeconds_ > 0.0)
        {
            const double alpha =
                1.0 - std::exp(-dtSeconds / longWindowSeconds_);
            longRttMs_ += alpha * (rttMs - longRttMs_);
        }
        shortRttMs_ += smoothing_ * (rttMs - shortRttMs_);
        if (!(shortRttMs_ > 0.0) || !(longRttMs_ > 0.0))
            return;
        double gradient = longRttMs_ / shortRttMs_;
        if (gradient > 1.0)
            gradient = 1.0;
        if (gradient < 0.5)
            gradient = 0.5;
        double limit = limitDouble_.load(std::memory_order_relaxed);
        const double queue = queueSizeFactor_ * std::sqrt(limit);
        const double target = limit * gradient + queue;
        limit += smoothing_ * (target - limit);
        if (limit < minLimit_)
            limit = minLimit_;
        if (limit > maxLimit_)
            limit = maxLimit_;
        limitDouble_.store(limit, std::memory_order_relaxed);
    }

    // Records a sample and releases one slot.
    void onComplete(double rttMs) noexcept
    {
        recordSample(rttMs);
        release();
    }

    double limit() const noexcept
    {
        return limitDouble_.load(std::memory_order_relaxed);
    }

    std::size_t admissionLimit() const noexcept
    {
        const double limit = limitDouble_.load(std::memory_order_relaxed);
        const double floored = limit < 1.0 ? 1.0 : limit;
        const std::size_t whole =
            static_cast<std::size_t>(std::floor(floored));
        const std::size_t minimum =
            static_cast<std::size_t>(std::floor(minLimit_ < 1.0 ? 1.0 : minLimit_));
        return whole < minimum ? minimum : whole;
    }

    std::int64_t inflight() const noexcept
    {
        return inFlight_.load(std::memory_order_relaxed);
    }

    std::int64_t inFlight() const noexcept
    {
        return inflight();
    }

  private:
    double minLimit_;
    double maxLimit_;
    double smoothing_;
    double longWindowSeconds_;
    double queueSizeFactor_;

    std::atomic<double> limitDouble_{100.0};
    std::atomic<std::int64_t> inFlight_{0};

    std::mutex mutex_;
    double shortRttMs_{0.0};
    double longRttMs_{0.0};
    bool hasSample_{false};
    std::chrono::steady_clock::time_point lastSampleAt_{};
};

#if defined(__cpp_impl_coroutine)
namespace internal
{

// Awaiter behind drogon::hedged(). See the documentation on hedged() for
// the exact semantics. The factory must produce a fresh drogon::Task<T> on
// every call; it is invoked once for the primary attempt and at most once
// more for the hedge attempt.
template <typename T, typename Factory>
struct HedgedAwaiter : public CallbackAwaiter<std::optional<T>>
{
    struct State : public std::enable_shared_from_this<State>
    {
        State(std::decay_t<Factory> factoryValue,
              Deadline deadlineValue,
              std::chrono::milliseconds hedgeDelayValue,
              trantor::EventLoop *loopValue)
            : factory(std::move(factoryValue)),
              deadline(deadlineValue),
              hedgeDelay(hedgeDelayValue),
              loop(loopValue)
        {
        }

        std::decay_t<Factory> factory;
        Deadline deadline;
        std::chrono::milliseconds hedgeDelay{0};
        trantor::EventLoop *loop{nullptr};
        std::coroutine_handle<> parent{};
        std::mutex mutex;
        bool done{false};
        bool hedgeLaunched{false};
        std::size_t launched{0};
        std::size_t failed{0};
        std::optional<T> value;
        std::exception_ptr failure;

        static AsyncTask runAttempt(std::shared_ptr<State> state,
                                    Task<T> task)
        {
            try
            {
                auto result = co_await task;
                state->onValue(std::move(result));
            }
            catch (...)
            {
                state->onFailure(std::current_exception());
            }
            co_return;
        }

        void launchAttempt(bool hedge)
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (done)
                    return;
                if (hedge)
                {
                    if (hedgeLaunched)
                        return;
                    hedgeLaunched = true;
                }
                ++launched;
            }
            std::optional<Task<T>> task;
            try
            {
                task.emplace(factory());
            }
            catch (...)
            {
                onFailure(std::current_exception());
                return;
            }
            // AsyncTask starts eagerly (suspend_never initial suspend).
            runAttempt(this->shared_from_this(), std::move(*task));
        }

        void launchHedgeIfNeeded()
        {
            launchAttempt(true);
        }

        void onValue(T result)
        {
            std::coroutine_handle<> handle;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (done)
                    return;
                done = true;
                value = std::move(result);
                handle = parent;
            }
            resumeParent(handle);
        }

        void onFailure(std::exception_ptr error)
        {
            bool launchHedge = false;
            std::coroutine_handle<> handle;
            bool finish = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (done)
                    return;
                if (!failure)
                    failure = error;
                ++failed;
                if (!hedgeLaunched)
                {
                    launchHedge = true;
                }
                else if (failed >= launched)
                {
                    done = true;
                    finish = true;
                    handle = parent;
                }
            }
            if (launchHedge)
            {
                // The primary attempt failed before the hedge delay
                // elapsed: hedge immediately instead of waiting.
                launchAttempt(true);
                return;
            }
            if (finish)
                resumeParent(handle);
        }

        void expire()
        {
            std::coroutine_handle<> handle;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (done)
                    return;
                done = true;
                // Deadline expiry supersedes earlier attempt failures.
                failure = nullptr;
                value = std::nullopt;
                handle = parent;
            }
            resumeParent(handle);
        }

        void resumeParent(std::coroutine_handle<> handle)
        {
            if (!handle)
                return;
            if (loop != nullptr)
            {
                // queueInLoop (not runInLoop): the resume is deferred to
                // the loop even when completion happened synchronously
                // during await_suspend, so the parent coroutine is never
                // resumed from inside its own await_suspend.
                loop->queueInLoop([handle]() { handle.resume(); });
            }
            else
            {
                handle.resume();
            }
        }
    };

    HedgedAwaiter(Factory factory,
                  Deadline deadline,
                  std::chrono::milliseconds hedgeDelay,
                  trantor::EventLoop *loop)
        : state_(std::make_shared<State>(std::move(factory),
                                         deadline,
                                         hedgeDelay,
                                         loop))
    {
    }

    bool await_ready() noexcept
    {
        // An already-expired deadline resolves immediately to nullopt
        // without launching any attempt.
        return state_->deadline.expired();
    }

    bool await_suspend(std::coroutine_handle<> handle)
    {
        auto *loop = state_->loop != nullptr
                         ? state_->loop
                         : trantor::EventLoop::getEventLoopOfCurrentThread();
        state_->loop = loop;
        state_->parent = handle;
        if (loop == nullptr)
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->done = true;
            return false;
        }

        state_->launchAttempt(false);

        if (state_->hedgeDelay.count() <= 0)
        {
            state_->launchHedgeIfNeeded();
        }
        else
        {
            auto state = state_;
            loop->runAfter(
                std::chrono::duration<double>(state_->hedgeDelay).count(),
                [state]() { state->launchHedgeIfNeeded(); });
        }

        if (state_->deadline.hasDeadline())
        {
            auto state = state_;
            const double seconds =
                std::chrono::duration<double>(
                    state_->deadline.remaining())
                    .count();
            loop->runAfter(seconds, [state]() { state->expire(); });
        }
        return true;
    }

    std::optional<T> await_resume()
    {
        if (!state_)
            return std::nullopt;
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->failure)
            std::rethrow_exception(state_->failure);
        return std::move(state_->value);
    }

  private:
    std::shared_ptr<State> state_;
};

}  // namespace internal

// hedged() races a primary operation against a delayed duplicate (hedge)
// attempt and returns the first success.
//
// - factory is a callable invoked as factory() returning a fresh
//   drogon::Task<T> per call. It is called once for the primary attempt
//   and at most once more for the hedge attempt. The result type T must
//   be named explicitly because it cannot be deduced from such a factory:
//     auto result = co_await drogon::hedged<HttpResponsePtr>(
//         [&client, req]() -> drogon::Task<HttpResponsePtr> {
//             co_return co_await client->sendRequestCoro(req);
//         },
//         deadline, std::chrono::milliseconds{50}, loop);
// - The hedge attempt launches when hedgeDelay elapses without a success,
//   or immediately when the primary attempt fails first.
// - The first successful value wins and is returned inside the optional.
//   Values from losing attempts are discarded. Losing attempts are NOT
//   cancelled (drogon::Task has no cancellation): they run to completion
//   in the background and their outcomes are ignored, so the factory
//   operations must tolerate being abandoned and must not assume the
//   caller still waits for them. Use hedged() only for idempotent
//   operations.
// - If every launched attempt fails, the first captured exception is
//   rethrown at the co_await point.
// - If the Deadline expires before any attempt succeeds, the result is
//   std::nullopt and any stored failure is discarded. An already-expired
//   deadline launches no attempt at all. A deadline-less Deadline never
//   expires the race.
// - loop is used for the hedge and deadline timers and to resume the
//   awaiting coroutine (always via queueInLoop). Pass the event loop the
//   awaiting coroutine runs on; it must be running. When loop is nullptr
//   the current thread loop is resolved at suspension time, and when that
//   is also unavailable the result is std::nullopt without any attempt.
template <typename T, typename Factory>
inline internal::HedgedAwaiter<T, std::decay_t<Factory>> hedged(
    Factory &&factory,
    Deadline deadline,
    std::chrono::milliseconds hedgeDelay,
    trantor::EventLoop *loop = nullptr)
{
    return internal::HedgedAwaiter<T, std::decay_t<Factory>>(
        std::forward<Factory>(factory),
        deadline,
        hedgeDelay,
        loop);
}

#endif  // defined(__cpp_impl_coroutine)

}  // namespace drogon
