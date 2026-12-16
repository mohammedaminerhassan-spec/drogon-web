#pragma once
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/Date.h>
#include <ultrantor/utils/LockFreeQueue.h>
#include <ultrantor/exports.h>
#include <thread>
#include <memory>
#include <deque>
#include <vector>
#include <mutex>
#include <cstdint>
#include <utility>
#include <queue>
#include <functional>
#include <chrono>
#include <limits>
#include <atomic>

namespace ultrantor
{
class Poller;
class TimerQueue;
class Channel;
using ChannelList = std::vector<Channel *>;
using Func = std::function<void()>;
using TimerId = uint64_t;
enum
{
    InvalidTimerId = 0
};
class ULTRANTOR_EXPORT EventLoop : NonCopyable
{
  public:
    EventLoop();
    ~EventLoop();
    void loop();
    void quit();
    void assertInLoopThread()
    {
        if (!isInLoopThread())
        {
            abortNotInLoopThread();
        }
    };
#ifdef __linux__
    void resetTimerQueue();
#endif
    void resetAfterFork();
    bool isInLoopThread() const
    {
        return threadId_ == std::this_thread::get_id();
    };
    static EventLoop *getEventLoopOfCurrentThread();
    template <typename Functor>
    inline void runInLoop(Functor &&f)
    {
        if (isInLoopThread())
        {
            f();
        }
        else
        {
            queueInLoop(std::forward<Functor>(f));
        }
    }
    void queueInLoop(const Func &f);
    void queueInLoop(Func &&f);
    TimerId runAt(const Date &time, const Func &cb);
    TimerId runAt(const Date &time, Func &&cb);
    TimerId runAfter(double delay, const Func &cb);
    TimerId runAfter(double delay, Func &&cb);
    TimerId runAfter(const std::chrono::duration<double> &delay, const Func &cb)
    {
        return runAfter(delay.count(), cb);
    }
    TimerId runAfter(const std::chrono::duration<double> &delay, Func &&cb)
    {
        return runAfter(delay.count(), std::move(cb));
    }
    TimerId runEvery(double interval, const Func &cb);
    TimerId runEvery(double interval, Func &&cb);
    TimerId runEvery(const std::chrono::duration<double> &interval,
                     const Func &cb)
    {
        return runEvery(interval.count(), cb);
    }
    TimerId runEvery(const std::chrono::duration<double> &interval, Func &&cb)
    {
        return runEvery(interval.count(), std::move(cb));
    }
    void invalidateTimer(TimerId id);
    void moveToCurrentThread();
    void updateChannel(Channel *chl);
    void removeChannel(Channel *chl);
    Poller *poller() const
    {
        return poller_.get();
    }
    size_t index()
    {
        return index_;
    }
    void setIndex(size_t index)
    {
        index_ = index;
    }
    bool isRunning()
    {
        return looping_.load(std::memory_order_acquire) &&
               (!quit_.load(std::memory_order_acquire));
    }
    const Date &now()
    {
        assertInLoopThread();
        if (!iterationNowValid_)
        {
            iterationNow_ = Date::date();
            iterationNowValid_ = true;
        }
        return iterationNow_;
    }
    bool isCallingFunctions()
    {
        return callingFuncs_;
    }
    void runOnQuit(Func &&cb);
    void runOnQuit(const Func &cb);
    void queuePostIteration(Func &&cb);

  private:
    friend class TcpServer;
    friend class Channel;

    void removeChannel(Channel *channel, bool fdClosed);
    template <typename T>
    void releaseAfterEventHandling(std::unique_ptr<T> &owner)
    {
        if (eventHandling_)
            deferredReleases_.emplace_back(std::move(owner));
        else
            owner.reset();
    }

    void abortNotInLoopThread();
    void wakeup();
    void wakeupRead();
    std::atomic<bool> looping_;
    std::thread::id threadId_;
    std::atomic<bool> quit_;
    std::unique_ptr<Poller> poller_;

    ChannelList activeChannels_;
    Channel *currentActiveChannel_;

    bool eventHandling_;
    std::vector<std::shared_ptr<void>> deferredReleases_;
    // Bounded ring for cross-thread work; overflow spills to the
    // mutex-protected ticket-ordered deque below so queueInLoop
    // never drops a task and never blocks the loop thread. The
    // drain merges ring and spill by enqueue ticket, preserving
    // per-producer FIFO across the two tiers.
    BoundedMpmcQueue<Func> funcs_{1024};
    std::mutex overflowMutex_;
    std::deque<std::pair<std::uint64_t, Func>> overflowFuncs_;
    std::atomic<bool> overflowPending_{false};
    std::unique_ptr<TimerQueue> timerQueue_;
    MpscQueue<Func> funcsOnQuit_;
    std::vector<Func> postIterationFuncs_;
    bool callingFuncs_{false};
#ifndef _WIN32
    alignas(64) std::atomic<bool> wakeupPending_{false};
#endif
#ifdef __linux__
    int wakeupFd_;
    std::unique_ptr<Channel> wakeupChannelPtr_;
#elif defined _WIN32
#else
    int wakeupFd_[2];
    std::unique_ptr<Channel> wakeupChannelPtr_;
#endif

    void doRunInLoopFuncs();
    bool enqueueToRing(const Func &cb, std::uint64_t &ticket);
    bool enqueueToRing(Func &&cb, std::uint64_t &ticket);
    void spillFunc(std::uint64_t ticket, Func &&cb);
    bool peekOverflowTicket(std::uint64_t &ticket);
    bool dequeueOverflow(Func &output);
    uint64_t iteration_{0};
    Date iterationNow_;
    bool iterationNowValid_{false};
#ifdef _WIN32
    size_t index_{size_t(-1)};
#else
    size_t index_{std::numeric_limits<size_t>::max()};
#endif
    EventLoop **threadLocalLoopPtr_;
};

}
