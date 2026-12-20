#if !defined(_WIN32)
#include <ultrantor/utils/Logger.h>
#include "Channel.h"
#include "PollPoller.h"

#include <poll.h>
#include <cerrno>

namespace ultrantor
{
namespace
{
const int kNew = -1;
const int kAdded = 1;
const int kDeleted = 2;
}

PollPoller::PollPoller(EventLoop *loop) : Poller(loop)
{
}

PollPoller::~PollPoller() = default;

void PollPoller::resetAfterFork()
{
    pollfds_.clear();
}

void PollPoller::poll(int timeoutMs, ChannelList *activeChannels)
{
    pollfds_.clear();
    for (const auto &entry : channels_)
    {
        const ChannelState &state = entry.second;
        if (state.events == 0)
            continue;
        struct pollfd pfd;
        pfd.fd = entry.first;
        pfd.events = static_cast<short>(state.events);
        pfd.revents = 0;
        pollfds_.push_back(pfd);
    }

    int numEvents = 0;
    if (!pollfds_.empty())
    {
        numEvents = ::poll(pollfds_.data(),
                           static_cast<nfds_t>(pollfds_.size()),
                           timeoutMs);
    }
    else
    {
        numEvents = ::poll(nullptr, 0, timeoutMs);
    }
    const int savedErrno = errno;
    if (numEvents > 0)
    {
        if (static_cast<size_t>(numEvents) > activeChannels->capacity())
            activeChannels->reserve(static_cast<size_t>(numEvents));
        fillActiveChannels(numEvents, activeChannels);
    }
    else if (numEvents < 0)
    {
        if (savedErrno != EINTR)
        {
            errno = savedErrno;
            LOG_SYSERR << "PollPoller::poll()";
        }
    }
}

void PollPoller::fillActiveChannels(int numEvents,
                                     ChannelList *activeChannels) const
{
    (void)numEvents;
    for (size_t i = 0; i < pollfds_.size(); ++i)
    {
        const struct pollfd &pfd = pollfds_[static_cast<size_t>(i)];
        if (pfd.revents == 0)
            continue;
        const auto it = channels_.find(pfd.fd);
        if (it == channels_.end() || it->second.events == 0)
            continue;
        Channel *channel = it->second.channel;
        channel->setRevents(pfd.revents);
        activeChannels->push_back(channel);
    }
}

void PollPoller::updateChannel(Channel *channel)
{
    assertInLoopThread();
    assert(channel->fd() >= 0);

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
        channels_[fd] = ChannelState{channel, channel->events()};
        channel->setIndex(kAdded);
    }
    else
    {
        assert(index == kAdded);
        const auto it = channels_.find(fd);
        assert(it != channels_.end() && it->second.channel == channel);
        if (it == channels_.end())
            return;
        if (channel->isNoneEvent())
        {
            it->second.events = 0;
            channel->setIndex(kDeleted);
        }
        else
        {
            it->second.events = channel->events();
        }
    }
}

void PollPoller::removeChannel(Channel *channel, bool fdClosed)
{
    (void)fdClosed;
    assertInLoopThread();
    assert(channel->isNoneEvent());
    const int index = channel->index();
    assert(index == kAdded || index == kDeleted);
    (void)index;
    const auto it = channels_.find(channel->fd());
    if (it != channels_.end() && it->second.channel == channel)
        channels_.erase(it);
    channel->setIndex(kNew);
}

}

#endif
