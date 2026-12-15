#pragma once
#if defined(__linux__) && defined(ULTRANTOR_USE_IO_URING)

#include "../Poller.h"
#include <ultrantor/utils/NonCopyable.h>

#include <liburing.h>

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ultrantor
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
    void onChannelDestroyed(Channel *channel) override;
    bool isValid() const
    {
        return ringValid_;
    }
    bool supportsIoUringSend() const override
    {
        return supportsSend_;
    }
    bool supportsIoUringSendZc() const override
    {
        return supportsSendZc_;
    }
    bool supportsMultishotRecv() const override
    {
        return multishotRecvEnabled_;
    }
    IoUringSendStatus prepareIoUringSend(int fd,
                                         const void *data,
                                         std::size_t len,
                                         bool zeroCopy,
                                         SendCompletion completion) override;
    bool channelUsesMultishotRecv(Channel *channel) const override;
    std::size_t stagedRecvBytes(Channel *channel) const override;
    bool takeStagedRecv(Channel *channel,
                        char *dst,
                        std::size_t cap,
                        std::size_t *outLen) override;
    void disarmMultishotRecv(Channel *channel) override;
    bool takeMultishotEof(Channel *channel) override;

  private:
    static constexpr std::uintptr_t kTagMask = 0x7;
    static constexpr std::uintptr_t kTagChannel = 0;
    static constexpr std::uintptr_t kTagPollRemove = 1;
    static constexpr std::uintptr_t kTagTimeout = 2;
    static constexpr std::uintptr_t kTagMultishotRecv = 3;
    static constexpr std::uintptr_t kTagSend = 4;
    static constexpr std::uintptr_t kTagSendNotif = 5;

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
    struct PendingSendKey
    {
        int fd{-1};
        const void *data{nullptr};
        std::size_t len{0};
        bool operator==(const PendingSendKey &other) const
        {
            return fd == other.fd && data == other.data && len == other.len;
        }
    };
    struct PendingSendKeyHash
    {
        std::size_t operator()(const PendingSendKey &key) const noexcept
        {
            std::size_t h = std::hash<const void *>{}(key.data);
            const std::size_t lenHash = std::hash<std::size_t>{}(key.len);
            h ^= lenHash + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            const std::size_t fdHash =
                std::hash<int>{}(key.fd);
            h ^= fdHash + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };

    bool initRing();
    void probeFeatures();
    void tryRegisterRingFd();
    void teardownRingFd();
    bool trySetupBufRing();
    void teardownBufRing();
    bool armMultishotRecv(Channel *channel, int fd);
    bool cancelMultishotRecv(Channel *channel);
    void recycleBufRingBuffer(std::uint32_t flags);
    struct io_uring_sqe *getSqe();
    int submitPending();
    bool preparePollAdd(Channel *channel, int fd, int mask);
    bool preparePollRemove(Channel *channel);
    void queueRemoval(int fd, Channel *channel, int inflightEvents);
    void flushPendingRemovals();
    // Dirty-list driving: channels whose desiredEvents changed are
    // queued here by updateChannel() and processed once by the next
    // poll(), instead of scanning every channel on every poll.
    void markDirty(Channel *channel);
    void setInflightEvents(ChannelState &state, int events);
    void processDirtyChannel(Channel *channel, int fd);

    struct io_uring ring_{};
    bool ringValid_{false};
    std::vector<Channel *> dirtyChannels_;
    std::size_t inflightChannelCount_{0};
    std::uint64_t pollGeneration_{0};
    bool sqPending_{false};
    struct __kernel_timespec timeoutTs_{};
    bool timeoutPending_{false};
    std::unordered_map<int, ChannelState> channelsByFd_;
    std::unordered_map<Channel *, int> fdByChannel_;
    std::vector<PendingRemoval> pendingRemovals_;
    std::unordered_set<Channel *> removeAwaiting_;
    bool supportsSend_{false};
    bool supportsSendZc_{false};
    bool supportsRecv_{false};
    unsigned setupFlagsUsed_{0};
    bool ringFdRegistered_{false};
    bool multishotRecvEnabled_{false};
    bool bufRingRegistered_{false};
    static constexpr unsigned kBufRingEntries = 64;
    static constexpr std::size_t kBufRingBufferSize = 4096;
    static constexpr int kBufGroupId = 0;
    struct io_uring_buf_ring *bufRing_{nullptr};
    std::vector<unsigned char> bufRingStorage_;
    std::unordered_map<std::uint64_t, SendCompletion> pendingSends_;
    std::unordered_map<std::uint64_t, PendingSendKey> sendKeyById_;
    std::unordered_set<PendingSendKey, PendingSendKeyHash> pendingSendKeys_;
    std::uint64_t nextSendId_{1};
    std::unordered_map<Channel *, std::vector<char>> stagedByChannel_;
    std::unordered_set<Channel *> multishotArmed_;
    std::unordered_set<Channel *> multishotCancelAwaiting_;
    std::unordered_set<Channel *> multishotExcluded_;
    std::unordered_set<Channel *> multishotEofPending_;
    std::unordered_set<int> multishotDisabledFds_;
};

}

#endif
