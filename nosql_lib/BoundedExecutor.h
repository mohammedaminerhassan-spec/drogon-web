#pragma once

#include <trantor/utils/Logger.h>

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

// BoundedExecutor is a fixed-size worker pool with a bounded task queue.
//
// trySubmit() never blocks and never silently drops work: it returns false
// when the executor is stopped or when the queue is full, and the caller
// must surface that rejection (the NoSQL clients invoke their exception
// callback with an overload error in that case, exactly as they already did
// when a detached worker thread could not be spawned).
//
// Shutdown semantics: the destructor stops accepting new tasks, lets each
// worker finish the task it is currently running, and discards tasks that
// are still queued. Discarding happens only at shutdown, never on overload.
class BoundedExecutor
{
  public:
    BoundedExecutor(size_t workerCount, size_t maxQueued)
        : maxQueued_(maxQueued == 0 ? 1 : maxQueued)
    {
        const size_t workers = workerCount == 0 ? 1 : workerCount;
        workers_.reserve(workers);
        for (size_t i = 0; i < workers; ++i)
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

    bool trySubmit(std::function<void()> task)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_ || queue_.size() >= maxQueued_)
            {
                return false;
            }
            queue_.push(std::move(task));
        }
        queueCv_.notify_one();
        return true;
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
    }

    bool stopped() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return stopped_;
    }

    size_t workerCount() const
    {
        return workers_.size();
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
                    // Stopped and drained (or nothing left at shutdown).
                    return;
                }
                if (stopped_)
                {
                    // Shutdown discards still-queued work; a task in hand
                    // would still run, but queued tasks are dropped here.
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
    mutable std::mutex mutex_;
    std::condition_variable queueCv_;
    std::queue<std::function<void()>> queue_;
    bool stopped_{false};
    std::vector<std::thread> workers_;
};

// Shared process-wide executor used by the MongoDB and HTTP NoSQL clients
// (ClickHouse, Elasticsearch, Meilisearch, Milvus, Qdrant) in place of a
// detached thread per operation. Worker count scales with hardware
// concurrency (clamped to [4, 32]); the queue holds at most 4096 pending
// operations process-wide. Overload is reported to the submitting client
// through its exception callback, never by dropping work silently.
inline BoundedExecutor &sharedBoundedExecutor()
{
    // Intentionally leaked: worker threads are never joined during static
    // destruction, so client tasks queued at process exit cannot deadlock
    // against destruction-order hazards. The operating system reclaims the
    // threads and memory at exit.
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
