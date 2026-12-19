#include <ultrantor/utils/Logger.h>
#include "Channel.h"
#include "EpollPoller.h"
#include <algorithm>
#ifdef __linux__
#include <poll.h>
#include <sys/epoll.h>
#include <unistd.h>
#include <assert.h>
#include <strings.h>
#include <cerrno>
#include <cstring>
#include <iostream>
#if (defined(__sparc__) || defined(__sparc))
#define ULTRANTOR_RDHUP 0x2800
#endif
#elif defined _WIN32
#include "Wepoll.h"
#include <assert.h>
#include <iostream>
#include <winsock2.h>
#include <fcntl.h>
#define EPOLL_CLOEXEC _O_NOINHERIT
#endif
namespace ultrantor
{
#if defined __linux__ || defined _WIN32

#if defined __linux__
static_assert(EPOLLIN == POLLIN, "EPOLLIN != POLLIN");
static_assert(EPOLLPRI == POLLPRI, "EPOLLPRI != POLLPRI");
static_assert(EPOLLOUT == POLLOUT, "EPOLLOUT != POLLOUT");
#if (defined(__sparc__) || defined(__sparc))
static_assert(EPOLLRDHUP & ULTRANTOR_RDHUP,
              "EPOLLRDHUP not included in ULTRANTOR_RDHUP");
#else
static_assert(EPOLLRDHUP == POLLRDHUP, "EPOLLRDHUP != POLLRDHUP");
#endif
static_assert(EPOLLERR == POLLERR, "EPOLLERR != POLLERR");
static_assert(EPOLLHUP == POLLHUP, "EPOLLHUP != POLLHUP");
#endif

namespace
{
const int kNew = -1;
const int kAdded = 1;
const int kDeleted = 2;
}

EpollPoller::EpollPoller(EventLoop *loop)
    : Poller(loop),
#ifdef _WIN32
      epollfd_(::epoll_create1(0)),
#else
      epollfd_(::epoll_create1(EPOLL_CLOEXEC)),
#endif
      events_(kInitEventListSize)
{
}
EpollPoller::~EpollPoller()
{
#ifdef _WIN32
    epoll_close(epollfd_);
#else
    close(epollfd_);
#endif
}
#ifdef _WIN32
void EpollPoller::postEvent(uint64_t event)
{
    epoll_post_signal(epollfd_, event);
}
#endif
void EpollPoller::poll(int timeoutMs, ChannelList *activeChannels)
{
    int numEvents = ::epoll_wait(epollfd_,
                                 &*events_.begin(),
                                 static_cast<int>(events_.size()),
                                 timeoutMs);
    int savedErrno = errno;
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
    else if (numEvents == 0)
    {
    }
    else
    {
        if (savedErrno != EINTR)
        {
            errno = savedErrno;
            LOG_SYSERR << "EPollEpollPoller::poll()";
        }
    }
    return;
}
void EpollPoller::fillActiveChannels(int numEvents,
                                     ChannelList *activeChannels) const
{
    assert(static_cast<size_t>(numEvents) <= events_.size());
    for (int i = 0; i < numEvents; ++i)
    {
#ifdef _WIN32
        if (events_[i].events == EPOLLEVENT)
        {
            eventCallback_(events_[i].data.u64);
            continue;
        }
#endif
        Channel *channel = static_cast<Channel *>(events_[i].data.ptr);
#ifndef NDEBUG
        int fd = channel->fd();
        ChannelMap::const_iterator it = channels_.find(fd);
        assert(it != channels_.end());
        assert(it->second == channel);
#endif
        int revents = events_[i].events;
#if defined(__linux__) && (defined(__sparc__) || defined(__sparc))
        if (revents & EPOLLRDHUP)
        {
            revents &= ~EPOLLRDHUP;
            revents |= POLLRDHUP;
        }
#endif
        channel->setRevents(revents);
        activeChannels->push_back(channel);
    }
}
void EpollPoller::updateChannel(Channel *channel)
{
    assertInLoopThread();
    assert(channel->fd() >= 0);

    const int index = channel->index();
    if (index == kNew || index == kDeleted)
    {
#ifndef NDEBUG
        int fd = channel->fd();
        if (index == kNew)
        {
            assert(channels_.find(fd) == channels_.end());
            channels_[fd] = channel;
        }
        else
        {
            assert(channels_.find(fd) != channels_.end());
            assert(channels_[fd] == channel);
        }
#endif
        channel->setIndex(kAdded);
        linkChannel(channel);
        update(EPOLL_CTL_ADD, channel);
    }
    else
    {
#ifndef NDEBUG
        int fd = channel->fd();
        (void)fd;
        assert(channels_.find(fd) != channels_.end());
        assert(channels_[fd] == channel);
#endif
        assert(index == kAdded);
        if (ownerLoop()->isRunning())
        {
            // Coalesce enable/disable toggles within one loop turn: the
            // flush() at the end of the iteration applies only the final
            // event mask with a single epoll_ctl per channel, instead of a
            // syscall per toggle. Registrations (kNew/kDeleted above) stay
            // immediate so new channels are pollable without delay.
            markDirty(channel);
            return;
        }
        if (channel->isNoneEvent())
        {
            update(EPOLL_CTL_DEL, channel);
            channel->setIndex(kDeleted);
        }
        else
        {
            update(EPOLL_CTL_MOD, channel);
        }
    }
}
void EpollPoller::markDirty(Channel *channel)
{
    if (!channel->pollerDirty_)
    {
        channel->pollerDirty_ = true;
        dirtyChannels_.push_back(channel);
    }
}
void EpollPoller::clearDirty(Channel *channel)
{
    if (channel->pollerDirty_)
    {
        channel->pollerDirty_ = false;
        // Order-insensitive: flush() processes every remaining entry and
        // skips ones whose pollerDirty_ flag was cleared.
        const auto it =
            std::find(dirtyChannels_.begin(), dirtyChannels_.end(), channel);
        if (it != dirtyChannels_.end())
        {
            *it = dirtyChannels_.back();
            dirtyChannels_.pop_back();
        }
    }
}
void EpollPoller::flush()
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
        if (channel->index() != kAdded)
        {
            continue;
        }
        if (channel->isNoneEvent())
        {
            update(EPOLL_CTL_DEL, channel);
            channel->setIndex(kDeleted);
        }
        else
        {
            update(EPOLL_CTL_MOD, channel);
        }
    }
}
void EpollPoller::removeChannel(Channel *channel, bool fdClosed)
{
    EpollPoller::assertInLoopThread();
    clearDirty(channel);
#ifndef NDEBUG
    int fd = channel->fd();
    assert(channels_.find(fd) != channels_.end());
    assert(channels_[fd] == channel);
    size_t n = channels_.erase(fd);
    (void)n;
    assert(n == 1);
#endif
    assert(channel->isNoneEvent());
    int index = channel->index();
    assert(index == kAdded || index == kDeleted);
#ifdef _WIN32
    (void)fdClosed;
    const bool shouldDelete = index == kAdded;
#else
    const bool shouldDelete = index == kAdded && !fdClosed;
#endif
    if (shouldDelete)
    {
        update(EPOLL_CTL_DEL, channel);
    }
    unlinkChannel(channel);
    channel->registeredEvents_ = -1;
    channel->setIndex(kNew);
}
void EpollPoller::linkChannel(Channel *channel)
{
    if (channel->epollListed_)
        return;
    channel->epollListed_ = true;
    channel->epollPrev_ = nullptr;
    channel->epollNext_ = registeredHead_;
    if (registeredHead_ != nullptr)
        registeredHead_->epollPrev_ = channel;
    registeredHead_ = channel;
}
void EpollPoller::unlinkChannel(Channel *channel)
{
    if (!channel->epollListed_)
        return;
    if (channel->epollPrev_ != nullptr)
        channel->epollPrev_->epollNext_ = channel->epollNext_;
    else
        registeredHead_ = channel->epollNext_;
    if (channel->epollNext_ != nullptr)
        channel->epollNext_->epollPrev_ = channel->epollPrev_;
    channel->epollNext_ = nullptr;
    channel->epollPrev_ = nullptr;
    channel->epollListed_ = false;
}
void EpollPoller::onChannelDestroyed(Channel *channel)
{
    clearDirty(channel);
    unlinkChannel(channel);
#ifndef NDEBUG
    auto it = channels_.find(channel->fd());
    if (it != channels_.end() && it->second == channel)
        channels_.erase(it);
#endif
}
void EpollPoller::resetAfterFork()
{
    for (Channel *channel : dirtyChannels_)
    {
        channel->pollerDirty_ = false;
    }
    dirtyChannels_.clear();
#ifdef _WIN32
    if (epollfd_ != nullptr)
        epoll_close(epollfd_);
    epollfd_ = ::epoll_create1(0);
#else
    if (epollfd_ >= 0)
        close(epollfd_);
    epollfd_ = ::epoll_create1(EPOLL_CLOEXEC);
#endif
    for (Channel *channel = registeredHead_; channel != nullptr;
         channel = channel->epollNext_)
    {
        channel->registeredEvents_ = -1;
        if (channel->index() == kAdded && !channel->isNoneEvent())
            update(EPOLL_CTL_ADD, channel);
    }
}
void EpollPoller::update(int operation, Channel *channel)
{
    struct epoll_event event;
    memset(&event, 0, sizeof(event));
    event.events = channel->events();
#if defined(__linux__) && (defined(__sparc__) || defined(__sparc))
    if (event.events & ULTRANTOR_RDHUP)
    {
        event.events &= ~ULTRANTOR_RDHUP;
        event.events |= EPOLLRDHUP;
    }
#endif
    event.data.ptr = channel;
    int fd = channel->fd();
    if (operation == EPOLL_CTL_MOD &&
        channel->registeredEvents_ == static_cast<int>(event.events))
    {
        return;
    }
    if (::epoll_ctl(epollfd_, operation, fd, &event) == 0)
    {
        if (operation == EPOLL_CTL_DEL)
            channel->registeredEvents_ = -1;
        else
            channel->registeredEvents_ = static_cast<int>(event.events);
        return;
    }
    const int savedErrno = errno;
    if (operation == EPOLL_CTL_DEL)
    {
        channel->registeredEvents_ = -1;
        if (savedErrno == ENOENT)
        {
            LOG_TRACE << "epoll_ctl(EPOLL_CTL_DEL) fd = " << fd
                      << " already removed";
        }
        else
        {
            LOG_ERROR << "epoll_ctl(EPOLL_CTL_DEL) fd = " << fd
                      << " failed: " << std::strerror(savedErrno);
        }
        return;
    }
    if (operation == EPOLL_CTL_ADD && savedErrno == EEXIST)
    {
        if (::epoll_ctl(epollfd_, EPOLL_CTL_MOD, fd, &event) == 0)
        {
            channel->registeredEvents_ = static_cast<int>(event.events);
            LOG_WARN << "epoll_ctl(EPOLL_CTL_ADD) fd = " << fd
                     << " already registered; recovered with MOD";
            return;
        }
        LOG_ERROR << "epoll_ctl(EPOLL_CTL_ADD) fd = " << fd
                  << " already registered and MOD recovery failed: "
                  << std::strerror(errno);
    }
    else
    {
        LOG_ERROR << "epoll_ctl op = " << operation << " fd = " << fd
                  << " failed: " << std::strerror(savedErrno);
    }
    (void)::epoll_ctl(epollfd_, EPOLL_CTL_DEL, fd, &event);
    channel->registeredEvents_ = -1;
    channel->setIndex(kDeleted);
}
#else
EpollPoller::EpollPoller(EventLoop *loop) : Poller(loop)
{
    assert(false);
}
EpollPoller::~EpollPoller()
{
}
void EpollPoller::poll(int, ChannelList *)
{
}
void EpollPoller::flush()
{
}
void EpollPoller::updateChannel(Channel *)
{
}
void EpollPoller::removeChannel(Channel *, bool)
{
}

#endif
}
