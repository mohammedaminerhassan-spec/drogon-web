#pragma once
#if defined(__linux__) && defined(TRANTOR_USE_IO_URING)

#include "../Poller.h"
#include <trantor/utils/NonCopyable.h>

#include <liburing.h>

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace trantor
{
class Channel;
class IoUringPoller : public Poller
{
  public:
    explicit IoUringPoller(EventLoop *loop);
    ~IoUringPoller() override;
    void poll(int timeoutMs, ChannelList *activeChannels) override;
    void updateChannel(Channel *channel) override;
    void removeChannel(Channel *channel, bool fdClosed) override;
    void resetAfterFork() override;
    bool isValid() const
    {
        return ringValid_;
    }
    std::size_t registeredBufferCount() const
    {
        return registeredBufferCount_;
    }
    bool hasRegisteredBuffers() const
    {
        return registeredBuffers_;
    }

  private:
    static constexpr std::uintptr_t kTagMask = 0x3;
    static constexpr std::uintptr_t kTagChannel = 0;
    static constexpr std::uintptr_t kTagPollRemove = 1;
    static constexpr std::uintptr_t kTagTimeout = 2;

    static std::uintptr_t encodeUserData(Channel *channel,
                                         std::uintptr_t tag)
    {
        return (reinterpret_cast<std::uintptr_t>(channel) &
                ~kTagMask) |
               tag;
    }
    static Channel *decodeChannel(std::uintptr_t userData)
    {
        return reinterpret_cast<Channel *>(userData & ~kTagMask);
    }

    struct ChannelState
    {
        Channel *channel{nullptr};
        int desiredEvents{0};
        int inflightEvents{0};
    };
    struct PendingRemoval
    {
        int fd{-1};
        Channel *channel{nullptr};
        int inflightEvents{0};
    };

    bool initRing();
    bool tryRegisterBuffers();
    struct io_uring_sqe *getSqe();
    int submitPending();
    bool preparePollAdd(Channel *channel, int fd, int mask);
    bool preparePollRemove(Channel *channel);
    void queueRemoval(int fd, Channel *channel, int inflightEvents);
    void flushPendingRemovals();

    struct io_uring ring_{};
    bool ringValid_{false};
    bool registeredBuffers_{false};
    static constexpr std::size_t kRegisteredBufferCount = 16;
    static constexpr std::size_t kRegisteredBufferSize = 4096;
    std::vector<unsigned char> registeredStorage_;
    std::vector<struct iovec> registeredIovecs_;
    std::size_t registeredBufferCount_{0};
    struct __kernel_timespec timeoutTs_{};
    bool timeoutPending_{false};
    std::unordered_map<int, ChannelState> channelsByFd_;
    std::unordered_map<Channel *, int> fdByChannel_;
    std::vector<PendingRemoval> pendingRemovals_;
    std::unordered_set<Channel *> removeAwaiting_;
};

}

#endif
