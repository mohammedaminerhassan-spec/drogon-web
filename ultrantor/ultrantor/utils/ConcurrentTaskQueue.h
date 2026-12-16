#pragma once

#include <ultrantor/utils/TaskQueue.h>
#include <ultrantor/exports.h>
#include <atomic>
#include <condition_variable>
#include <list>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace ultrantor
{
class ULTRANTOR_EXPORT ConcurrentTaskQueue : public TaskQueue
{
  public:
    ConcurrentTaskQueue(size_t threadNum, const std::string &name);
    void runTaskInQueue(const std::function<void()> &task) override;
    void runTaskInQueue(std::function<void()> &&task) override;
    std::string getName() const override
    {
        return queueName_;
    };
    size_t getTaskCount();
    void stop();
    bool isStopped() const override
    {
        return stop_.load(std::memory_order_relaxed);
    }

    ~ConcurrentTaskQueue();

  private:
    size_t queueCount_;
    std::string queueName_;

    std::queue<std::function<void()>> taskQueue_;
    std::vector<std::thread> threads_;

    std::mutex taskMutex_;
    std::condition_variable taskCond_;
    std::atomic_bool stop_;
    void queueFunc(int queueNum);
};

}
