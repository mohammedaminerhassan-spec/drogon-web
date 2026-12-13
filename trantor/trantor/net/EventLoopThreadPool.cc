#include <trantor/net/EventLoopThreadPool.h>
#include <trantor/utils/ThreadAffinity.h>
using namespace trantor;
EventLoopThreadPool::EventLoopThreadPool(size_t threadNum,
                                         const std::string &name)
    : loopIndex_(0)
{
    for (size_t i = 0; i < threadNum; ++i)
    {
        loopThreadVector_.emplace_back(std::make_shared<EventLoopThread>(name));
    }
}
void EventLoopThreadPool::start()
{
#if defined(__linux__)
    // Default to pinning each loop thread to a distinct core on
    // Linux.  The threads were already spawned by the constructor
    // and re-check the affinity configuration right before
    // EventLoop::loop(), so enabling it here still takes effect.
    // TRANTOR_NO_AFFINITY opts out, and an explicit earlier call
    // to setCpuAffinity() (true or false) is always respected.
    if (!cpuAffinityConfigured_.load(std::memory_order_relaxed) &&
        !affinityDisabledByEnvironment())
    {
        setCpuAffinity(true);
    }
#endif
    for (unsigned int i = 0; i < loopThreadVector_.size(); ++i)
    {
        loopThreadVector_[i]->run();
    }
}
void EventLoopThreadPool::wait()
{
    for (unsigned int i = 0; i < loopThreadVector_.size(); ++i)
    {
        loopThreadVector_[i]->wait();
    }
}
EventLoop *EventLoopThreadPool::getNextLoop()
{
    if (loopThreadVector_.size() > 0)
    {
        size_t index = loopIndex_.fetch_add(1, std::memory_order_relaxed);
        EventLoop *loop =
            loopThreadVector_[index % loopThreadVector_.size()]->getLoop();
        return loop;
    }
    return nullptr;
}
EventLoop *EventLoopThreadPool::getLoop(size_t id)
{
    if (id < loopThreadVector_.size())
        return loopThreadVector_[id]->getLoop();
    return nullptr;
}
void EventLoopThreadPool::setCpuAffinity(bool enable)
{
    cpuAffinityConfigured_.store(true, std::memory_order_relaxed);
    cpuAffinityEnabled_.store(enable, std::memory_order_relaxed);
    std::shared_ptr<const std::vector<int>> mask;
    {
        std::lock_guard<std::mutex> lk(cpuAffinityMutex_);
        mask = cpuAffinityMask_;
    }
    setEventLoopThreadAffinityConfig(enable, mask);
}

void EventLoopThreadPool::setCpuAffinityMask(std::vector<int> cpus)
{
    auto mask =
        std::make_shared<const std::vector<int>>(std::move(cpus));
    {
        std::lock_guard<std::mutex> lk(cpuAffinityMutex_);
        cpuAffinityMask_ = mask;
    }
    setEventLoopThreadAffinityConfig(
        cpuAffinityEnabled_.load(std::memory_order_relaxed), std::move(mask));
}

std::vector<EventLoop *> EventLoopThreadPool::getLoops() const
{
    std::vector<EventLoop *> ret;
    for (auto &loopThread : loopThreadVector_)
    {
        ret.push_back(loopThread->getLoop());
    }
    return ret;
}