#include "Channel.h"
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/inner/Poller.h>
#include <poll.h>
#include <iostream>
namespace ultrantor
{
const int Channel::kNoneEvent = 0;

const int Channel::kReadEvent = POLLIN | POLLPRI;
const int Channel::kWriteEvent = POLLOUT;

Channel::Channel(EventLoop *loop, int fd)
    : loop_(loop), fd_(fd), events_(0), revents_(0), index_(-1), tied_(false)
{
}

Channel::~Channel()
{
    // DESTRUCTION CONTRACT (hard): a Channel must be destroyed on
    // its loop thread, or while the loop is stopped. Off-thread
    // destruction while the loop runs races the poller registries:
    // onChannelDestroyed below is list-only bookkeeping (no syscall,
    // no loop-thread assertion) and keeps the registry consistent,
    // but a concurrent poller mutation or an in-flight event
    // delivery for this channel is a data race. TcpServer/Acceptor
    // teardown routes through the loop thread for this reason.
    if (loop_ != nullptr)
    {
        if (auto *poller = loop_->poller())
            poller->onChannelDestroyed(this);
    }
}

void Channel::remove()
{
    assert(events_ == kNoneEvent);
    registeredEvents_ = -1;
    loop_->removeChannel(this);
}

void Channel::removeAfterClose()
{
    events_ = kNoneEvent;
    registeredEvents_ = -1;
    loop_->removeChannel(this, true);
}

void Channel::update()
{
    loop_->updateChannel(this);
}

void Channel::handleEvent()
{
    if (events_ == kNoneEvent)
        return;
    if (tied_)
    {
        std::shared_ptr<void> guard = tie_.lock();
        if (guard)
        {
            handleEventSafely();
        }
    }
    else
    {
        handleEventSafely();
    }
}
void Channel::handleEventSafely()
{
    if (eventCallback_)
    {
        eventCallback_();
        return;
    }
    if ((revents_ & POLLHUP) && !(revents_ & POLLIN))
    {
        if (closeCallback_)
            closeCallback_();
    }
    if (revents_ & (POLLNVAL | POLLERR))
    {
        if (errorCallback_)
            errorCallback_();
    }
#ifdef __linux__
    if (revents_ & (POLLIN | POLLPRI | POLLRDHUP))
#else
    if (revents_ & (POLLIN | POLLPRI))
#endif
    {
        if (readCallback_)
            readCallback_();
    }
#ifdef _WIN32
    if ((revents_ & POLLOUT) && !(revents_ & POLLHUP))
#else
    if (revents_ & POLLOUT)
#endif
    {
        if (writeCallback_ && isWriting())
            writeCallback_();
    }
}

}
