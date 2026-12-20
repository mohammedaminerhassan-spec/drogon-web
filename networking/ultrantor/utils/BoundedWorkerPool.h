#pragma once

#include <ultrantor/utils/LockFreeQueue.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/ThreadAffinity.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace ultrantor
{

class BoundedWorkerPool : public NonCopyable
{
  public:
    struct Task
    {
        void (*fn)(void *) noexcept {nullptr};
        void *ctx{nullptr};
    };

    struct Stats
    {
        std::uint64_t submitted{0};
        std::uint64_t rejected{0};
        std::uint64_t completed{0};
        std::size_t pending{0};
        std::size_t capacity{0};
        std::size_t workers{0};
    };

    explicit BoundedWorkerPool(std::size_t workerCount,
                               std::size_t queueCapacity = 4096,
                               bool pinThreads = true)
        : queue_(queueCapacity < 2 ? 2 : queueCapacity),
          pinThreads_(pinThreads)
    {
        const std::size_t count = workerCount == 0 ? 1 : workerCount;
        workers_.reserve(count);
        const auto cpus = onlineCpuIds();
        for (std::size_t i = 0; i < count; ++i)
        {
            const int targetCpu =
                (pinThreads_ && !cpus.empty() && !affinityDisabledByEnvironment())
                    ? cpus[i % cpus.size()]
                    : -1;
            workers_.emplace_back([this, targetCpu]() {
                if (targetCpu >= 0)
                {
                    (void)pinCurrentThreadToCpu(targetCpu);
                }
                workerLoop();
            });
        }
    }

    ~BoundedWorkerPool()
    {
        stop();
    }

    bool trySubmit(void (*fn)(void *) noexcept, void *ctx) noexcept
    {
        if (fn == nullptr || stopping_.load(std::memory_order_acquire))
        {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        pending_.fetch_add(1, std::memory_order_acq_rel);
        if (!queue_.tryEnqueue(Task{fn, ctx}))
        {
            pending_.fetch_sub(1, std::memory_order_acq_rel);
            rejected_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        submitted_.fetch_add(1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        // A concurrent stop() may have set stopping_, joined the workers
        // and drained the queue between the check above and this enqueue,
        // which would strand the task forever (and wedge waitIdle()).
        // Re-check and drain inline in that case; tryDequeue/executeTask
        // are safe to run concurrently with stop()'s own drain loop.
        if (stopping_.load(std::memory_order_acquire))
        {
            Task task;
            while (queue_.tryDequeue(task))
            {
                executeTask(task);
            }
            return true;
        }
        if (waitingWorkers_.load(std::memory_order_relaxed) > 0)
        {
            std::lock_guard<std::mutex> lock(wakeMutex_);
            wakeCv_.notify_one();
        }
        return true;
    }

    template <typename Fn>
    bool trySubmit(Fn &&fn)
    {
        using FnType = std::decay_t<Fn>;
        if (stopping_.load(std::memory_order_acquire))
        {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        auto holder = std::make_unique<FnType>(std::forward<Fn>(fn));
        auto trampoline = [](void *raw) noexcept {
            std::unique_ptr<FnType> owned(static_cast<FnType *>(raw));
            try
            {
                (*owned)();
            }
            catch (...)
            {
            }
        };
        if (!trySubmit(trampoline, holder.get()))
        {
            return false;
        }
        (void)holder.release();
        return true;
    }

    void waitIdle()
    {
        std::unique_lock<std::mutex> lock(idleMutex_);
        idleCv_.wait(lock, [this]() {
            return pending_.load(std::memory_order_acquire) == 0;
        });
    }

    void stop()
    {
        bool expected = false;
        if (!stopping_.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel))
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(wakeMutex_);
            wakeCv_.notify_all();
        }
        for (auto &w : workers_)
        {
            if (w.joinable())
            {
                w.join();
            }
        }
        workers_.clear();
        Task remaining;
        while (queue_.tryDequeue(remaining))
        {
            executeTask(remaining);
        }
    }

    Stats stats() const noexcept
    {
        Stats s;
        s.submitted = submitted_.load(std::memory_order_relaxed);
        s.rejected = rejected_.load(std::memory_order_relaxed);
        s.completed = completed_.load(std::memory_order_relaxed);
        s.pending = pending_.load(std::memory_order_acquire);
        s.capacity = queue_.capacity();
        s.workers = workers_.size();
        return s;
    }

    std::size_t capacity() const noexcept
    {
        return queue_.capacity();
    }

    std::size_t workerCount() const noexcept
    {
        return workers_.size();
    }

    std::size_t pending() const noexcept
    {
        return pending_.load(std::memory_order_acquire);
    }

  private:
    void executeTask(const Task &task) noexcept
    {
        if (task.fn != nullptr)
        {
            task.fn(task.ctx);
        }
        completed_.fetch_add(1, std::memory_order_relaxed);
        if (pending_.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            std::lock_guard<std::mutex> lock(idleMutex_);
            idleCv_.notify_all();
        }
    }

    void workerLoop()
    {
        Task task;
        for (;;)
        {
            if (queue_.tryDequeue(task))
            {
                executeTask(task);
                continue;
            }
            if (stopping_.load(std::memory_order_acquire))
            {
                if (!queue_.tryDequeue(task))
                {
                    break;
                }
                executeTask(task);
                continue;
            }
            std::unique_lock<std::mutex> lock(wakeMutex_);
            waitingWorkers_.fetch_add(1, std::memory_order_seq_cst);
            wakeCv_.wait(lock, [this]() {
                return stopping_.load(std::memory_order_acquire) ||
                       queue_.sizeApprox() > 0;
            });
            waitingWorkers_.fetch_sub(1, std::memory_order_release);
        }
    }

    BoundedMpmcQueue<Task> queue_;
    bool pinThreads_{true};
    std::vector<std::thread> workers_;
    alignas(64) std::atomic<bool> stopping_{false};
    alignas(64) std::atomic<std::size_t> pending_{0};
    alignas(64) std::atomic<std::size_t> waitingWorkers_{0};
    std::atomic<std::uint64_t> submitted_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::atomic<std::uint64_t> completed_{0};
    std::mutex wakeMutex_;
    std::condition_variable wakeCv_;
    std::mutex idleMutex_;
    std::condition_variable idleCv_;
};

}
