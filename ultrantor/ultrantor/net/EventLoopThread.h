#pragma once

#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/exports.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <memory>
#include <condition_variable>
#include <future>

namespace ultrantor
{
class ULTRANTOR_EXPORT EventLoopThread : NonCopyable
{
  public:
    explicit EventLoopThread(const std::string &threadName = "EventLoopThread");
    ~EventLoopThread();
    void wait();
    EventLoop *getLoop() const
    {
        return loop_.lock().get();
    }
    void run();
    // Pin this thread to cpu when the loop starts (or clear a
    // previously assigned cpu with -1). Intended to be called by
    // EventLoopThreadPool before run(), so the assignment is
    // published to the loop thread through the run() barrier.
    // Changes after the loop has started do not re-pin the thread.
    void setAssignedCpu(int cpu);

  private:
    void applyAffinity();
    void applyAssignedAffinity();
    std::atomic<int> assignedCpu_{-1};
    std::weak_ptr<EventLoop> loop_;

    std::string loopThreadName_;
    void loopFuncs();
    std::promise<std::shared_ptr<EventLoop>> promiseForLoopPointer_;
    std::promise<int> promiseForRun_;
    std::promise<int> promiseForLoop_;
    std::once_flag once_;
    std::thread thread_;
};

}
