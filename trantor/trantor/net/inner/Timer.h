#pragma once

#include <trantor/utils/NonCopyable.h>
#include <trantor/net/callbacks.h>
#include <functional>
#include <atomic>
#include <iostream>
#include <chrono>

namespace trantor
{
using TimerId = uint64_t;
using TimePoint = std::chrono::steady_clock::time_point;
using TimeInterval = std::chrono::microseconds;
class Timer : public NonCopyable
{
  public:
    Timer(const TimerCallback &cb,
          const TimePoint &when,
          const TimeInterval &interval);
    Timer(TimerCallback &&cb,
          const TimePoint &when,
          const TimeInterval &interval);
    ~Timer()
    {
    }
    void run() const;
    void restart(const TimePoint &now);
    // Reinitialize an expired timer object for reuse by TimerQueue's
    // free list. A fresh id is issued; the previous id must already
    // have been erased from TimerQueue's id set by the caller.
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

  private:
    TimerCallback callback_;
    TimePoint when_;
    TimeInterval interval_;
    bool repeat_;
    TimerId id_;
    static std::atomic<TimerId> timersCreated_;
};

}
