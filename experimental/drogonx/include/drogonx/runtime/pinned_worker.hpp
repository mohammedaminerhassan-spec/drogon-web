#pragma once

#include <drogonx/runtime/bounded_spsc_queue.hpp>
#include <drogonx/runtime/cpu_topology.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <thread>

namespace drogonx::runtime
{

// A single-producer/single-consumer worker with a bounded, allocation-free
// submission path. The producer must stop submitting before stop() is called.
// Task context lifetime remains the caller's responsibility until execution.
template <std::size_t QueueCapacity = 1024>
class PinnedWorker final
{
  public:
    using TaskFunction = void (*)(void *) noexcept;

    struct Task
    {
        TaskFunction function{nullptr};
        void *context{nullptr};
    };

    explicit PinnedWorker(CpuId cpu) : cpu_(cpu), thread_([this] { run(); })
    {
        started_.wait();
    }

    ~PinnedWorker()
    {
        stop();
    }

    PinnedWorker(const PinnedWorker &) = delete;
    PinnedWorker &operator=(const PinnedWorker &) = delete;
    PinnedWorker(PinnedWorker &&) = delete;
    PinnedWorker &operator=(PinnedWorker &&) = delete;

    // Exactly one producer may call submit(). A false return means full/stopped.
    [[nodiscard]] bool submit(Task task) noexcept
    {
        if (task.function == nullptr || stopping_.load(std::memory_order_acquire))
            return false;
        if (!queue_.try_push(task))
            return false;
        wake_sequence_.fetch_add(1, std::memory_order_release);
        wake_sequence_.notify_one();
        return true;
    }

    // Call only after the producer has stopped submitting. Queued tasks drain.
    void stop() noexcept
    {
        if (!thread_.joinable())
            return;
        stopping_.store(true, std::memory_order_release);
        wake_sequence_.fetch_add(1, std::memory_order_release);
        wake_sequence_.notify_one();
        thread_.join();
    }

    [[nodiscard]] AffinityResult affinity_result() const noexcept
    {
        return {static_cast<AffinityStatus>(affinity_status_.load(std::memory_order_acquire)),
                affinity_error_.load(std::memory_order_relaxed)};
    }

    [[nodiscard]] CpuId cpu() const noexcept { return cpu_; }

  private:
    void run() noexcept
    {
        const auto affinity = pin_current_thread(cpu_);
        affinity_error_.store(affinity.native_error, std::memory_order_relaxed);
        affinity_status_.store(static_cast<int>(affinity.status), std::memory_order_release);
        started_.count_down();

        for (;;)
        {
            Task task;
            if (queue_.try_pop(task))
            {
                task.function(task.context);
                continue;
            }

            if (stopping_.load(std::memory_order_acquire))
                break;

            const auto observed = wake_sequence_.load(std::memory_order_acquire);
            // Recheck after observing the sequence to avoid sleeping over a push.
            if (queue_.try_pop(task))
            {
                task.function(task.context);
                continue;
            }
            if (stopping_.load(std::memory_order_acquire))
                break;
            wake_sequence_.wait(observed, std::memory_order_relaxed);
        }

        // stop() is only legal after the sole producer has stopped. Drain any
        // work published before the stop request.
        Task task;
        while (queue_.try_pop(task))
            task.function(task.context);
    }

    CpuId cpu_;
    BoundedSpscQueue<Task, QueueCapacity> queue_;
    std::atomic<bool> stopping_{false};
    std::atomic<std::uint64_t> wake_sequence_{0};
    std::atomic<int> affinity_status_{static_cast<int>(AffinityStatus::unsupported)};
    std::atomic<int> affinity_error_{0};
    std::latch started_{1};
    std::thread thread_;
};

} // namespace drogonx::runtime
