#include <ultrantor/net/EventLoopThread.h>
#include <ultrantor/net/EventLoopThreadPool.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/ThreadAffinity.h>
#ifdef __linux__
#include <sys/prctl.h>
#include <sched.h>
#include <cerrno>
#include <cstring>
#endif
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

using namespace ultrantor;

namespace
{
std::atomic<bool> gAffinityEnabled{false};
std::mutex gAffinityMutex;
std::shared_ptr<const std::vector<int>> gAffinityMask;
std::atomic<size_t> gAffinityNextIndex{0};
std::atomic<bool> gAffinityErrorLogged{false};

#ifdef __linux__
void applyCpuAffinityIfEnabled()
{
    static thread_local int pinnedCpu = -1;
    if (!gAffinityEnabled.load(std::memory_order_relaxed))
    {
        if (pinnedCpu >= 0)
        {
            if (clearCurrentThreadAffinity())
                pinnedCpu = -1;
        }
        return;
    }
    if (pinnedCpu >= 0)
        return;
    std::shared_ptr<const std::vector<int>> mask;
    {
        std::lock_guard<std::mutex> lk(gAffinityMutex);
        mask = gAffinityMask;
    }
    std::vector<int> valid;
    const std::vector<int> source =
        (mask && !mask->empty()) ? *mask : onlineCpuIds();
    for (const int cpu : source)
        if (cpu >= 0 && cpu < CPU_SETSIZE)
            valid.push_back(cpu);
    if (valid.empty())
        return;
    const size_t index =
        gAffinityNextIndex.fetch_add(1, std::memory_order_relaxed);
    const int cpu = valid[index % valid.size()];
    if (pinCurrentThreadToCpu(cpu))
    {
        pinnedCpu = cpu;
    }
    else if (!gAffinityErrorLogged.exchange(true,
                                            std::memory_order_relaxed))
    {
        LOG_ERROR << "pinCurrentThreadToCpu(cpu=" << cpu
                  << ") failed (continuing without affinity)";
    }
}
#else
void applyCpuAffinityIfEnabled() {}
#endif
}

void ultrantor::setEventLoopThreadAffinityConfig(
    bool enabled,
    std::shared_ptr<const std::vector<int>> mask)
{
    {
        std::lock_guard<std::mutex> lk(gAffinityMutex);
        gAffinityMask = std::move(mask);
    }
    gAffinityEnabled.store(enabled, std::memory_order_relaxed);
}
EventLoopThread::EventLoopThread(const std::string &threadName)
    : loopThreadName_(threadName), thread_([this]() { loopFuncs(); })
{
    auto f = promiseForLoopPointer_.get_future();
    loop_ = f.get();
}

EventLoopThread::~EventLoopThread()
{
    run();
    auto loop = loop_.lock();
    if (loop)
    {
        loop->quit();
    }
    if (thread_.joinable())
    {
        if (std::this_thread::get_id() == thread_.get_id())
        {
            thread_.detach();
            return;
        }
        thread_.join();
    }
}

void EventLoopThread::wait()
{
    thread_.join();
}

void EventLoopThread::setAssignedCpu(int cpu)
{
    assignedCpu_.store(cpu, std::memory_order_relaxed);
}
#ifdef __linux__
void EventLoopThread::applyAssignedAffinity()
{
    const int cpu = assignedCpu_.load(std::memory_order_relaxed);
    if (cpu < 0)
        return;
    static thread_local bool assignedPinned = false;
    if (assignedPinned)
        return;
    if (pinCurrentThreadToCpu(cpu))
    {
        assignedPinned = true;
    }
    else if (!gAffinityErrorLogged.exchange(true, std::memory_order_relaxed))
    {
        LOG_ERROR << "pinCurrentThreadToCpu(cpu=" << cpu
                  << ") failed (continuing without affinity)";
    }
}
#else
void EventLoopThread::applyAssignedAffinity()
{
}
#endif
void EventLoopThread::applyAffinity()
{
    if (assignedCpu_.load(std::memory_order_relaxed) >= 0)
    {
        applyAssignedAffinity();
    }
    else
    {
        applyCpuAffinityIfEnabled();
    }
}

void EventLoopThread::loopFuncs()
{
#ifdef __linux__
    ::prctl(PR_SET_NAME, loopThreadName_.c_str());
#endif
    applyAffinity();
    thread_local static std::shared_ptr<EventLoop> loop =
        std::make_shared<EventLoop>();
    loop->queueInLoop([this]() { promiseForLoop_.set_value(1); });
    promiseForLoopPointer_.set_value(loop);
    auto f = promiseForRun_.get_future();
    (void)f.get();
    applyAffinity();
    loop->loop();
}

void EventLoopThread::run()
{
    std::call_once(once_, [this]() {
        auto f = promiseForLoop_.get_future();
        promiseForRun_.set_value(1);
        (void)f.get();
    });
}
