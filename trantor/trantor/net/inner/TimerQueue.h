#pragma once

#include <trantor/utils/NonCopyable.h>
#include <trantor/net/callbacks.h>
#include "Timer.h"
#include <queue>
#include <memory>
#include <atomic>
#include <cstdint>
#include <vector>
namespace trantor
{
class EventLoop;
class Channel;
using TimerPtr = std::shared_ptr<Timer>;
struct TimerPtrComparer
{
    bool operator()(const TimerPtr &x, const TimerPtr &y) const
    {
        return *x > *y;
    }
};

class TimerQueue : NonCopyable
{
  public:
    explicit TimerQueue(EventLoop *loop);
    ~TimerQueue();
    TimerId addTimer(const TimerCallback &cb,
                     const TimePoint &when,
                     const TimeInterval &interval);
    TimerId addTimer(TimerCallback &&cb,
                     const TimePoint &when,
                     const TimeInterval &interval);
    void addTimerInLoop(const TimerPtr &timer);
    void invalidateTimer(TimerId id);
#ifdef __linux__
    void reset();
#else
    int64_t getTimeout() const;
    void processTimers();
#endif
  protected:
    EventLoop *loop_;
#ifdef __linux__
    int timerfd_;
    std::shared_ptr<Channel> timerfdChannelPtr_;
    void handleRead();
#endif
    std::priority_queue<TimerPtr, std::vector<TimerPtr>, TimerPtrComparer>
        timers_;

    bool callingExpiredTimers_;
    bool insert(const TimerPtr &timePtr);
    void reset(const std::vector<TimerPtr> &expired, const TimePoint &now);
    void getExpired(const TimePoint &now, std::vector<TimerPtr> &expired);

  private:
    bool timerIdContains(uint64_t id) const;
    void timerIdInsert(uint64_t id);
    void timerIdErase(uint64_t id);
    void timerIdGrow(size_t minCapacity);
    std::vector<uint64_t> timerIdSlots_;
    size_t timerIdUsed_{0};
    size_t timerIdTombstones_{0};
    std::vector<TimerPtr> expiredScratch_;
    // Free list of expired one-shot Timer husks (callback cleared,
    // id already erased from timerIdSlots_) reused by acquireTimer
    // on the loop thread, so steady-state in-loop timer creation
    // performs no heap allocation. Bounded by kMaxFreeTimers.
    enum
    {
        kMaxFreeTimers = 512
    };
    std::vector<TimerPtr> freeTimers_;
    TimerPtr acquireTimer(const TimerCallback &cb,
                          const TimePoint &when,
                          const TimeInterval &interval);
    TimerPtr acquireTimer(TimerCallback &&cb,
                          const TimePoint &when,
                          const TimeInterval &interval);
    void recycleTimer(const TimerPtr &timer);
};
}
