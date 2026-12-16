#pragma once

#include "TaskQueue.h"
#include <ultrantor/net/EventLoopThread.h>
#include <ultrantor/exports.h>
#include <string>
#include <queue>
#include <mutex>
#include <atomic>
namespace ultrantor
{
class ULTRANTOR_EXPORT SerialTaskQueue : public TaskQueue
{
  public:
    void runTaskInQueue(const std::function<void()> &task) override;
    void runTaskInQueue(std::function<void()> &&task) override;
    std::string getName() const override
    {
        return queueName_;
    };
    void waitAllTasksFinished();

    SerialTaskQueue() = delete;
    explicit SerialTaskQueue(const std::string &name);

    virtual ~SerialTaskQueue();
    [[deprecated("Use isRunningTask instead")]]
    bool isRuningTask()
    {
        return isRunningTask();
    }
    bool isRunningTask()
    {
        return loopThread_.getLoop()
                   ? loopThread_.getLoop()->isCallingFunctions()
                   : false;
    }
    void stop();
    bool isStopped() const override
    {
        return stop_.load(std::memory_order_relaxed);
    }

  protected:
    std::string queueName_;
    EventLoopThread loopThread_;
    // Touched cross-thread (stop() from any thread, read by the
    // destructor and by isStopped() on submitting threads), so it must
    // be atomic rather than a plain bool.
    std::atomic_bool stop_{false};
};
}
