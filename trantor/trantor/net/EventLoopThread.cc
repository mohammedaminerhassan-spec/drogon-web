#include <trantor/net/EventLoopThread.h>
#include <trantor/net/EventLoopThreadPool.h>
#include <trantor/utils/Logger.h>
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
std::vector<int> onlineCpuIds()
{
    cpu_set_t set;
    CPU_ZERO(&set);
    if (::sched_getaffinity(0, sizeof(set), &set) == 0)
    {
        std::vector<int> cpus;
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
            if (CPU_ISSET(cpu, &set))
                cpus.push_back(cpu);
        if (!cpus.empty())
            return cpus;
    }
    const unsigned count = std::thread::hardware_concurrency();
    std::vector<int> cpus;
    for (unsigned cpu = 0; cpu < count; ++cpu)
        cpus.push_back(static_cast<int>(cpu));
    return cpus;
}

void applyCpuAffinityIfEnabled()
{
    if (!gAffinityEnabled.load(std::memory_order_relaxed))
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
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (::sched_setaffinity(0, sizeof(set), &set) != 0 &&
        !gAffinityErrorLogged.exchange(true, std::memory_order_relaxed))
    {
        LOG_ERROR << "sched_setaffinity(cpu=" << cpu
                  << ") failed: " << std::strerror(errno)
                  << " (continuing without affinity)";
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
