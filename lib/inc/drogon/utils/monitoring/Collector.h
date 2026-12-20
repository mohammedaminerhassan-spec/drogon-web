#pragma once
#include <ultrantor/utils/Date.h>
#include <drogon/utils/monitoring/Sample.h>
#include <drogon/utils/monitoring/Metric.h>
#include <drogon/utils/monitoring/Registry.h>
#include <string>
#include <string_view>
#include <vector>
#include <mutex>
#include <map>
#include <algorithm>
#include <memory>

namespace drogon
{
namespace monitoring
{
struct SamplesGroup
{
    std::shared_ptr<Metric> metric;
    std::vector<Sample> samples;
};

class CollectorBase : public std::enable_shared_from_this<CollectorBase>
{
  public:
    virtual ~CollectorBase() = default;
    virtual std::vector<SamplesGroup> collect() const = 0;
    virtual const std::string &name() const = 0;
    virtual const std::string &help() const = 0;
    virtual const std::string_view type() const = 0;
};
template <typename T>
class Collector : public CollectorBase
{
  public:
    Collector(const std::string &name,
              const std::string &help,
              const std::vector<std::string> &labelNames)
        : name_(name), help_(help), labelsNames_(labelNames)
    {
    }

    template <typename... Arguments>
    const std::shared_ptr<T> &metric(
        const std::vector<std::string> &labelValues,
        Arguments... args) noexcept(false)
    {
        if (labelValues.size() != labelsNames_.size())
        {
            throw std::runtime_error(
                "The number of label values is not equal to the number of "
                "label names!");
        }
        std::lock_guard<std::mutex> guard(mutex_);
        auto [iter, inserted] = metrics_.try_emplace(labelValues, nullptr);
        if (!inserted)
        {
            return iter->second;
        }
        try
        {
            iter->second =
                std::make_shared<T>(name_, labelsNames_, labelValues,
                                    args...);
        }
        catch (...)
        {
            metrics_.erase(iter);
            throw;
        }
        return iter->second;
    }

    std::vector<SamplesGroup> collect() const override
    {
        std::lock_guard<std::mutex> guard(mutex_);
        std::vector<SamplesGroup> samples;
        for (auto &pair : metrics_)
        {
            SamplesGroup samplesGroup;
            auto &metric = pair.second;
            samplesGroup.metric = metric;
            auto metricSamples = metric->collect();
            samplesGroup.samples = std::move(metricSamples);
            samples.emplace_back(std::move(samplesGroup));
        }
        return samples;
    }

    const std::string &name() const override
    {
        return name_;
    }

    const std::string &help() const override
    {
        return help_;
    }

    const std::string_view type() const override
    {
        return T::type();
    }

    void registerTo(Registry &registry)
    {
        registry.registerCollector(shared_from_this());
    }

    const std::vector<std::string> &labelsNames() const
    {
        return labelsNames_;
    }

  private:
    const std::string name_;
    const std::string help_;
    const std::vector<std::string> labelsNames_;
    // CARDINALITY: one metric is created per distinct label-value vector and
    // there is no eviction/unregister API, so metrics_ grows without bound
    // with label cardinality. Untrusted or high-cardinality label values
    // (user IDs, raw URLs, IPs) can therefore drive RSS growth. A hard cap
    // is deliberately NOT enforced here: rejecting new metrics (throw) or
    // dropping them would change behavior for existing apps, so the
    // cardinality policy (cap + throw, LRU eviction, or warn) is left to the
    // integrator. Bound label cardinality at the call site.
    std::map<std::vector<std::string>, std::shared_ptr<T>> metrics_;
    mutable std::mutex mutex_;
};
}
}
