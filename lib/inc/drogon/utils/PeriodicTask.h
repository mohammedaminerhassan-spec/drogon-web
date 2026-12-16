#pragma once
#include <drogon/exports.h>
#include <drogon/utils/Deadline.h>
#include <ultrantor/net/EventLoop.h>
#include <coroutine>

#include <atomic>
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
        double jitterFraction{0.1};
        std::chrono::milliseconds backoffMaxMultiplier{8};
        std::optional<Deadline> deadline;
    };

    PeriodicTask(ultrantor::EventLoop *loop,
                 std::chrono::milliseconds interval,
                 std::function<void()> task);
    PeriodicTask(ultrantor::EventLoop *loop,
                 std::chrono::milliseconds interval,
                 std::function<void()> task,
                 Options options);

#if defined(__cpp_impl_coroutine)
    PeriodicTask(ultrantor::EventLoop *loop,
                 std::chrono::milliseconds interval,
                 std::function<Task<>()> task);
    PeriodicTask(ultrantor::EventLoop *loop,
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
        return impl_ != nullptr &&
               impl_->running.load(std::memory_order_acquire);
    }
    uint64_t fireCount() const
    {
        return impl_ != nullptr ? impl_->fires.load(std::memory_order_acquire)
                                : 0;
    }

  private:
    struct Impl : std::enable_shared_from_this<Impl>
    {
        ultrantor::EventLoop *loop{nullptr};
        std::chrono::milliseconds interval{0};
        Options options;
        std::function<void()> syncTask;
#if defined(__cpp_impl_coroutine)
        std::function<Task<>()> coroTask;
#endif
        std::atomic<bool> running{true};
        std::atomic<uint64_t> generation{0};
        std::atomic<uint64_t> fires{0};
        uint64_t backoffMultiplier{1};
        ultrantor::TimerId timer{ultrantor::InvalidTimerId};

        std::chrono::milliseconds nextDelay(bool success);
        void schedule(bool previousSuccess);
        void fire(uint64_t generation);
    };

    std::shared_ptr<Impl> impl_;

    void start();
};

}
}
