#pragma once

#include <ultrantor/net/EventLoopThread.h>
#include <ultrantor/exports.h>
#include <vector>
#include <memory>
#include <atomic>
#include <mutex>

namespace ultrantor
{
void setEventLoopThreadAffinityConfig(
    bool enabled,
    std::shared_ptr<const std::vector<int>> mask);

class ULTRANTOR_EXPORT EventLoopThreadPool : NonCopyable
{
  public:
    EventLoopThreadPool() = delete;
    EventLoopThreadPool(size_t threadNum,
                        const std::string &name = "EventLoopThreadPool");
    void start();
    void wait();
    size_t size()
    {
        return loopThreadVector_.size();
    }
    EventLoop *getNextLoop();
    EventLoop *getLoop(size_t id);
    std::vector<EventLoop *> getLoops() const;
    void setCpuAffinity(bool enable);
    void setCpuAffinityMask(std::vector<int> cpus);
    void setThreadPerCoreAffinity(bool enable)
    {
        setCpuAffinity(enable);
    }
    bool threadPerCoreAffinityEnabled() const
    {
        return cpuAffinityEnabled_.load(std::memory_order_relaxed);
    }

  private:
    std::vector<std::shared_ptr<EventLoopThread>> loopThreadVector_;
    // Raw loop pointers cached once at construction (each
    // EventLoopThread ctor synchronizes until its loop exists), so
    // getNextLoop()/getLoop() need no weak_ptr lock per call. The
    // pool owns the threads for its whole lifetime, which is the
    // same lifetime contract the returned raw pointers always had.
    std::vector<EventLoop *> loopsCache_;
    std::atomic<size_t> loopIndex_{0};
    std::atomic<bool> cpuAffinityEnabled_{false};
    std::atomic<bool> cpuAffinityConfigured_{false};
    std::mutex cpuAffinityMutex_;
    std::shared_ptr<const std::vector<int>> cpuAffinityMask_;
};
}
