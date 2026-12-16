#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)
#include <ultrantor/utils/Logger.h>
#include "Channel.h"
#include "KqueuePoller.h"

#include <poll.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>

namespace ultrantor
{
namespace
{
const int kNew = -1;
const int kAdded = 1;
const int kDeleted = 2;

bool wantsRead(int events)
{
    return (events & Channel::kReadEvent) != 0;
}
bool wantsWrite(int events)
{
    return (events & Channel::kWriteEvent) != 0;
}
}

KqueuePoller::KqueuePoller(EventLoop *loop)
    : Poller(loop), events_(kInitEventListSize)
{
    kq_ = ::kqueue();
    valid_ = kq_ >= 0;
    if (!valid_)
    {
        LOG_ERROR << "KqueuePoller: kqueue() failed: "
                  << std::strerror(errno)
                  << " (factory falls back to PollPoller)";
    }
}

KqueuePoller::~KqueuePoller()
{
    if (kq_ >= 0)
        ::close(kq_);
}

void KqueuePoller::resetAfterFork()
{
    if (kq_ >= 0)
        ::close(kq_);
    kq_ = ::kqueue();
    valid_ = kq_ >= 0;
    if (!valid_)
    {
        LOG_ERROR << "KqueuePoller::resetAfterFork: kqueue() failed: "
                  << std::strerror(errno);
        return;
    }
    for (auto &entry : channels_)
    {
        ChannelState &state = entry.second;
        state.registeredEvents = 0;
        applyFilters(state.channel,
                     wantsRead(state.channel->events()),
                     wantsWrite(state.channel->events()),
                     state);
    }
}

bool KqueuePoller::applyFilters(Channel *channel,
                                bool wantRead,
                                bool wantWrite,
                                ChannelState &state)
{
    const bool hasRead = (state.registeredEvents & Channel::kReadEvent) != 0;
    const bool hasWrite = (state.registeredEvents & Channel::kWriteEvent) != 0;
    if (hasRead == wantRead && hasWrite == wantWrite)
        return true;
    if (!valid_)
        return false;

    struct kevent changelist[2];
    struct kevent eventlist[2];
    int nchanges = 0;
    const int fd = channel->fd();
    if (wantRead && !hasRead)
    {
        EV_SET(&changelist[nchanges++],
               static_cast<uintptr_t>(fd),
               EVFILT_READ,
               EV_ADD,
               0,
               0,
               channel);
    }
    else if (!wantRead && hasRead)
    {
        EV_SET(&changelist[nchanges++],
               static_cast<uintptr_t>(fd),
               EVFILT_READ,
               EV_DELETE,
               0,
               0,
               channel);
    }
    if (wantWrite && !hasWrite)
    {
        EV_SET(&changelist[nchanges++],
               static_cast<uintptr_t>(fd),
               EVFILT_WRITE,
               EV_ADD,
               0,
               0,
               channel);
    }
    else if (!wantWrite && hasWrite)
    {
        EV_SET(&changelist[nchanges++],
               static_cast<uintptr_t>(fd),
               EVFILT_WRITE,
               EV_DELETE,
               0,
               0,
               channel);
    }
    if (nchanges == 0)
        return true;

    const int numEvents = ::kevent(kq_,
                                   changelist,
                                   nchanges,
                                   eventlist,
                                   nchanges,
                                   nullptr);
    if (numEvents < 0)
    {
        LOG_ERROR << "KqueuePoller: kevent(changelist) fd = " << fd
                  << " failed: " << std::strerror(errno);
        return false;
    }
    bool ok = true;
    for (int i = 0; i < numEvents; ++i)
    {
        const struct kevent &ev = eventlist[i];
        if ((ev.flags & EV_ERROR) == 0)
            continue;
        const int err = static_cast<int>(ev.data);
        if (err == ENOENT)
        {
            LOG_TRACE << "KqueuePoller: kevent fd = "
                      << static_cast<int>(ev.ident)
                      << " filter already removed";
            continue;
        }
        LOG_ERROR << "KqueuePoller: kevent fd = "
                  << static_cast<int>(ev.ident)
                  << " filter = " << ev.filter
                  << " failed: " << std::strerror(err);
        ok = false;
    }
    if (!ok)
        return false;
    state.registeredEvents = 0;
    if (wantRead)
        state.registeredEvents |= Channel::kReadEvent;
    if (wantWrite)
        state.registeredEvents |= Channel::kWriteEvent;
    return true;
}

void KqueuePoller::poll(int timeoutMs, ChannelList *activeChannels)
{
    if (!valid_)
    {
        if (timeoutMs != 0)
            ::poll(nullptr, 0, timeoutMs);
        return;
    }
    struct timespec timeout{};
    struct timespec *timeoutPtr = nullptr;
    if (timeoutMs >= 0)
    {
        timeout.tv_sec = static_cast<time_t>(timeoutMs / 1000);
        timeout.tv_nsec = static_cast<long>((timeoutMs % 1000) * 1000000);
        timeoutPtr = &timeout;
    }
    const int numEvents = ::kevent(kq_,
                                   nullptr,
                                   0,
                                   events_.data(),
                                   static_cast<int>(events_.size()),
                                   timeoutPtr);
    const int savedErrno = errno;
    if (numEvents > 0)
    {
        if (static_cast<size_t>(numEvents) > activeChannels->capacity())
            activeChannels->reserve(static_cast<size_t>(numEvents));
        fillActiveChannels(numEvents, activeChannels);
        if (static_cast<size_t>(numEvents) == events_.size() &&
            events_.size() < kMaxEventListSize)
        {
            const size_t grown = events_.size() * 2;
            events_.resize(grown < kMaxEventListSize ? grown
                                                      : kMaxEventListSize);
        }
    }
    else if (numEvents < 0)
    {
        if (savedErrno != EINTR)
        {
            errno = savedErrno;
            LOG_SYSERR << "KqueuePoller::poll()";
        }
    }
}

void KqueuePoller::fillActiveChannels(int numEvents,
                                       ChannelList *activeChannels) const
{
    for (int i = 0; i < numEvents; ++i)
    {
        const struct kevent &ev = events_[static_cast<size_t>(i)];
        if ((ev.flags & EV_ERROR) != 0)
        {
            const int err = static_cast<int>(ev.data);
            if (err != 0)
            {
                LOG_WARN << "KqueuePoller: EV_ERROR fd = "
                         << static_cast<int>(ev.ident)
                         << " failed: " << std::strerror(err);
            }
            continue;
        }
        auto *channel = static_cast<Channel *>(ev.udata);
        if (channel == nullptr)
            continue;
        // Validate by pointer value BEFORE dereferencing: a kevent
        // whose udata Channel was destroyed without a prior
        // removeChannel still carries the dangling pointer, and
        // channel->fd() on it is a use-after-free.
        if (liveChannels_.count(channel) == 0)
            continue;
        const auto it = channels_.find(channel->fd());
        if (it == channels_.end() || it->second.channel != channel)
            continue;

        int revents = 0;
        if (ev.filter == EVFILT_READ)
            revents |= POLLIN;
        else if (ev.filter == EVFILT_WRITE)
            revents |= POLLOUT;
        else
            continue;
        if ((ev.flags & EV_EOF) != 0)
            revents |= POLLHUP;
        bool merged = false;
        for (auto *active : *activeChannels)
        {
            if (active == channel)
            {
                channel->setRevents(channel->revents() | revents);
                merged = true;
                break;
            }
        }
        if (!merged)
        {
            channel->setRevents(revents);
            activeChannels->push_back(channel);
        }
    }
}

void KqueuePoller::updateChannel(Channel *channel)
{
    assertInLoopThread();
    assert(channel->fd() >= 0);

    liveChannels_.insert(channel);
    const int fd = channel->fd();
    const int index = channel->index();
    if (index == kNew || index == kDeleted)
    {
#ifndef NDEBUG
        if (index == kNew)
        {
            const auto it = channels_.find(fd);
            assert(it == channels_.end() || it->second.channel == channel);
        }
#endif
        ChannelState &state = channels_[fd];
        state.channel = channel;
        channel->setIndex(kAdded);
        if (!applyFilters(channel,
                          wantsRead(channel->events()),
                          wantsWrite(channel->events()),
                          state))
        {
            LOG_ERROR << "KqueuePoller: registration failed for fd = " << fd;
            channel->setIndex(kDeleted);
        }
    }
    else
    {
        assert(index == kAdded);
        const auto it = channels_.find(fd);
        assert(it != channels_.end() && it->second.channel == channel);
        if (it == channels_.end())
            return;
        ChannelState &state = it->second;
        if (channel->isNoneEvent())
        {
            if (!applyFilters(channel, false, false, state))
            {
                LOG_ERROR << "KqueuePoller: deregistration failed for fd = "
                          << fd;
            }
            channel->setIndex(kDeleted);
        }
        else
        {
            if (!applyFilters(channel,
                              wantsRead(channel->events()),
                              wantsWrite(channel->events()),
                              state))
            {
                LOG_ERROR << "KqueuePoller: modification failed for fd = "
                          << fd;
                channel->setIndex(kDeleted);
            }
        }
    }
}

void KqueuePoller::removeChannel(Channel *channel, bool fdClosed)
{
    assertInLoopThread();
    assert(channel->isNoneEvent());
    const int index = channel->index();
    assert(index == kAdded || index == kDeleted);
    const int fd = channel->fd();
    liveChannels_.erase(channel);
    const auto it = channels_.find(fd);
    if (it == channels_.end() || it->second.channel != channel)
    {
        channel->setIndex(kNew);
        return;
    }
    if (!fdClosed)
    {
        applyFilters(channel, false, false, it->second);
    }
    channels_.erase(it);
    channel->setIndex(kNew);
}

void KqueuePoller::onChannelDestroyed(Channel *channel)
{
    // List-only bookkeeping (see Poller::onChannelDestroyed): drop
    // the live-channel entry so fillActiveChannels rejects kevents
    // still carrying this channel's udata before dereferencing them.
    // The kernel filter is left to die with the fd (or at the next
    // EV_DELETE for that fd); no syscall here, safe from any thread.
    if (channel != nullptr)
        liveChannels_.erase(channel);
}

}

#endif
