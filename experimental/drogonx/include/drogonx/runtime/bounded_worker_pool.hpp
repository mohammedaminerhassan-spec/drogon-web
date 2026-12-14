#pragma once

#include <drogonx/runtime/bounded_mpmc_queue.hpp>

#include <atomic>
#include <cstddef>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace drogonx::runtime {

// Fixed-capacity task executor with multiple concurrent submitters.
// The queue and submission path do not allocate or lock. When the queue is full,
// submit() returns false so the caller can apply explicit backpressure.
// Stop only after all producer threads have stopped submitting.
template <std::size_t QueueCapacity = 1024>
class BoundedWorkerPool final {
    static_assert(QueueCapacity >= 2,
                  "worker pool queue capacity must be at least two");

public:
    using TaskFunction = void (*)(void *) noexcept;

    struct Task {
        TaskFunction function{nullptr};
        void *context{nullptr};
    };

    explicit BoundedWorkerPool(std::size_t worker_count) {
        if (worker_count == 0)
            throw std::invalid_argument("worker pool requires at least one worker");

        workers_.reserve(worker_count);
        try {
            for (std::size_t i = 0; i < worker_count; ++i)
                workers_.emplace_back([this] { worker_loop(); });
        } catch (...) {
            stopping_.store(true, std::memory_order_release);
            wake_sequence_.fetch_add(1, std::memory_order_release);
            wake_sequence_.notify_all();
            for (auto &worker : workers_)
                if (worker.joinable())
                    worker.join();
            throw;
        }
    }

    ~BoundedWorkerPool() { stop(); }

    BoundedWorkerPool(const BoundedWorkerPool &) = delete;
    BoundedWorkerPool &operator=(const BoundedWorkerPool &) = delete;
    BoundedWorkerPool(BoundedWorkerPool &&) = delete;
    BoundedWorkerPool &operator=(BoundedWorkerPool &&) = delete;

    // Any number of producer threads may call submit() concurrently.
    // False means stopped, invalid task, or queue full. No dynamic allocation.
    [[nodiscard]] bool submit(Task task) noexcept {
        if (task.function == nullptr ||
            stopping_.load(std::memory_order_acquire))
            return false;

        pending_.fetch_add(1, std::memory_order_acq_rel);
        if (!queue_.try_push(task)) {
            complete_one();
            return false;
        }

        wake_sequence_.fetch_add(1, std::memory_order_release);
        wake_sequence_.notify_one();
        return true;
    }

    // Wait until all accepted tasks have returned from their callbacks.
    void wait_idle() const noexcept {
        for (;;) {
            const std::size_t current = pending_.load(std::memory_order_acquire);
            if (current == 0)
                return;
            pending_.wait(current, std::memory_order_relaxed);
        }
    }

    // Call only after all submitters have stopped. Accepted tasks are drained.
    // A single owner thread must call stop(); concurrent stop/join is invalid.
    void stop() noexcept {
        if (stopped_)
            return;
        stopped_ = true;
        stopping_.store(true, std::memory_order_release);
        wake_sequence_.fetch_add(1, std::memory_order_release);
        wake_sequence_.notify_all();
        for (auto &worker : workers_)
            if (worker.joinable())
                worker.join();
    }

    [[nodiscard]] std::size_t pending() const noexcept {
        return pending_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::size_t worker_count() const noexcept {
        return workers_.size();
    }

    [[nodiscard]] static constexpr std::size_t queue_capacity() noexcept {
        return QueueCapacity;
    }

private:
    void complete_one() noexcept {
        const std::size_t previous =
            pending_.fetch_sub(1, std::memory_order_release);
        if (previous == 1)
            pending_.notify_all();
    }

    void worker_loop() noexcept {
        for (;;) {
            Task task;
            if (queue_.try_pop(task)) {
                task.function(task.context);
                complete_one();
                continue;
            }

            if (stopping_.load(std::memory_order_acquire) &&
                pending_.load(std::memory_order_acquire) == 0)
                return;

            const std::size_t observed =
                wake_sequence_.load(std::memory_order_acquire);

            // Recheck after observing the wake sequence to avoid sleeping
            // after a producer publishes a task.
            if (queue_.try_pop(task)) {
                task.function(task.context);
                complete_one();
                continue;
            }

            if (stopping_.load(std::memory_order_acquire) &&
                pending_.load(std::memory_order_acquire) == 0)
                return;

            wake_sequence_.wait(observed, std::memory_order_relaxed);
        }
    }

    BoundedMpmcQueue<Task, QueueCapacity> queue_;
    std::vector<std::thread> workers_;
    std::atomic<bool> stopping_{false};
    std::atomic<std::size_t> wake_sequence_{0};
    std::atomic<std::size_t> pending_{0};
    bool stopped_{false};
};

} // namespace drogonx::runtime
