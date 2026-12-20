#pragma once

#include <drogonx/runtime/pinned_worker.hpp>

#include <atomic>
#include <cstddef>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

namespace drogonx::runtime
{

template <std::size_t QueueCapacity = 1024>
class PinnedScheduler final
{
  public:
    using Task = typename PinnedWorker<QueueCapacity>::Task;

    explicit PinnedScheduler(std::span<const CpuId> cpus)
    {
        if (cpus.empty())
            throw std::invalid_argument("PinnedScheduler requires at least one CPU");

        workers_.reserve(cpus.size());
        for (const CpuId cpu : cpus)
            workers_.push_back(std::make_unique<PinnedWorker<QueueCapacity>>(cpu));
    }

    ~PinnedScheduler() { stop(); }

    PinnedScheduler(const PinnedScheduler &) = delete;
    PinnedScheduler &operator=(const PinnedScheduler &) = delete;
    PinnedScheduler(PinnedScheduler &&) = delete;
    PinnedScheduler &operator=(PinnedScheduler &&) = delete;

    // Scheduler state is atomic so concurrent submit() calls cannot race
    // on next_worker_/stopped_. NOTE: each underlying PinnedWorker queue
    // is single-producer/single-consumer; external code must still funnel
    // task submissions through one thread (documented contract).
    [[nodiscard]] bool submit(Task task) noexcept
    {
        if (stopped_.load(std::memory_order_acquire) || workers_.empty())
            return false;

        const std::size_t count = workers_.size();
        const std::size_t first =
            next_worker_.fetch_add(1, std::memory_order_relaxed) % count;
        for (std::size_t offset = 0; offset < count; ++offset)
        {
            const std::size_t index = (first + offset) % count;
            if (workers_[index]->submit(task))
                return true;
        }
        return false;
    }

    void stop() noexcept
    {
        bool expected = false;
        if (!stopped_.compare_exchange_strong(expected, true))
            return;
        for (auto &worker : workers_)
            worker->stop();
    }

    [[nodiscard]] std::size_t worker_count() const noexcept
    {
        return workers_.size();
    }

    [[nodiscard]] AffinityResult affinity_result(std::size_t index) const noexcept
    {
        if (index >= workers_.size())
            return {AffinityStatus::invalid_cpu, 0};
        return workers_[index]->affinity_result();
    }

  private:
    std::vector<std::unique_ptr<PinnedWorker<QueueCapacity>>> workers_;
    std::atomic<std::size_t> next_worker_{0};
    std::atomic<bool> stopped_{false};
};

}
