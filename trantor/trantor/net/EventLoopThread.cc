#include <trantor/net/EventLoopThread.h>
#include <trantor/net/EventLoopThreadPool.h>
#include <trantor/utils/Logger.h>
#include <trantor/utils/ThreadAffinity.h>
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

using namespace trantor;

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
    // Called twice per loop thread: once before its EventLoop is
    // created and once right before EventLoop::loop() starts.
    // The second call makes configuration applied after the
    // thread was spawned (the usual pool order) still take
    // effect, and lets a disable between the two calls undo an
    // early pin.  pinnedCpu records the state of this thread.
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

void trantor::setEventLoopThreadAffinityConfig(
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

void EventLoopThread::loopFuncs()
{
#ifdef __linux__
    ::prctl(PR_SET_NAME, loopThreadName_.c_str());
#endif
    applyCpuAffinityIfEnabled();
    thread_local static std::shared_ptr<EventLoop> loop =
        std::make_shared<EventLoop>();
    loop->queueInLoop([this]() { promiseForLoop_.set_value(1); });
    promiseForLoopPointer_.set_value(loop);
    auto f = promiseForRun_.get_future();
    (void)f.get();
    // Re-check affinity now that the pool had its chance to
    // configure it in start(); see applyCpuAffinityIfEnabled().
    applyCpuAffinityIfEnabled();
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
