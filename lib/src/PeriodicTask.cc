#include <drogon/utils/PeriodicTask.h>

#include <trantor/utils/Logger.h>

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
    if (!running || loop == nullptr)
        return;
    if (options.deadline.has_value() && options.deadline->expired())
    {
        running = false;
        return;
    }
    const uint64_t gen = generation;
    const auto delay = nextDelay(previousSuccess);
    auto self = shared_from_this();
    timer = loop->runAfter(
        std::chrono::duration<double>(delay).count(),
        [self, gen]() {
            if (self->running && self->generation == gen)
                self->fire(gen);
        });
}

void PeriodicTask::Impl::fire(uint64_t gen)
{
    ++fires;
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
            if (self->running && self->generation == gen)
            {
                self->schedule(ok);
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
    if (running && generation == gen)
    {
        schedule(success);
    }
}

PeriodicTask::PeriodicTask(trantor::EventLoop *loop,
                           std::chrono::milliseconds interval,
                           std::function<void()> task)
    : PeriodicTask(loop, interval, std::move(task), Options{})
{
}

PeriodicTask::PeriodicTask(trantor::EventLoop *loop,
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
PeriodicTask::PeriodicTask(trantor::EventLoop *loop,
                           std::chrono::milliseconds interval,
                           std::function<Task<>()> task)
    : PeriodicTask(loop, interval, std::move(task), Options{})
{
}

PeriodicTask::PeriodicTask(trantor::EventLoop *loop,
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
    impl_->schedule(true);
}

void PeriodicTask::stop()
{
    if (!impl_)
        return;
    impl_->running = false;
    ++impl_->generation;
    if (impl_->timer != trantor::InvalidTimerId && impl_->loop != nullptr)
    {
        impl_->loop->invalidateTimer(impl_->timer);
        impl_->timer = trantor::InvalidTimerId;
    }
}

PeriodicTask::~PeriodicTask()
{
    stop();
}

}  // namespace utils
}  // namespace drogon
