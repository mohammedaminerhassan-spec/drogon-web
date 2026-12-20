#include <drogon/utils/PeriodicTask.h>

#include <ultrantor/utils/Logger.h>

#include <algorithm>
#include <random>
#include <thread>

namespace drogon
{
namespace utils
{

std::chrono::milliseconds PeriodicTask::Impl::nextDelay(bool success)
{
    if (success)
    {
        backoffMultiplier = 1;
    }
    else
    {
        const uint64_t cap =
            static_cast<uint64_t>((std::max<int64_t>(
                                       1, options.backoffMaxMultiplier.count())));
        backoffMultiplier = (std::min)(cap, backoffMultiplier * 2);
    }
    const auto base = interval * static_cast<int64_t>(backoffMultiplier);
    if (options.jitterFraction <= 0.0 || base.count() <= 0)
        return base;
    thread_local std::mt19937_64 rng(
        std::random_device{}() ^
        (std::hash<std::thread::id>{}(std::this_thread::get_id()) << 32));
    const auto jitterMax = static_cast<int64_t>(
        static_cast<double>(base.count()) * options.jitterFraction);
    if (jitterMax <= 0)
        return base;
    std::uniform_int_distribution<int64_t> dist(0, jitterMax);
    return base + std::chrono::milliseconds(dist(rng));
}

void PeriodicTask::Impl::schedule(bool previousSuccess)
{
    if (!running.load(std::memory_order_acquire) || loop == nullptr)
        return;
    if (options.deadline.has_value() && options.deadline->expired())
    {
        running.store(false, std::memory_order_release);
        return;
    }
    const uint64_t gen = generation.load(std::memory_order_acquire);
    const auto delay = nextDelay(previousSuccess);
    auto self = shared_from_this();
    timer = loop->runAfter(
        std::chrono::duration<double>(delay).count(),
        [self, gen]() {
            if (self->running.load(std::memory_order_acquire) &&
                self->generation.load(std::memory_order_acquire) == gen)
                self->fire(gen);
        });
}

void PeriodicTask::Impl::fire(uint64_t gen)
{
    fires.fetch_add(1, std::memory_order_relaxed);
    bool success = true;
#if defined(__cpp_impl_coroutine)
    if (coroTask)
    {
        auto self = shared_from_this();
        async_run([self, gen]() -> Task<> {
            bool ok = true;
            try
            {
                co_await self->coroTask();
            }
            catch (const std::exception &e)
            {
                ok = false;
                LOG_ERROR << "PeriodicTask: task threw: " << e.what();
            }
            catch (...)
            {
                ok = false;
                LOG_ERROR << "PeriodicTask: task threw unknown exception";
            }
            if (self->running.load(std::memory_order_acquire) &&
                self->generation.load(std::memory_order_acquire) == gen)
            {
                // schedule() mutates the non-atomic timer/backoff state,
                // which stop() also touches (via runInLoop). The coroutine
                // may resume on a thread other than the loop, so marshal the
                // reschedule onto the loop thread (same pattern as start())
                // to keep that state single-threaded. The generation is
                // re-checked inside the marshalled lambda so a stop() that
                // lands between resume and execution still wins.
                if (self->loop != nullptr &&
                    !self->loop->isInLoopThread())
                {
                    self->loop->runInLoop([self, ok, gen]() {
                        if (self->running.load(std::memory_order_acquire) &&
                            self->generation.load(
                                std::memory_order_acquire) == gen)
                        {
                            self->schedule(ok);
                        }
                    });
                }
                else
                {
                    self->schedule(ok);
                }
            }
            co_return;
        });
        return;
    }
#endif
    if (syncTask)
    {
        try
        {
            syncTask();
        }
        catch (const std::exception &e)
        {
            success = false;
            LOG_ERROR << "PeriodicTask: task threw: " << e.what();
        }
        catch (...)
        {
            success = false;
            LOG_ERROR << "PeriodicTask: task threw unknown exception";
        }
    }
    if (running.load(std::memory_order_acquire) &&
        generation.load(std::memory_order_acquire) == gen)
    {
        schedule(success);
    }
}

PeriodicTask::PeriodicTask(ultrantor::EventLoop *loop,
                           std::chrono::milliseconds interval,
                           std::function<void()> task)
    : PeriodicTask(loop, interval, std::move(task), Options{})
{
}

PeriodicTask::PeriodicTask(ultrantor::EventLoop *loop,
                           std::chrono::milliseconds interval,
                           std::function<void()> task,
                           Options options)
    : impl_(std::make_shared<Impl>())
{
    impl_->loop = loop;
    impl_->interval = interval;
    impl_->options = std::move(options);
    impl_->syncTask = std::move(task);
    start();
}

#if defined(__cpp_impl_coroutine)
PeriodicTask::PeriodicTask(ultrantor::EventLoop *loop,
                           std::chrono::milliseconds interval,
                           std::function<Task<>()> task)
    : PeriodicTask(loop, interval, std::move(task), Options{})
{
}

PeriodicTask::PeriodicTask(ultrantor::EventLoop *loop,
                           std::chrono::milliseconds interval,
                           std::function<Task<>()> task,
                           Options options)
    : impl_(std::make_shared<Impl>())
{
    impl_->loop = loop;
    impl_->interval = interval;
    impl_->options = std::move(options);
    impl_->coroTask = std::move(task);
    start();
}
#endif

void PeriodicTask::start()
{
    if (impl_ == nullptr)
        return;
    if (impl_->loop != nullptr && !impl_->loop->isInLoopThread())
    {
        auto self = impl_;
        impl_->loop->runInLoop([self]() { self->schedule(true); });
        return;
    }
    impl_->schedule(true);
}

void PeriodicTask::stop()
{
    if (!impl_)
        return;
    impl_->running.store(false, std::memory_order_release);
    impl_->generation.fetch_add(1, std::memory_order_acq_rel);
    if (impl_->loop != nullptr)
    {
        auto cancelTimer = [self = impl_]() {
            if (self->timer != ultrantor::InvalidTimerId)
            {
                self->loop->invalidateTimer(self->timer);
                self->timer = ultrantor::InvalidTimerId;
            }
        };
        if (impl_->loop->isInLoopThread())
            cancelTimer();
        else
            impl_->loop->runInLoop(std::move(cancelTimer));
    }
}

PeriodicTask::~PeriodicTask()
{
    stop();
}

}
}
