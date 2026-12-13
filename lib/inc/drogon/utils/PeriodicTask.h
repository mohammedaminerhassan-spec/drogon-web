#pragma once

// userver-style periodic background task runner on an EventLoop.
//
// Each firing is scheduled with runAfter(interval + jitter), where
// the jitter is uniform in [0, jitterFraction * interval] (drawn
// per firing from a thread-local generator) so fleets of instances
// do not synchronize their background work. A task that throws (or,
// for coroutine tasks, escapes with an exception) backs off
// exponentially: 2x, 4x, ... up to 8x the interval; success resets
// the multiplier. An optional Deadline stops the task permanently
// once expired. stop() (or destruction) cancels the pending timer
// and invalidates in-flight scheduling via a generation counter,
// which is also what guards coroutine completions that finish
// after stop().

#include <drogon/exports.h>
#include <drogon/utils/Deadline.h>
#include <trantor/net/EventLoop.h>
#include <coroutine>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <random>

#if defined(__cpp_impl_coroutine)
#include <drogon/utils/coroutine.h>
#endif

namespace drogon
{
namespace utils
{

class DROGON_EXPORT PeriodicTask
{
  public:
    struct Options
    {
        // Uniform jitter within [0, interval * jitterFraction].
        double jitterFraction{0.1};
        std::chrono::milliseconds backoffMaxMultiplier{8};
        std::optional<Deadline> deadline;
    };

    PeriodicTask(trantor::EventLoop *loop,
                 std::chrono::milliseconds interval,
                 std::function<void()> task);
    PeriodicTask(trantor::EventLoop *loop,
                 std::chrono::milliseconds interval,
                 std::function<void()> task,
                 Options options);

#if defined(__cpp_impl_coroutine)
    PeriodicTask(trantor::EventLoop *loop,
                 std::chrono::milliseconds interval,
                 std::function<Task<>()> task);
    PeriodicTask(trantor::EventLoop *loop,
                 std::chrono::milliseconds interval,
                 std::function<Task<>()> task,
                 Options options);
#endif

    ~PeriodicTask();

    PeriodicTask(const PeriodicTask &) = delete;
    PeriodicTask &operator=(const PeriodicTask &) = delete;

    void stop();
    bool running() const
    {
        return impl_ != nullptr && impl_->running;
    }
    uint64_t fireCount() const
    {
        return impl_ != nullptr ? impl_->fires : 0;
    }

  private:
    struct Impl : std::enable_shared_from_this<Impl>
    {
        trantor::EventLoop *loop{nullptr};
        std::chrono::milliseconds interval{0};
        Options options;
        std::function<void()> syncTask;
#if defined(__cpp_impl_coroutine)
        std::function<Task<>()> coroTask;
#endif
        bool running{true};
        uint64_t generation{0};
        uint64_t fires{0};
        uint64_t backoffMultiplier{1};
        trantor::TimerId timer{trantor::InvalidTimerId};

        std::chrono::milliseconds nextDelay(bool success);
        void schedule(bool previousSuccess);
        void fire(uint64_t generation);
    };

    std::shared_ptr<Impl> impl_;

    void start();
};

}  // namespace utils
}  // namespace drogon
