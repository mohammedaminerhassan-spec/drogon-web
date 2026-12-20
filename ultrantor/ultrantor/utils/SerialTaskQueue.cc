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
    bool expected = false;
    if (stop_.compare_exchange_strong(expected, true))
    {
        if (auto *loop = loopThread_.getLoop())
        {
            loop->quit();
            loopThread_.wait();
        }
        // Fail any syncTaskInQueue waiters whose tasks were dropped by the
        // stop above; otherwise their promises are never fulfilled and
        // fut.get() blocks forever. Mirrors ConcurrentTaskQueue::stop().
        {
            std::lock_guard<std::mutex> lock(syncMutex_);
            for (auto &state : outstandingSyncTasks_)
                failSyncTaskState_(state);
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
