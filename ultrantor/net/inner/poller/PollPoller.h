#pragma once
#if !defined(_WIN32)

#include "../Poller.h"
#include <ultrantor/utils/NonCopyable.h>

#include <poll.h>

#include <unordered_map>
#include <vector>

namespace ultrantor
{
class Channel;
class PollPoller : public Poller
{
  public:
    explicit PollPoller(EventLoop *loop);
    ~PollPoller() override;
    void poll(int timeoutMs, ChannelList *activeChannels) override;
    void updateChannel(Channel *channel) override;
    void removeChannel(Channel *channel, bool fdClosed) override;
    void resetAfterFork() override;

  private:
    struct ChannelState
    {
        Channel *channel{nullptr};
        int events{0};
    };

    std::unordered_map<int, ChannelState> channels_;
    std::vector<struct pollfd> pollfds_;

    void fillActiveChannels(int numEvents, ChannelList *activeChannels) const;
};

}

#endif
