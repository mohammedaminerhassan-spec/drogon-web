#pragma once
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)

#include "../Poller.h"
#include <ultrantor/utils/NonCopyable.h>

#include <sys/event.h>
#include <sys/types.h>

#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ultrantor
{
class Channel;
class KqueuePoller : public Poller
{
  public:
    explicit KqueuePoller(EventLoop *loop);
    ~KqueuePoller() override;
    void poll(int timeoutMs, ChannelList *activeChannels) override;
    void updateChannel(Channel *channel) override;
    void removeChannel(Channel *channel, bool fdClosed) override;
    void resetAfterFork() override;
    // Registry-only cleanup (see Poller::onChannelDestroyed): drops
    // the live-channel entry so a kevent still carrying the dying
    // channel's udata is rejected by pointer value before any
    // dereference. No kevent() call and no loop-thread access: the
    // fd filter dies with the fd (or at the next EV_DELETE).
    void onChannelDestroyed(Channel *channel) override;
    bool isValid() const
    {
        return valid_;
    }

  private:
    static const int kInitEventListSize = 16;
    static constexpr size_t kMaxEventListSize = 4096;

    struct ChannelState
    {
        Channel *channel{nullptr};
        int registeredEvents{0};
    };

    int kq_{-1};
    bool valid_{false};
    std::vector<struct kevent> events_;
    std::unordered_map<int, ChannelState> channels_;
    // Pointer-value registry of live channels. A kevent's udata can
    // outlive its Channel (destruction without a prior removeChannel
    // leaves the kernel filter registered), so fillActiveChannels
    // validates udata against this set BEFORE dereferencing it.
    std::unordered_set<Channel *> liveChannels_;
    bool applyFilters(Channel *channel,
                      bool wantRead,
                      bool wantWrite,
                      ChannelState &state);
    void fillActiveChannels(int numEvents, ChannelList *activeChannels) const;
};

}

#endif
