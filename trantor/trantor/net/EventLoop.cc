#include <trantor/net/EventLoop.h>
#include <trantor/utils/Logger.h>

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
#include <signal.h>
#include <fcntl.h>
#include <exception>
#include <stdexcept>

namespace trantor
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
}
EventLoop::~EventLoop()
{
    // An EventLoop that never ran loop() (e.g. only used as a timer
    // registrar) must not leave a dangling thread-local pointer to
    // this destroyed object behind.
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
void EventLoop::queueInLoop(const Func &cb)
{
    funcs_.enqueue(cb);
    if (!isInLoopThread() || !looping_.load(std::memory_order_acquire))
    {
        wakeup();
    }
}
void EventLoop::queueInLoop(Func &&cb)
{
    funcs_.enqueue(std::move(cb));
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
    // Queueing through runInLoop is safe before the loop starts (the
    // erase runs on the first iteration) and after it stops (the
    // queued functor is destroyed with the loop's queue, never run).
    // Dropping the erase merely because the loop is not running yet
    // silently keeps timers the caller already cancelled.
    if (timerQueue_)
        timerQueue_->invalidateTimer(id);
}
void EventLoop::doRunInLoopFuncs()
{
    callingFuncs_ = true;
    {
        auto callingFlagCleaner =
            makeScopeExit([this]() { callingFuncs_ = false; });
        while (!funcs_.empty())
        {
            Func func;
            while (funcs_.dequeue(func))
            {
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
            }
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

}
