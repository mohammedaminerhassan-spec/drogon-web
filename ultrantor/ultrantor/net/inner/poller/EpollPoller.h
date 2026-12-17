#pragma once

#include "../Poller.h"
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/EventLoop.h>

#if defined __linux__ || defined _WIN32
#include <memory>
#include <map>
using EventList = std::vector<struct epoll_event>;
#endif
namespace ultrantor
{
class Channel;

class EpollPoller : public Poller
{
  public:
    explicit EpollPoller(EventLoop *loop);
    virtual ~EpollPoller();
    virtual void poll(int timeoutMs, ChannelList *activeChannels) override;
    virtual void updateChannel(Channel *channel) override;
    virtual void removeChannel(Channel *channel, bool fdClosed) override;
#if defined __linux__ || defined _WIN32
    void resetAfterFork() override;
    void onChannelDestroyed(Channel *channel) override;
#endif
#ifdef _WIN32
    virtual void postEvent(uint64_t event) override;
    virtual void setEventCallback(const EventCallback &cb) override
    {
        eventCallback_ = cb;
    }
#endif

  private:
#if defined __linux__ || defined _WIN32
    static const int kInitEventListSize = 256;
    static constexpr size_t kMaxEventListSize = 4096;
#ifdef _WIN32
    void *epollfd_;
    EventCallback eventCallback_{[](uint64_t event) {}};
#else
    int epollfd_;
#endif
    EventList events_;
    // Intrusive registry of channels known to this poller, so
    // resetAfterFork() can re-register them on a fresh epoll fd
    // (an inherited epoll instance is shared with the parent).
    Channel *registeredHead_{nullptr};
    void linkChannel(Channel *channel);
    void unlinkChannel(Channel *channel);
    void update(int operation, Channel *channel);
#ifndef NDEBUG
    using ChannelMap = std::map<int, Channel *>;
    ChannelMap channels_;
#endif
    void fillActiveChannels(int numEvents, ChannelList *activeChannels) const;
#endif
};
}
