#pragma once

#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/callbacks.h>
#include "Timer.h"
#include <queue>
#include <deque>
#include <memory>
#include <atomic>
#include <cstdint>
#include <vector>
namespace ultrantor
{
class EventLoop;
class Channel;
using TimerPtr = std::shared_ptr<Timer>;
struct TimerHeapComparer
{
    bool operator()(Timer *x, Timer *y) const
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
    void resetAfterFork();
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
    // Heap holds raw pointers to slab-owned Timers. Slab element
    // addresses are stable (std::deque growth never moves existing
    // elements), and a slot is only recycled after its timer has
    // been popped from the heap, so raw pointers stay valid.
    std::priority_queue<Timer *, std::vector<Timer *>, TimerHeapComparer>
        timers_;

    bool callingExpiredTimers_;
    bool insert(Timer *timer);
    void reset(const std::vector<Timer *> &expired, const TimePoint &now);
    void getExpired(const TimePoint &now, std::vector<Timer *> &expired);

  private:
    bool timerIdContains(uint64_t id) const;
    void timerIdInsert(uint64_t id);
    void timerIdErase(uint64_t id);
    void timerIdGrow(size_t minCapacity);
    std::vector<uint64_t> timerIdSlots_;
    size_t timerIdUsed_{0};
    size_t timerIdTombstones_{0};
    std::vector<Timer *> expiredScratch_;
    // Slab of Timer objects owned by this queue (loop thread only).
    // Expired one-shot slots return to freeSlots_ (callback cleared,
    // id already erased from timerIdSlots_) and are reused by
    // acquireSlab, so steady-state in-loop timer creation performs
    // no heap allocation and no shared_ptr refcount traffic. The
    // slab retains at most the peak number of concurrent timers.
    std::deque<Timer> slab_;
    std::vector<std::uint32_t> freeSlots_;
    Timer *acquireSlab(const TimerCallback &cb,
                       const TimePoint &when,
                       const TimeInterval &interval);
    Timer *acquireSlab(TimerCallback &&cb,
                       const TimePoint &when,
                       const TimeInterval &interval);
    Timer *adoptTimer(Timer &&timer);
    void recycleSlot(Timer *timer);
    void insertTimerInLoop(Timer *timer);
};
}
