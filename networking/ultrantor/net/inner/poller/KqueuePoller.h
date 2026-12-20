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
    void flush() override;
    void updateChannel(Channel *channel) override;
    void removeChannel(Channel *channel, bool fdClosed) override;
    void resetAfterFork() override;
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
    std::unordered_set<Channel *> liveChannels_;
    std::vector<Channel *> dirtyChannels_;
    // O(1) dedup of channels already delivered in the current poll batch
    // (mutable: fillActiveChannels is const but clears/refills per call).
    mutable std::unordered_set<Channel *> batchSeen_;
    bool applyFilters(Channel *channel,
                      bool wantRead,
                      bool wantWrite,
                      ChannelState &state);
    void fillActiveChannels(int numEvents, ChannelList *activeChannels) const;
    void markDirty(Channel *channel);
    void clearDirty(Channel *channel);
};

}

#endif
