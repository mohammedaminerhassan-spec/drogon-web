#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/Logger.h>

#include "Poller.h"
#include "TimerQueue.h"
#include "Channel.h"

#include <thread>
#include <assert.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <synchapi.h>
#ifndef _SSIZE_T_DEFINED
using ssize_t = long long;
#endif
#else
#include <poll.h>
#endif
#include <iostream>
#ifdef __linux__
#include <sys/eventfd.h>
#endif
#include <functional>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <algorithm>
#include <new>
#include <signal.h>
#include <fcntl.h>
#include <exception>
#include <stdexcept>

namespace ultrantor
{
#ifdef __linux__
int createEventfd()
{
    int evtfd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (evtfd < 0)
    {
        LOG_FATAL << "Failed in eventfd";
        throw std::runtime_error("Failed to create eventfd");
    }

    return evtfd;
}
const int kPollTimeMs = 10000;
#endif
thread_local EventLoop *t_loopInThisThread = nullptr;
// Fairness budget for doRunInLoopFuncs: at most this many queued
// functors (and at most ~2 ms, checked every 256 functors) run per
// loop iteration. Leftover work is deferred to the next iteration,
// which is reached promptly because an exhausted budget re-wakes
// the loop (see doRunInLoopFuncs).
const std::size_t kMaxFuncsPerTurn = 1024;

EventLoop::EventLoop()
    : looping_(false),
      threadId_(std::this_thread::get_id()),
      quit_(false),
      poller_(Poller::newPoller(this)),
      currentActiveChannel_(nullptr),
      eventHandling_(false),
      timerQueue_(new TimerQueue(this)),
#ifdef __linux__
      wakeupFd_(createEventfd()),
      wakeupChannelPtr_(new Channel(this, wakeupFd_)),
#endif
      threadLocalLoopPtr_(&t_loopInThisThread)
{
    if (t_loopInThisThread)
    {
        LOG_FATAL << "There is already an EventLoop in this thread";
        throw std::logic_error("There is already an EventLoop in this thread");
    }
    t_loopInThisThread = this;
#ifdef __linux__
    wakeupChannelPtr_->setReadCallback([this]() { wakeupRead(); });
    wakeupChannelPtr_->enableReading();
#elif !defined _WIN32
    auto r = pipe(wakeupFd_);
    (void)r;
    assert(!r);
    fcntl(wakeupFd_[0], F_SETFL, O_NONBLOCK | O_CLOEXEC);
    fcntl(wakeupFd_[1], F_SETFL, O_NONBLOCK | O_CLOEXEC);
    wakeupChannelPtr_ =
        std::unique_ptr<Channel>(new Channel(this, wakeupFd_[0]));
    wakeupChannelPtr_->setReadCallback([this]() { wakeupRead(); });
    wakeupChannelPtr_->enableReading();
#else
    poller_->setEventCallback([](uint64_t event) { assert(event == 1); });
#endif
}
#ifdef __linux__
void EventLoop::resetTimerQueue()
{
    assertInLoopThread();
    assert(!looping_.load(std::memory_order_acquire));
    timerQueue_->reset();
}
#endif
void EventLoop::resetAfterFork()
{
    poller_->resetAfterFork();
#ifdef __linux__
    if (timerQueue_)
        timerQueue_->resetAfterFork();
#endif
    // The wakeup eventfd/pipe is inherited across fork and shared
    // with the parent: a wakeup written here would wake the
    // parent's loop (and vice versa). Recreate it and its channel.
    // The fork callers run this before loop() on the loop's own
    // thread, so recreation is normally synchronous; queue it
    // otherwise, mirroring TimerQueue::reset().
#if defined(__linux__)
    {
        auto recreateWakeup = [this]() {
            wakeupChannelPtr_->disableAll();
            wakeupChannelPtr_->remove();
            wakeupChannelPtr_.reset();
            close(wakeupFd_);
            wakeupPending_.store(false, std::memory_order_relaxed);
            wakeupFd_ = createEventfd();
            wakeupChannelPtr_ = std::make_unique<Channel>(this, wakeupFd_);
            wakeupChannelPtr_->setReadCallback([this]() { wakeupRead(); });
            wakeupChannelPtr_->enableReading();
        };
        if (isInLoopThread())
            recreateWakeup();
        else
            queueInLoop(recreateWakeup);
    }
#elif !defined(_WIN32)
    {
        auto recreateWakeup = [this]() {
            wakeupChannelPtr_->disableAll();
            wakeupChannelPtr_->remove();
            wakeupChannelPtr_.reset();
            close(wakeupFd_[0]);
            close(wakeupFd_[1]);
            wakeupPending_.store(false, std::memory_order_relaxed);
            auto r = pipe(wakeupFd_);
            (void)r;
            assert(!r);
            fcntl(wakeupFd_[0], F_SETFL, O_NONBLOCK | O_CLOEXEC);
            fcntl(wakeupFd_[1], F_SETFL, O_NONBLOCK | O_CLOEXEC);
            wakeupChannelPtr_ =
                std::make_unique<Channel>(this, wakeupFd_[0]);
            wakeupChannelPtr_->setReadCallback([this]() { wakeupRead(); });
            wakeupChannelPtr_->enableReading();
        };
        if (isInLoopThread())
            recreateWakeup();
        else
            queueInLoop(recreateWakeup);
    }
#endif
    // The overflow mutex may have been held by a producer thread
    // that does not exist in the child. try_lock never blocks: in
    // the normal unlocked case the deque is cleared under the lock
    // as usual. If it was locked by a vanished thread, the child is
    // single-threaded at this point, so clearing without the lock
    // and reconstructing the mutex is the standard fork reinit
    // idiom and cannot deadlock the child's first spill.
    if (overflowMutex_.try_lock())
    {
        overflowFuncs_.clear();
        overflowPending_.store(false, std::memory_order_relaxed);
        overflowMutex_.unlock();
    }
    else
    {
        overflowFuncs_.clear();
        overflowPending_.store(false, std::memory_order_relaxed);
        overflowMutex_.~mutex();
        new (&overflowMutex_) std::mutex();
    }
}
EventLoop::~EventLoop()
{
    if (t_loopInThisThread == this)
        t_loopInThisThread = nullptr;
#ifdef _WIN32
    DWORD delay = 1;
#else
    struct timespec delay = {0, 1000000};
#endif

    quit();
    while (looping_.load(std::memory_order_acquire))
    {
#ifdef _WIN32
        Sleep(delay);
#else
        nanosleep(&delay, nullptr);
#endif
    }

    // NOTE: no wakeup-channel removal here. ~Channel unlinks
    // itself from the poller's intrusive registry, and calling
    // remove() here would trip assertInLoopThread when the loop
    // is destroyed from a non-loop thread (the common test and
    // EventLoopThread teardown pattern).
#ifdef __linux__
    close(wakeupFd_);
#elif defined _WIN32
#else
    close(wakeupFd_[0]);
    close(wakeupFd_[1]);
#endif
}
EventLoop *EventLoop::getEventLoopOfCurrentThread()
{
    return t_loopInThisThread;
}
void EventLoop::updateChannel(Channel *channel)
{
    assert(channel->ownerLoop() == this);
    assertInLoopThread();
    poller_->updateChannel(channel);
}
void EventLoop::removeChannel(Channel *channel)
{
    removeChannel(channel, false);
}

void EventLoop::removeChannel(Channel *channel, bool fdClosed)
{
    assert(channel->ownerLoop() == this);
    assertInLoopThread();
    poller_->removeChannel(channel, fdClosed);
}
void EventLoop::quit()
{
    quit_.store(true, std::memory_order_release);

    if (!isInLoopThread())
    {
        wakeup();
    }
}
namespace
{
template <typename F>
struct ScopeExit
{
    ScopeExit(F &&f) : f_(std::forward<F>(f))
    {
    }
    ~ScopeExit()
    {
        f_();
    }
    F f_;
};

template <typename F>
ScopeExit<F> makeScopeExit(F &&f)
{
    return ScopeExit<F>(std::forward<F>(f));
};
}

void EventLoop::loop()
{
    assert(!looping_);
    assertInLoopThread();
    looping_.store(true, std::memory_order_release);
    quit_.store(false, std::memory_order_release);

    std::exception_ptr loopException;
    try
    {

        auto loopFlagCleaner = makeScopeExit(
            [this]() { looping_.store(false, std::memory_order_release); });
        while (!quit_.load(std::memory_order_acquire))
        {
            {
                ++iteration_;
                iterationNowValid_ = false;
                eventHandling_ = true;
                auto finishEventHandling = makeScopeExit([this]() {
                    currentActiveChannel_ = nullptr;
                    eventHandling_ = false;
                    activeChannels_.clear();
                    deferredReleases_.clear();
                });
#ifdef __linux__
                poller_->poll(kPollTimeMs, &activeChannels_);
#else
                poller_->poll(static_cast<int>(timerQueue_->getTimeout()),
                              &activeChannels_);
                try
                {
                    timerQueue_->processTimers();
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR << "Exception in timer callback: " << e.what();
                }
                catch (...)
                {
                    LOG_ERROR << "Unknown exception in timer callback";
                }
#endif
                for (auto *channel : activeChannels_)
                {
                    currentActiveChannel_ = channel;
                    try
                    {
                        currentActiveChannel_->handleEvent();
                    }
                    catch (const std::exception &e)
                    {
                        LOG_ERROR << "Exception in channel event handler: "
                                  << e.what();
                    }
                    catch (...)
                    {
                        LOG_ERROR << "Unknown exception in channel event "
                                     "handler";
                    }
                }
            }
            doRunInLoopFuncs();
            if (!postIterationFuncs_.empty())
            {
                std::vector<Func> localPost;
                localPost.swap(postIterationFuncs_);
                for (auto &fn : localPost)
                {
                    try
                    {
                        fn();
                    }
                    catch (const std::exception &e)
                    {
                        LOG_ERROR << "Exception in post-iteration callback: "
                                  << e.what();
                    }
                    catch (...)
                    {
                        LOG_ERROR
                            << "Unknown exception in post-iteration callback";
                    }
                }
            }
            poller_->flush();
        }
    }
    catch (std::exception &e)
    {
        LOG_WARN << "Exception thrown from event loop, rethrowing after "
                    "running functions on quit: "
                 << e.what();
        loopException = std::current_exception();
    }
    Func f;
    while (funcsOnQuit_.dequeue(f))
    {
        try
        {
            f();
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "Exception in on-quit callback: " << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "Unknown exception in on-quit callback";
        }
    }
    t_loopInThisThread = nullptr;
    if (loopException)
    {
        LOG_WARN << "Rethrowing exception from event loop";
        std::rethrow_exception(loopException);
    }
}
void EventLoop::abortNotInLoopThread()
{
    LOG_FATAL << "It is forbidden to run loop on threads other than event-loop "
                 "thread";
    throw std::logic_error(
        "EventLoop API called from a thread other than its loop thread");
}
bool EventLoop::enqueueToRing(const Func &cb, std::uint64_t &ticket)
{
    if (funcs_.tryEnqueue(cb, &ticket))
        return true;
    // Ring full: a concurrent consumer may free a cell at any moment.
    // A short bounded retry covers that transient; the loop thread
    // itself cannot free cells while it is producing, so it spills
    // immediately instead of spinning. Each retry consumes a fresh
    // ticket; the ticket handed to the spill path is the last one,
    // which keeps this producer's tickets strictly increasing.
    if (isInLoopThread())
        return false;
    for (int attempt = 0; attempt < 32; ++attempt)
    {
        if (funcs_.tryEnqueue(cb, &ticket))
            return true;
    }
    return false;
}
bool EventLoop::enqueueToRing(Func &&cb, std::uint64_t &ticket)
{
    if (funcs_.tryEnqueue(std::move(cb), &ticket))
        return true;
    if (isInLoopThread())
        return false;
    for (int attempt = 0; attempt < 32; ++attempt)
    {
        if (funcs_.tryEnqueue(std::move(cb), &ticket))
            return true;
    }
    return false;
}
void EventLoop::spillFunc(std::uint64_t ticket, Func &&cb)
{
    std::lock_guard<std::mutex> lock(overflowMutex_);
    overflowFuncs_.push_back(
        std::make_pair(ticket, std::move(cb)));
    overflowPending_.store(true, std::memory_order_relaxed);
}
bool EventLoop::peekOverflowTicket(std::uint64_t &ticket)
{
    std::lock_guard<std::mutex> lock(overflowMutex_);
    if (overflowFuncs_.empty())
    {
        overflowPending_.store(false, std::memory_order_relaxed);
        return false;
    }
    ticket = overflowFuncs_.front().first;
    return true;
}
bool EventLoop::dequeueOverflow(Func &output)
{
    std::lock_guard<std::mutex> lock(overflowMutex_);
    if (overflowFuncs_.empty())
    {
        overflowPending_.store(false, std::memory_order_relaxed);
        return false;
    }
    output = std::move(overflowFuncs_.front().second);
    overflowFuncs_.pop_front();
    if (overflowFuncs_.empty())
        overflowPending_.store(false, std::memory_order_relaxed);
    return true;
}
void EventLoop::queueInLoop(const Func &cb)
{
    std::uint64_t ticket = 0;
    if (!enqueueToRing(cb, ticket))
    {
        spillFunc(ticket, Func(cb));
    }
    if (!isInLoopThread() || !looping_.load(std::memory_order_acquire))
    {
        wakeup();
    }
}
void EventLoop::queueInLoop(Func &&cb)
{
    std::uint64_t ticket = 0;
    if (!enqueueToRing(std::move(cb), ticket))
    {
        spillFunc(ticket, std::move(cb));
    }
    if (!isInLoopThread() || !looping_.load(std::memory_order_acquire))
    {
        wakeup();
    }
}

TimerId EventLoop::runAt(const Date &time, const Func &cb)
{
    auto microSeconds =
        time.microSecondsSinceEpoch() - Date::now().microSecondsSinceEpoch();
    std::chrono::steady_clock::time_point tp =
        std::chrono::steady_clock::now() +
        std::chrono::microseconds(microSeconds);
    return timerQueue_->addTimer(cb, tp, std::chrono::microseconds(0));
}
TimerId EventLoop::runAt(const Date &time, Func &&cb)
{
    auto microSeconds =
        time.microSecondsSinceEpoch() - Date::now().microSecondsSinceEpoch();
    std::chrono::steady_clock::time_point tp =
        std::chrono::steady_clock::now() +
        std::chrono::microseconds(microSeconds);
    return timerQueue_->addTimer(std::move(cb),
                                 tp,
                                 std::chrono::microseconds(0));
}
TimerId EventLoop::runAfter(double delay, const Func &cb)
{
    const auto dur = std::chrono::microseconds(
        static_cast<std::chrono::microseconds::rep>(delay * 1000000.0));
    return timerQueue_->addTimer(cb,
                                 std::chrono::steady_clock::now() + dur,
                                 std::chrono::microseconds(0));
}
TimerId EventLoop::runAfter(double delay, Func &&cb)
{
    const auto dur = std::chrono::microseconds(
        static_cast<std::chrono::microseconds::rep>(delay * 1000000.0));
    return timerQueue_->addTimer(std::move(cb),
                                 std::chrono::steady_clock::now() + dur,
                                 std::chrono::microseconds(0));
}
TimerId EventLoop::runEvery(double interval, const Func &cb)
{
    std::chrono::microseconds dur(
        static_cast<std::chrono::microseconds::rep>(interval * 1000000));
    auto tp = std::chrono::steady_clock::now() + dur;
    return timerQueue_->addTimer(cb, tp, dur);
}
TimerId EventLoop::runEvery(double interval, Func &&cb)
{
    std::chrono::microseconds dur(
        static_cast<std::chrono::microseconds::rep>(interval * 1000000));
    auto tp = std::chrono::steady_clock::now() + dur;
    return timerQueue_->addTimer(std::move(cb), tp, dur);
}
void EventLoop::invalidateTimer(TimerId id)
{
    if (timerQueue_)
        timerQueue_->invalidateTimer(id);
}
void EventLoop::doRunInLoopFuncs()
{
    callingFuncs_ = true;
    {
        auto callingFlagCleaner =
            makeScopeExit([this]() { callingFuncs_ = false; });
        const auto turnDeadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(2);
        std::size_t done = 0;
        bool budgetExhausted = false;
        while (done < kMaxFuncsPerTurn)
        {
            Func func;
            bool gotFunc = false;
            // Merge ring and spill by enqueue ticket so a producer's
            // tasks keep FIFO order across the two tiers (including
            // tasks queued before loop() started, where the ring
            // holds the oldest tickets and the spill the rest).
            std::uint64_t ringTicket = 0;
            const bool ringReady = funcs_.peekHeadTicket(ringTicket);
            if (overflowPending_.load(std::memory_order_relaxed))
            {
                std::uint64_t spillTicket = 0;
                if (peekOverflowTicket(spillTicket) &&
                    (!ringReady || spillTicket < ringTicket))
                {
                    gotFunc = dequeueOverflow(func);
                }
            }
            if (!gotFunc && !funcs_.tryDequeue(func))
            {
                break;
            }
            try
            {
                func();
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "Exception in queued loop callback: "
                          << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "Unknown exception in queued loop callback";
            }
            ++done;
            if ((done & 0xFF) == 0 &&
                std::chrono::steady_clock::now() > turnDeadline)
            {
                budgetExhausted = true;
                break;
            }
        }
        if (done == kMaxFuncsPerTurn)
        {
            budgetExhausted = true;
        }
        if (budgetExhausted)
        {
            // Remaining work stays queued for the next iteration.
            // Wake the loop so the next poll returns promptly even
            // when the leftover tasks were queued from this thread
            // (which never writes the wakeup fd itself). If a
            // cross-thread producer already wrote the eventfd,
            // wakeup() sees the pending flag and does nothing.
            wakeup();
        }
    }
}
void EventLoop::wakeup()
{
    uint64_t tmp = 1;
#ifdef __linux__
    if (wakeupPending_.exchange(true))
        return;
    int ret = write(wakeupFd_, &tmp, sizeof(tmp));
    (void)ret;
#elif defined _WIN32
    poller_->postEvent(1);
#else
    if (wakeupPending_.exchange(true))
        return;
    int ret = write(wakeupFd_[1], &tmp, sizeof(tmp));
    (void)ret;
#endif
}
void EventLoop::wakeupRead()
{
    ssize_t ret = 0;
#ifdef __linux__
    uint64_t tmp;
    ret = read(wakeupFd_, &tmp, sizeof(tmp));
#elif defined _WIN32
#else
    uint64_t tmp;
    ret = read(wakeupFd_[0], &tmp, sizeof(tmp));
#endif
#ifndef _WIN32
    if (ret > 0)
        wakeupPending_.store(false);
#endif
    if (ret < 0)
        LOG_SYSERR << "wakeup read error";
}

void EventLoop::moveToCurrentThread()
{
    if (isRunning())
    {
        LOG_FATAL << "EventLoop cannot be moved when running";
        throw std::logic_error("EventLoop cannot be moved when running");
    }
    if (isInLoopThread())
    {
        LOG_WARN << "This EventLoop is already in the current thread";
        return;
    }
    if (t_loopInThisThread)
    {
        LOG_FATAL << "There is already an EventLoop in this thread, you cannot "
                     "move another in";
        throw std::logic_error(
            "There is already an EventLoop in this thread");
    }
    *threadLocalLoopPtr_ = nullptr;
    t_loopInThisThread = this;
    threadLocalLoopPtr_ = &t_loopInThisThread;
    threadId_ = std::this_thread::get_id();
}

void EventLoop::runOnQuit(Func &&cb)
{
    funcsOnQuit_.enqueue(std::move(cb));
}

void EventLoop::runOnQuit(const Func &cb)
{
    funcsOnQuit_.enqueue(cb);
}

void EventLoop::queuePostIteration(Func &&cb)
{
    assertInLoopThread();
    postIterationFuncs_.push_back(std::move(cb));
}

}
