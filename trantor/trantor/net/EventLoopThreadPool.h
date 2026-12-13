#pragma once

#include <trantor/net/EventLoopThread.h>
#include <trantor/exports.h>
#include <vector>
#include <memory>
#include <atomic>
#include <mutex>

namespace trantor
{
void setEventLoopThreadAffinityConfig(
    bool enabled,
    std::shared_ptr<const std::vector<int>> mask);

class TRANTOR_EXPORT EventLoopThreadPool : NonCopyable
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

  private:
    std::vector<std::shared_ptr<EventLoopThread>> loopThreadVector_;
    std::atomic<size_t> loopIndex_{0};
    std::atomic<bool> cpuAffinityEnabled_{false};
    // True once the caller explicitly invoked setCpuAffinity().
    // start() uses it to apply the default per-core pinning on
    // Linux only when the caller never expressed a preference,
    // so an explicit setCpuAffinity(false) is never overridden.
    std::atomic<bool> cpuAffinityConfigured_{false};
    std::mutex cpuAffinityMutex_;
    std::shared_ptr<const std::vector<int>> cpuAffinityMask_;
};
}
