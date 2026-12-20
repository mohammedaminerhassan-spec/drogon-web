#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)
#include <ultrantor/utils/Logger.h>
#include "Channel.h"
#include "KqueuePoller.h"

#include <poll.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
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
        // Without a kqueue the child cannot perform any I/O and poll()
        // would silently sleep forever. Fail closed rather than hang.
        LOG_FATAL << "KqueuePoller: failed to re-create kqueue after fork; "
                     "the event loop cannot continue: "
                  << std::strerror(errno);
        std::abort();
    }
    // Any updates deferred by the parent were never applied; re-register
    // every channel directly and drop the stale dirty bookkeeping.
    dirtyChannels_.clear();
    for (auto &entry : channels_)
    {
        ChannelState &state = entry.second;
        state.registeredEvents = 0;
        state.channel->pollerDirty_ = false;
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
    // batchSeen_ gives O(1) dedup/merge per channel; the previous linear
    // scan over *activeChannels was O(n^2) for batches with many ready fds.
    batchSeen_.clear();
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
        if (batchSeen_.count(channel) != 0)
        {
            channel->setRevents(channel->revents() | revents);
            continue;
        }
        batchSeen_.insert(channel);
        channel->setRevents(revents);
        activeChannels->push_back(channel);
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
        if (ownerLoop()->isRunning())
        {
            // Coalesce enable/disable toggles within one loop turn (mirrors
            // EpollPoller::updateChannel): flush() at the end of the
            // iteration applies only the final event mask with a single
            // kevent() per channel instead of one syscall per toggle.
            // Registrations (kNew/kDeleted above) stay immediate.
            markDirty(channel);
            return;
        }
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

void KqueuePoller::markDirty(Channel *channel)
{
    if (!channel->pollerDirty_)
    {
        channel->pollerDirty_ = true;
        dirtyChannels_.push_back(channel);
    }
}

void KqueuePoller::clearDirty(Channel *channel)
{
    if (channel->pollerDirty_)
    {
        channel->pollerDirty_ = false;
        // Order-insensitive: flush() processes every remaining entry and
        // skips ones whose pollerDirty_ flag was cleared.
        const auto it = std::find(dirtyChannels_.begin(),
                                  dirtyChannels_.end(),
                                  channel);
        if (it != dirtyChannels_.end())
        {
            *it = dirtyChannels_.back();
            dirtyChannels_.pop_back();
        }
    }
}

void KqueuePoller::flush()
{
    if (dirtyChannels_.empty())
    {
        return;
    }
    std::vector<Channel *> pending;
    pending.swap(dirtyChannels_);
    for (Channel *channel : pending)
    {
        if (!channel->pollerDirty_)
        {
            continue;
        }
        channel->pollerDirty_ = false;
        const int fd = channel->fd();
        auto it = channels_.find(fd);
        if (it == channels_.end() || it->second.channel != channel)
        {
            continue;
        }
        ChannelState &state = it->second;
        const bool wantRead = wantsRead(channel->events());
        const bool wantWrite = wantsWrite(channel->events());
        if (!applyFilters(channel, wantRead, wantWrite, state))
        {
            LOG_ERROR << "KqueuePoller: modification failed for fd = " << fd;
            channel->setIndex(kDeleted);
        }
        else if (!wantRead && !wantWrite)
        {
            channel->setIndex(kDeleted);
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
    clearDirty(channel);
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
    if (channel != nullptr)
    {
        // Must drop any pending deferred update: flush() would otherwise
        // touch the destroyed Channel through applyFilters().
        clearDirty(channel);
        liveChannels_.erase(channel);
    }
}

}

#endif
