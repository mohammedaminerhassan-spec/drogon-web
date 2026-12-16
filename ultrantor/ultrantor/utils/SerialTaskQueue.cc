#include <ultrantor/utils/SerialTaskQueue.h>
#include <ultrantor/utils/Logger.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
namespace ultrantor
{
SerialTaskQueue::SerialTaskQueue(const std::string &name)
    : queueName_(name.empty() ? "SerialTaskQueue" : name),
      loopThread_(queueName_)
{
    loopThread_.run();
}
void SerialTaskQueue::stop()
{
    // Idempotent: a second stop() must not quit/wait the loop again.
    // Setting stop_ first makes isStopped() true (and hence
    // syncTaskInQueue() submissions fail fast via the base-class stop
    // machinery) before the loop is torn down.
    bool expected = false;
    if (stop_.compare_exchange_strong(expected, true))
    {
        // getLoop() is a weak_ptr snapshot: it is null once the loop
        // thread has released the EventLoop, so guard before use.
        if (auto *loop = loopThread_.getLoop())
        {
            loop->quit();
            loopThread_.wait();
        }
    }
}
SerialTaskQueue::~SerialTaskQueue()
{
    stop();
    LOG_TRACE << "destruct SerialTaskQueue('" << queueName_ << "')";
}
void SerialTaskQueue::runTaskInQueue(const std::function<void()> &task)
{
    // After stop() the loop is quit or gone; posting there would
    // either crash on a null loop or silently park the task in a loop
    // that never runs again. Refuse instead; synchronous submitters
    // are failed by the base-class stop machinery instead of hanging.
    if (stop_.load(std::memory_order_relaxed))
        return;
    auto *loop = loopThread_.getLoop();
    if (loop == nullptr)
        return;
    loop->runInLoop(task);
}
void SerialTaskQueue::runTaskInQueue(std::function<void()> &&task)
{
    if (stop_.load(std::memory_order_relaxed))
        return;
    auto *loop = loopThread_.getLoop();
    if (loop == nullptr)
        return;
    loop->runInLoop(std::move(task));
}

void SerialTaskQueue::waitAllTasksFinished()
{
    syncTaskInQueue([]() {

    });
}

}
