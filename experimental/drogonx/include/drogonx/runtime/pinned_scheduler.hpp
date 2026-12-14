#pragma once

#include <drogonx/runtime/pinned_worker.hpp>

#include <cstddef>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

namespace drogonx::runtime
{

// A fixed-topology scheduler built from one SPSC worker per selected CPU.
// The public submit() path is intentionally single-producer: each worker queue
// remains SPSC, avoiding hidden locks and preserving bounded submission memory.
// Worker objects and their queues are allocated only during construction.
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

    // Exactly one producer may call submit(). False means every queue is full
    // or the scheduler has been stopped. No allocation occurs in this method.
    [[nodiscard]] bool submit(Task task) noexcept
    {
        if (stopped_ || workers_.empty())
            return false;

        const std::size_t count = workers_.size();
        const std::size_t first = next_worker_;
        for (std::size_t offset = 0; offset < count; ++offset)
        {
            const std::size_t index = (first + offset) % count;
            if (workers_[index]->submit(task))
            {
                next_worker_ = (index + 1) % count;
                return true;
            }
        }
        return false;
    }

    // Call only after the sole submitter has stopped. All accepted work drains.
    void stop() noexcept
    {
        if (stopped_)
            return;
        stopped_ = true;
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
    std::size_t next_worker_{0};
    bool stopped_{false};
};

} // namespace drogonx::runtime
