#pragma once

#include <ultrantor/utils/Logger.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{

class BoundedExecutor
{
  public:
    BoundedExecutor(size_t workerCount, size_t maxQueued)
        : maxQueued_(maxQueued == 0 ? 1 : maxQueued),
          workerCountFixed_(workerCount == 0 ? 1 : workerCount)
    {
        workers_.reserve(workerCountFixed_);
        for (size_t i = 0; i < workerCountFixed_; ++i)
        {
            workers_.emplace_back([this]() { workerLoop(); });
        }
    }

    ~BoundedExecutor()
    {
        shutdown();
    }

    BoundedExecutor(const BoundedExecutor &) = delete;
    BoundedExecutor &operator=(const BoundedExecutor &) = delete;

    static constexpr size_t kDefaultMaxQueuedBytes = 256 * 1024 * 1024;

    bool trySubmit(std::function<void()> task)
    {
        return trySubmit(std::move(task), 0);
    }

    bool trySubmit(std::function<void()> task, size_t payloadBytes)
    {
        const size_t byteLimit = maxQueuedBytes_.load();
        if (byteLimit > 0 && payloadBytes > byteLimit)
        {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_ || queue_.size() >= maxQueued_)
            {
                return false;
            }
            if (byteLimit > 0)
            {
                const size_t queued = queuedBytes_.load();
                if (queued > byteLimit || payloadBytes > byteLimit - queued)
                {
                    return false;
                }
            }
            auto wrapped = [this, payloadBytes, task = std::move(task)]()
                mutable {
                struct ByteGuard
                {
                    BoundedExecutor *executor;
                    size_t bytes;
                    ~ByteGuard()
                    {
                        if (bytes > 0)
                        {
                            executor->queuedBytes_.fetch_sub(bytes);
                        }
                    }
                };
                ByteGuard guard{this, payloadBytes};
                task();
            };
            queue_.push(std::move(wrapped));
            queuedBytes_.fetch_add(payloadBytes);
        }
        queueCv_.notify_one();
        return true;
    }

    void setMaxQueuedBytes(size_t bytes)
    {
        maxQueuedBytes_.store(bytes);
    }

    size_t maxQueuedBytes() const
    {
        return maxQueuedBytes_.load();
    }

    size_t queuedBytes() const
    {
        return queuedBytes_.load();
    }

    void shutdown()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_)
            {
                return;
            }
            stopped_ = true;
        }
        queueCv_.notify_all();
        for (auto &worker : workers_)
        {
            if (worker.joinable())
            {
                worker.join();
            }
        }
        workers_.clear();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_ = std::queue<std::function<void()>>{};
            queuedBytes_.store(0);
        }
    }

    bool stopped() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return stopped_;
    }

    size_t workerCount() const
    {
        // Returns the immutable worker count captured at construction rather
        // than workers_.size(): shutdown() clears workers_ without holding
        // mutex_, so reading the vector here would race with it.
        return workerCountFixed_;
    }

    size_t maxQueued() const
    {
        return maxQueued_;
    }

    size_t queuedCount() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }

  private:
    void workerLoop()
    {
        while (true)
        {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                queueCv_.wait(lock, [this]() {
                    return stopped_ || !queue_.empty();
                });
                if (queue_.empty())
                {
                    return;
                }
                if (stopped_)
                {
                    return;
                }
                task = std::move(queue_.front());
                queue_.pop();
            }
            try
            {
                task();
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "BoundedExecutor task threw: " << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "BoundedExecutor task threw unknown exception";
            }
        }
    }

    const size_t maxQueued_;
    // Immutable copy of the worker count, set at construction so workerCount()
    // can be served without touching workers_ (which shutdown() mutates under
    // no lock).
    const size_t workerCountFixed_;
    std::atomic<size_t> maxQueuedBytes_{kDefaultMaxQueuedBytes};
    std::atomic<size_t> queuedBytes_{0};
    mutable std::mutex mutex_;
    std::condition_variable queueCv_;
    std::queue<std::function<void()>> queue_;
    bool stopped_{false};
    std::vector<std::thread> workers_;
};

inline BoundedExecutor &sharedBoundedExecutor()
{
    static BoundedExecutor *executor = []() {
        size_t workers = std::thread::hardware_concurrency();
        if (workers == 0)
        {
            workers = 4;
        }
        if (workers < 2)
        {
            workers = 2;
        }
        const size_t doubled = workers * 2;
        const size_t clamped =
            doubled < 4 ? 4 : (doubled > 32 ? 32 : doubled);
        return new BoundedExecutor(clamped, 4096);
    }();
    return *executor;
}

}
}
