#pragma once
#include <drogon/exports.h>
#include <drogon/utils/monitoring/Metric.h>
#include <ultrantor/net/EventLoopThread.h>
#include <string_view>
#include <atomic>
#include <mutex>

namespace drogon
{
namespace monitoring
{
class DROGON_EXPORT Histogram : public Metric
{
  public:
    struct TimeBucket
    {
        std::vector<uint64_t> buckets;
        uint64_t count{0};
        double sum{0};
    };

    Histogram(const std::string &name,
              const std::vector<std::string> &labelNames,
              const std::vector<std::string> &labelValues,
              const std::vector<double> &bucketBoundaries,
              const std::chrono::duration<double> &maxAge,
              uint64_t timeBucketsCount,
              ultrantor::EventLoop *loop = nullptr) noexcept(false)
        : Metric(name, labelNames, labelValues),
          maxAge_(maxAge),
          timeBucketCount_(timeBucketsCount),
          bucketBoundaries_(bucketBoundaries)
    {
        if (loop == nullptr)
        {
            // Share one process-wide rotation loop instead of spawning a
            // dedicated EventLoopThread per Histogram: with a Collector,
            // metrics are created per label-value set, so the old behavior
            // made the thread count scale with label cardinality.
            loopPtr_ = sharedRotationLoop();
        }
        else
        {
            loopPtr_ = loop;
        }
        if (maxAge > std::chrono::seconds(0))
        {
            if (timeBucketsCount == 0)
            {
                throw std::runtime_error(
                    "timeBucketsCount must be greater than 0");
            }
        }
        timeBuckets_.emplace_back();
        timeBuckets_.back().buckets.resize(bucketBoundaries.size() + 1);
        for (size_t i = 1; i < bucketBoundaries.size(); i++)
        {
            if (bucketBoundaries[i] <= bucketBoundaries[i - 1])
            {
                throw std::runtime_error(
                    "The bucket boundaries must be sorted");
            }
        }
    }

    void observe(double value);
    std::vector<Sample> collect() const override;

    ~Histogram() override
    {
        if (timerId_ != ultrantor::InvalidTimerId)
        {
            loopPtr_->invalidateTimer(timerId_);
        }
    }

    static std::string_view type()
    {
        return "histogram";
    }

  private:
    // Process-wide rotation loop for Histograms constructed without an
    // explicit loop. Defined in Histogram.cc; process-lifetime (intentionally
    // not destroyed at static-destruction time, so ~Histogram invalidating a
    // timer on it after main() stays safe).
    static ultrantor::EventLoop *sharedRotationLoop();

    std::deque<TimeBucket> timeBuckets_;
    ultrantor::EventLoop *loopPtr_{nullptr};
    mutable std::mutex mutex_;
    std::chrono::duration<double> maxAge_;
    ultrantor::TimerId timerId_{ultrantor::InvalidTimerId};
    size_t timeBucketCount_{0};
    const std::vector<double> bucketBoundaries_;

    void rotateTimeBuckets()
    {
        std::lock_guard<std::mutex> guard(mutex_);
        TimeBucket bucket;
        bucket.buckets.resize(bucketBoundaries_.size() + 1);
        timeBuckets_.emplace_back(std::move(bucket));
        if (timeBuckets_.size() > timeBucketCount_)
        {
            timeBuckets_.erase(timeBuckets_.begin());
        }
    }
};
}
}
