#include <trantor/net/EventLoop.h>

#include "TimerQueue.h"
#include "Channel.h"
#ifdef __linux__
#include <sys/timerfd.h>
#endif
#include <string.h>
#include <iostream>
#include <limits>
#ifndef _WIN32
#include <unistd.h>
#endif

using namespace trantor;
#ifdef __linux__
static int createTimerfd()
{
    int timerfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timerfd < 0)
    {
        std::cerr << "create timerfd failed!" << std::endl;
    }
    return timerfd;
}

static struct timespec howMuchTimeFromNow(const TimePoint &when,
                                          const TimePoint &now)
{
    auto microSeconds =
        std::chrono::duration_cast<std::chrono::microseconds>(when - now)
            .count();
    if (microSeconds < 100)
    {
        microSeconds = 100;
    }
    struct timespec ts;
    ts.tv_sec = static_cast<time_t>(microSeconds / 1000000);
    ts.tv_nsec = static_cast<long>((microSeconds % 1000000) * 1000);
    return ts;
}
static void resetTimerfd(int timerfd,
                         const TimePoint &expiration,
                         const TimePoint &now)
{
    struct itimerspec newValue;
    struct itimerspec oldValue;
    memset(&newValue, 0, sizeof(newValue));
    memset(&oldValue, 0, sizeof(oldValue));
    newValue.it_value = howMuchTimeFromNow(expiration, now);
    int ret = ::timerfd_settime(timerfd, 0, &newValue, &oldValue);
    if (ret)
    {
    }
}
static void readTimerfd(int timerfd, const TimePoint &)
{
    uint64_t howmany;
    ssize_t n = ::read(timerfd, &howmany, sizeof howmany);
    if (n != sizeof howmany)
    {
        LOG_ERROR << "TimerQueue::handleRead() reads " << n
                  << " bytes instead of 8";
    }
}

void TimerQueue::handleRead()
{
    loop_->assertInLoopThread();
    const auto now = std::chrono::steady_clock::now();
    readTimerfd(timerfd_, now);

    expiredScratch_.clear();
    getExpired(now, expiredScratch_);

    callingExpiredTimers_ = true;
    for (auto const &timerPtr : expiredScratch_)
    {
        if (timerIdContains(timerPtr->id()))
        {
            timerPtr->run();
        }
    }
    callingExpiredTimers_ = false;

    reset(expiredScratch_, now);
}
#else
static int64_t howMuchTimeFromNow(const TimePoint &when)
{
    auto microSeconds = std::chrono::duration_cast<std::chrono::microseconds>(
                            when - std::chrono::steady_clock::now())
                            .count();
    if (microSeconds < 1000)
    {
        microSeconds = 1000;
    }
    return microSeconds / 1000;
}
void TimerQueue::processTimers()
{
    loop_->assertInLoopThread();
    const auto now = std::chrono::steady_clock::now();

    expiredScratch_.clear();
    getExpired(now, expiredScratch_);

    callingExpiredTimers_ = true;
    for (auto const &timerPtr : expiredScratch_)
    {
        if (timerIdContains(timerPtr->id()))
        {
            timerPtr->run();
        }
    }
    callingExpiredTimers_ = false;

    reset(expiredScratch_, now);
}
#endif
TimerQueue::TimerQueue(EventLoop *loop)
    : loop_(loop),
#ifdef __linux__
      timerfd_(createTimerfd()),
      timerfdChannelPtr_(new Channel(loop, timerfd_)),
#endif
      timers_(),
      callingExpiredTimers_(false)
{
#ifdef __linux__
    timerfdChannelPtr_->setReadCallback(
        std::bind(&TimerQueue::handleRead, this));
    timerfdChannelPtr_->enableReading();
#endif
}
#ifdef __linux__
void TimerQueue::reset()
{
    loop_->runInLoop([this]() {
        timerfdChannelPtr_->disableAll();
        timerfdChannelPtr_->remove();
        close(timerfd_);
        timerfd_ = createTimerfd();
        timerfdChannelPtr_ = std::make_shared<Channel>(loop_, timerfd_);
        timerfdChannelPtr_->setReadCallback(
            std::bind(&TimerQueue::handleRead, this));
        timerfdChannelPtr_->enableReading();
        if (!timers_.empty())
        {
            const auto nextExpire = timers_.top()->when();
            resetTimerfd(timerfd_,
                         nextExpire,
                         std::chrono::steady_clock::now());
        }
    });
}
#endif
TimerQueue::~TimerQueue()
{
#ifdef __linux__
    auto chlPtr = timerfdChannelPtr_;
    auto fd = timerfd_;
    loop_->runInLoop([chlPtr, fd]() {
        chlPtr->disableAll();
        chlPtr->remove();
        ::close(fd);
    });
#endif
}

TimerId TimerQueue::addTimer(const TimerCallback &cb,
                             const TimePoint &when,
                             const TimeInterval &interval)
{
    if (loop_->isInLoopThread())
    {
        // Same-thread insertion (runInLoop would also run inline),
        // but sourced from the husk free list when possible.
        TimerPtr timerPtr = acquireTimer(cb, when, interval);
        addTimerInLoop(timerPtr);
        return timerPtr->id();
    }
    std::shared_ptr<Timer> timerPtr =
        std::make_shared<Timer>(cb, when, interval);

    loop_->runInLoop([this, timerPtr]() { addTimerInLoop(timerPtr); });
    return timerPtr->id();
}
TimerId TimerQueue::addTimer(TimerCallback &&cb,
                             const TimePoint &when,
                             const TimeInterval &interval)
{
    if (loop_->isInLoopThread())
    {
        TimerPtr timerPtr = acquireTimer(std::move(cb), when, interval);
        addTimerInLoop(timerPtr);
        return timerPtr->id();
    }
    std::shared_ptr<Timer> timerPtr =
        std::make_shared<Timer>(std::move(cb), when, interval);

    loop_->runInLoop([this, timerPtr]() { addTimerInLoop(timerPtr); });
    return timerPtr->id();
}
TimerPtr TimerQueue::acquireTimer(const TimerCallback &cb,
                                  const TimePoint &when,
                                  const TimeInterval &interval)
{
    loop_->assertInLoopThread();
    if (!freeTimers_.empty())
    {
        TimerPtr timerPtr = freeTimers_.back();
        freeTimers_.pop_back();
        timerPtr->resetForReuse(cb, when, interval);
        return timerPtr;
    }
    return std::make_shared<Timer>(cb, when, interval);
}
TimerPtr TimerQueue::acquireTimer(TimerCallback &&cb,
                                  const TimePoint &when,
                                  const TimeInterval &interval)
{
    loop_->assertInLoopThread();
    if (!freeTimers_.empty())
    {
        TimerPtr timerPtr = freeTimers_.back();
        freeTimers_.pop_back();
        timerPtr->resetForReuse(std::move(cb), when, interval);
        return timerPtr;
    }
    return std::make_shared<Timer>(std::move(cb), when, interval);
}
void TimerQueue::recycleTimer(const TimerPtr &timer)
{
    loop_->assertInLoopThread();
    if (freeTimers_.size() < static_cast<size_t>(kMaxFreeTimers))
    {
        timer->clearCallback();
        freeTimers_.push_back(timer);
    }
}
void TimerQueue::addTimerInLoop(const TimerPtr &timer)
{
    loop_->assertInLoopThread();
    timerIdInsert(timer->id());
    if (insert(timer))
    {
#ifdef __linux__
        resetTimerfd(timerfd_,
                     timer->when(),
                     std::chrono::steady_clock::now());
#endif
    }
}

void TimerQueue::invalidateTimer(TimerId id)
{
    loop_->runInLoop([this, id]() { timerIdErase(id); });
}

bool TimerQueue::insert(const TimerPtr &timerPtr)
{
    loop_->assertInLoopThread();
    bool earliestChanged = false;
    if (timers_.size() == 0 || *timerPtr < *timers_.top())
    {
        earliestChanged = true;
    }
    timers_.push(timerPtr);
    return earliestChanged;
}
#ifndef __linux__
int64_t TimerQueue::getTimeout() const
{
    loop_->assertInLoopThread();
    if (timers_.empty())
    {
        return 10000;
    }
    else
    {
        return howMuchTimeFromNow(timers_.top()->when());
    }
}
#endif

void TimerQueue::getExpired(const TimePoint &now,
                            std::vector<TimerPtr> &expired)
{
    while (!timers_.empty())
    {
        if (timers_.top()->when() < now)
        {
            expired.push_back(timers_.top());
            timers_.pop();
        }
        else
            break;
    }
}
void TimerQueue::reset(const std::vector<TimerPtr> &expired,
                       const TimePoint &now)
{
    loop_->assertInLoopThread();
    for (auto const &timerPtr : expired)
    {
        if (timerIdContains(timerPtr->id()))
        {
            if (timerPtr->isRepeat())
            {
                timerPtr->restart(now);
                insert(timerPtr);
            }
            else
            {
                timerIdErase(timerPtr->id());
                recycleTimer(timerPtr);
            }
        }
        else
        {
            // Invalidated before expiry: its id is already erased,
            // so the husk can be recycled like a fired one-shot.
            recycleTimer(timerPtr);
        }
    }
#ifdef __linux__
    if (!timers_.empty())
    {
        const auto nextExpire = timers_.top()->when();
        resetTimerfd(timerfd_, nextExpire, now);
    }
#endif
}

namespace
{
constexpr uint64_t kTimerIdEmpty = 0;
constexpr uint64_t kTimerIdTombstone = (std::numeric_limits<uint64_t>::max)();
inline uint64_t hashTimerId(uint64_t id)
{
    id ^= id >> 32;
    id *= 0x9e3779b97f4a7c15ULL;
    id ^= id >> 32;
    return id;
}
}

bool TimerQueue::timerIdContains(uint64_t id) const
{
    if (timerIdSlots_.empty() || id == kTimerIdEmpty ||
        id == kTimerIdTombstone)
        return false;
    const size_t mask = timerIdSlots_.size() - 1;
    size_t pos = static_cast<size_t>(hashTimerId(id)) & mask;
    for (;;)
    {
        const uint64_t slot = timerIdSlots_[pos];
        if (slot == kTimerIdEmpty)
            return false;
        if (slot == id)
            return true;
        pos = (pos + 1) & mask;
    }
}

void TimerQueue::timerIdInsert(uint64_t id)
{
    if (id == kTimerIdEmpty || id == kTimerIdTombstone)
        return;
    if (timerIdSlots_.empty())
    {
        timerIdGrow(64);
    }
    else if ((timerIdUsed_ + timerIdTombstones_ + 1) * 10 >
             timerIdSlots_.size() * 7)
    {
        timerIdGrow(timerIdSlots_.size() * 2);
    }
    const size_t mask = timerIdSlots_.size() - 1;
    size_t pos = static_cast<size_t>(hashTimerId(id)) & mask;
    size_t firstTombstone = mask + 1;
    for (;;)
    {
        uint64_t &slot = timerIdSlots_[pos];
        if (slot == id)
            return;
        if (slot == kTimerIdEmpty)
        {
            if (firstTombstone <= mask)
            {
                timerIdSlots_[firstTombstone] = id;
                --timerIdTombstones_;
            }
            else
            {
                slot = id;
            }
            ++timerIdUsed_;
            return;
        }
        if (slot == kTimerIdTombstone && firstTombstone > mask)
            firstTombstone = pos;
        pos = (pos + 1) & mask;
    }
}

void TimerQueue::timerIdErase(uint64_t id)
{
    if (timerIdSlots_.empty() || id == kTimerIdEmpty ||
        id == kTimerIdTombstone)
        return;
    const size_t mask = timerIdSlots_.size() - 1;
    size_t pos = static_cast<size_t>(hashTimerId(id)) & mask;
    for (;;)
    {
        uint64_t &slot = timerIdSlots_[pos];
        if (slot == kTimerIdEmpty)
            return;
        if (slot == id)
        {
            slot = kTimerIdTombstone;
            --timerIdUsed_;
            ++timerIdTombstones_;
            return;
        }
        pos = (pos + 1) & mask;
    }
}

void TimerQueue::timerIdGrow(size_t minCapacity)
{
    size_t capacity = 64;
    while (capacity < minCapacity)
        capacity <<= 1;
    std::vector<uint64_t> fresh(capacity, kTimerIdEmpty);
    const size_t mask = capacity - 1;
    for (const uint64_t id : timerIdSlots_)
    {
        if (id == kTimerIdEmpty || id == kTimerIdTombstone)
            continue;
        size_t pos = static_cast<size_t>(hashTimerId(id)) & mask;
        while (fresh[pos] != kTimerIdEmpty)
            pos = (pos + 1) & mask;
        fresh[pos] = id;
    }
    timerIdSlots_.swap(fresh);
    timerIdTombstones_ = 0;
}
