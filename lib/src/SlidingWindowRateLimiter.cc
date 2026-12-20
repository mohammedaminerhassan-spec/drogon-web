#include "SlidingWindowRateLimiter.h"
#include <assert.h>
#include <stdexcept>

using namespace drogon;

SlidingWindowRateLimiter::SlidingWindowRateLimiter(
    size_t capacity,
    std::chrono::duration<double> timeUnit)
    : capacity_(capacity),
      unitStartTime_(std::chrono::steady_clock::now()),
      lastTime_(unitStartTime_),
      timeUnit_(timeUnit)
{
    if (!(timeUnit_.count() > 0.0))
    {
        throw std::invalid_argument(
            "SlidingWindowRateLimiter: timeUnit must be positive");
    }
    timeUnitNs_ = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      timeUnit_)
                      .count();
    if (timeUnitNs_ < 1)
    {
        throw std::invalid_argument(
            "SlidingWindowRateLimiter: timeUnit must be at least one "
            "nanosecond");
    }
}
bool SlidingWindowRateLimiter::isAllowed()
{
    const auto now = std::chrono::steady_clock::now();
    // All window arithmetic is done in integer nanoseconds. The previous
    // double-based version could round the unit boundary such that the
    // within-window fraction left [0, 1), skewing the weighted count.
    auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         now - unitStartTime_)
                         .count();
    if (elapsedNs < 0)
        elapsedNs = 0;
    const int64_t wholeUnits = elapsedNs / timeUnitNs_;
    if (wholeUnits > 0)
    {
        // duration_cast to the clock's own duration type: on platforms
        // where steady_clock has a coarser tick (e.g. 100ns on Windows),
        // nanoseconds is not implicitly convertible to the clock duration.
        unitStartTime_ += std::chrono::duration_cast<
            std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(wholeUnits * timeUnitNs_));
        if (unitStartTime_ > lastTime_)
        {
            const auto gapNs = std::chrono::duration_cast<
                                   std::chrono::nanoseconds>(
                                   unitStartTime_ - lastTime_)
                                   .count();
            if (gapNs >= timeUnitNs_)
            {
                previousRequests_ = 0;
            }
            else
            {
                previousRequests_ = currentRequests_;
            }
        }
        currentRequests_ = 0;
    }
    const auto withinNs = std::chrono::duration_cast<
                              std::chrono::nanoseconds>(
                              now - unitStartTime_)
                              .count();
    // wholeUnits above guarantees 0 <= withinNs < timeUnitNs_.
    const double coef = static_cast<double>(withinNs) /
                        static_cast<double>(timeUnitNs_);
    const double count = static_cast<double>(previousRequests_) *
                             (1.0 - coef) +
                         static_cast<double>(currentRequests_);
    if (count < static_cast<double>(capacity_))
    {
        ++currentRequests_;
        lastTime_ = now;
        return true;
    }
    return false;
}
