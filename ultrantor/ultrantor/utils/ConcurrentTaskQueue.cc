#include <ultrantor/utils/ConcurrentTaskQueue.h>
#include <ultrantor/utils/Logger.h>
#include <assert.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
using namespace ultrantor;
ConcurrentTaskQueue::ConcurrentTaskQueue(size_t threadNum,
                                         const std::string &name)
    : queueCount_(threadNum == 0 ? 1 : threadNum),
      queueName_(name),
      stop_(false)
{
    for (size_t i = 0; i < queueCount_; ++i)
    {
        threads_.push_back(std::thread(std::bind(
            &ConcurrentTaskQueue::queueFunc, this, static_cast<int>(i))));
    }
}
void ConcurrentTaskQueue::runTaskInQueue(const std::function<void()> &task)
{
    LOG_TRACE << "copy task into queue";
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        taskQueue_.push(task);
    }
    // Notify on every push: notifying only on the empty->non-empty
    // transition lets one worker chew through an entire burst while the
    // remaining workers stay asleep (they are only woken by a transition
    // that never comes while the queue stays non-empty).
    taskCond_.notify_one();
}
void ConcurrentTaskQueue::runTaskInQueue(std::function<void()> &&task)
{
    LOG_TRACE << "move task into queue";
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        taskQueue_.push(std::move(task));
    }
    taskCond_.notify_one();
}
void ConcurrentTaskQueue::queueFunc(int queueNum)
{
    char tmpName[32];
    snprintf(tmpName, sizeof(tmpName), "%s%d", queueName_.c_str(), queueNum);
#ifdef __linux__
    ::prctl(PR_SET_NAME, tmpName);
#endif
    std::vector<std::function<void()>> batch;
    batch.reserve(32);
    while (!stop_)
    {
        {
            std::unique_lock<std::mutex> lock(taskMutex_);
            while (!stop_ && taskQueue_.size() == 0)
            {
                taskCond_.wait(lock);
            }
            while (!taskQueue_.empty() && batch.size() < 32)
            {
                batch.push_back(std::move(taskQueue_.front()));
                taskQueue_.pop();
            }
            if (taskQueue_.empty())
            {
                std::queue<std::function<void()>>().swap(taskQueue_);
            }
            if (batch.empty())
                continue;
        }
        LOG_TRACE << "got a new task batch!";
        for (auto &task : batch)
            task();
        batch.clear();
    }
}

size_t ConcurrentTaskQueue::getTaskCount()
{
    std::lock_guard<std::mutex> guard(taskMutex_);
    return taskQueue_.size();
}

void ConcurrentTaskQueue::stop()
{
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        if (stop_.exchange(true, std::memory_order_acq_rel))
            return;
    }
    taskCond_.notify_all();
    for (auto &t : threads_)
    {
        if (t.joinable())
            t.join();
    }
        {
            std::lock_guard<std::mutex> lock(syncMutex_);
            for (auto &state : outstandingSyncTasks_)
                failSyncTaskState_(state);
        }
}
ConcurrentTaskQueue::~ConcurrentTaskQueue()
{
    stop();
}
