#include <trantor/net/EventLoopThreadPool.h>
#include <trantor/utils/ThreadAffinity.h>
using namespace trantor;

namespace
{
// Deterministically assign thread i to cpus[i % cpus.size()], where
// cpus is the configured mask (or all online cpus when no mask was
// set). Called from setCpuAffinity/setCpuAffinityMask, which run
// before start() releases the loop threads through their run()
// barrier, so each assignment is visible to its loop thread.
void assignCpusByIndex(
    const std::vector<std::shared_ptr<EventLoopThread>> &threads,
    const std::shared_ptr<const std::vector<int>> &mask)
{
    std::vector<int> cpus;
    if (mask && !mask->empty())
        cpus = *mask;
    else
        cpus = onlineCpuIds();
    std::vector<int> valid;
    for (size_t i = 0; i < cpus.size(); ++i)
    {
        if (cpus[i] >= 0)
            valid.push_back(cpus[i]);
    }
    for (size_t i = 0; i < threads.size(); ++i)
    {
        if (valid.empty())
            threads[i]->setAssignedCpu(-1);
        else
            threads[i]->setAssignedCpu(valid[i % valid.size()]);
    }
}
void clearAssignedCpus(
    const std::vector<std::shared_ptr<EventLoopThread>> &threads)
{
    for (size_t i = 0; i < threads.size(); ++i)
    {
        threads[i]->setAssignedCpu(-1);
    }
}
} // namespace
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
    if (enable)
        assignCpusByIndex(loopThreadVector_, mask);
    else
        clearAssignedCpus(loopThreadVector_);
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
        cpuAffinityEnabled_.load(std::memory_order_relaxed), mask);
    if (cpuAffinityEnabled_.load(std::memory_order_relaxed))
        assignCpusByIndex(loopThreadVector_, mask);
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