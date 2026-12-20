#pragma once
#include <drogon/utils/monitoring/Metric.h>
#include <atomic>
#include <string_view>
#include <mutex>

namespace drogon
{
namespace monitoring
{
class Counter : public Metric
{
  public:
    Counter(const std::string &name,
            const std::vector<std::string> &labelNames,
            const std::vector<std::string> &labelValues) noexcept(false)
        : Metric(name, labelNames, labelValues)
    {
    }

    std::vector<Sample> collect() const override
    {
        Sample s;
        s.name = name_;
        s.value = value_.load(std::memory_order_relaxed);
        return {s};
    }
    void increment()
    {
        value_.fetch_add(1.0, std::memory_order_relaxed);
    }
    void increment(double value)
    {
        value_.fetch_add(value, std::memory_order_relaxed);
    }

    void reset()
    {
        value_.store(0.0, std::memory_order_relaxed);
    }

    static std::string_view type()
    {
        return "counter";
    }

  private:
    // Lock-free monotonic accumulator: the previous per-operation
    // std::mutex serialized every increment on the hot path; a relaxed
    // atomic double is semantically equivalent for a counter. (Layout
    // change: the mutex member was removed - rebuild all TUs.)
    std::atomic<double> value_{0};
};
}
}
