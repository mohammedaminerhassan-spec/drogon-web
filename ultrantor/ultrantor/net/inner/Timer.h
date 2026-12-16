#pragma once

#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/callbacks.h>
#include <functional>
#include <atomic>
#include <cstdint>
#include <iostream>
#include <limits>
#include <chrono>

namespace ultrantor
{
using TimerId = uint64_t;
using TimePoint = std::chrono::steady_clock::time_point;
using TimeInterval = std::chrono::microseconds;
class Timer : public NonCopyable
{
  public:
    Timer();
    Timer(const TimerCallback &cb,
          const TimePoint &when,
          const TimeInterval &interval);
    Timer(TimerCallback &&cb,
          const TimePoint &when,
          const TimeInterval &interval);
    Timer(Timer &&) = default;
    Timer &operator=(Timer &&) = default;
    ~Timer()
    {
    }
    void run() const;
    void restart(const TimePoint &now);
    // Reinitialize an expired timer object for reuse as a
    // TimerQueue slab slot. A fresh id is issued; the previous id
    // must already have been erased from TimerQueue's id set.
    void resetForReuse(const TimerCallback &cb,
                       const TimePoint &when,
                       const TimeInterval &interval);
    void resetForReuse(TimerCallback &&cb,
                       const TimePoint &when,
                       const TimeInterval &interval);
    void clearCallback();
    bool operator<(const Timer &t) const;
    bool operator>(const Timer &t) const;
    const TimePoint &when() const
    {
        return when_;
    }
    bool isRepeat()
    {
        return repeat_;
    }
    TimerId id()
    {
        return id_;
    }
    // Index of this object inside TimerQueue's slab deque, or the
    // invalid sentinel when not slab-owned (e.g. a Timer being
    // transported from a producer thread before adoption).
    std::uint32_t slotIndex() const
    {
        return slotIndex_;
    }
    void setSlotIndex(std::uint32_t index)
    {
        slotIndex_ = index;
    }

  private:
    TimerCallback callback_;
    TimePoint when_;
    TimeInterval interval_;
    bool repeat_;
    TimerId id_;
    std::uint32_t slotIndex_{(std::numeric_limits<std::uint32_t>::max)()};
    static std::atomic<TimerId> timersCreated_;
};

}
