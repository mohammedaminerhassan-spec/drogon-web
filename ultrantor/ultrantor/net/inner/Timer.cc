#include "Timer.h"
#include <ultrantor/utils/Logger.h>
#include <ultrantor/net/EventLoop.h>

namespace ultrantor
{
std::atomic<TimerId> Timer::timersCreated_ = ATOMIC_VAR_INIT(InvalidTimerId);
Timer::Timer()
    : callback_(), when_(), interval_(0), repeat_(false), id_(0)
{
}
Timer::Timer(const TimerCallback &cb,
             const TimePoint &when,
             const TimeInterval &interval)
    : callback_(cb),
      when_(when),
      interval_(interval),
      repeat_(interval.count() > 0),
      id_(timersCreated_.fetch_add(1, std::memory_order_relaxed) + 1)
{
}
Timer::Timer(TimerCallback &&cb,
             const TimePoint &when,
             const TimeInterval &interval)
    : callback_(std::move(cb)),
      when_(when),
      interval_(interval),
      repeat_(interval.count() > 0),
      id_(timersCreated_.fetch_add(1, std::memory_order_relaxed) + 1)
{
}
void Timer::run() const
{
    callback_();
}
void Timer::resetForReuse(const TimerCallback &cb,
                          const TimePoint &when,
                          const TimeInterval &interval)
{
    callback_ = cb;
    when_ = when;
    interval_ = interval;
    repeat_ = interval.count() > 0;
    id_ = timersCreated_.fetch_add(1, std::memory_order_relaxed) + 1;
}
void Timer::resetForReuse(TimerCallback &&cb,
                          const TimePoint &when,
                          const TimeInterval &interval)
{
    callback_ = std::move(cb);
    when_ = when;
    interval_ = interval;
    repeat_ = interval.count() > 0;
    id_ = timersCreated_.fetch_add(1, std::memory_order_relaxed) + 1;
}
void Timer::clearCallback()
{
    callback_ = TimerCallback();
}
void Timer::restart(const TimePoint &now)
{
    if (repeat_)
    {
        when_ = now + interval_;
    }
    else
        when_ = std::chrono::steady_clock::now();
}
bool Timer::operator<(const Timer &t) const
{
    return when_ < t.when_;
}
bool Timer::operator>(const Timer &t) const
{
    return when_ > t.when_;
}
}
