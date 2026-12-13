#pragma once

// This header is intentionally empty unless the build opted in to
// io_uring: the build adds IoUringPoller.cc to the trantor
// sources only when DROGON_USE_IO_URING is on, which also defines
// TRANTOR_USE_IO_URING=1 and links liburing.  Without that macro
// (all Windows builds, and Linux builds without liburing) nothing
// in this file is visible and <liburing.h> is never included, so
// the header stays parseable everywhere.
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

// io_uring based Poller with the same contract as EpollPoller:
// level-triggered readiness re-checked on every poll() round,
// Channel::events() bits (POLLIN|POLLPRI, POLLOUT) as the poll
// mask, and revents stored back into the Channel through its
// friend access before the Channel is queued as active.
//
// Poll requests are single-shot (IORING_OP_POLL_ADD): a request
// completes once and is re-armed by the next poll() call while
// the channel still wants events, which matches the level
// triggered epoll behaviour used here (no EPOLLET is added by
// EpollPoller either).
//
// user_data encoding (SQE -> CQE round trip, kernel untouched):
//   bits  0..1  tag: 0 = poll_add completion for a channel
//                     1 = poll_remove completion for a channel
//                     2 = timeout completion (channel bits zero)
//                     3 = unused
//   bits  2..   Channel* with its low two bits cleared.  Channel
//               objects hold std::function members, so their
//               alignment is at least 8 and the low bits are
//               always zero in a real pointer.
// The tag is masked off again before the pointer is used, and a
// decoded channel pointer is only ever compared by value or
// looked up in the registry maps by value; it is dereferenced
// only after the registry confirms that exact pointer is still
// the registered channel for its fd.  That keeps a completion
// that races channel destruction or fd reuse harmless.
class IoUringPoller : public Poller
{
  public:
    explicit IoUringPoller(EventLoop *loop);
    ~IoUringPoller() override;
    void poll(int timeoutMs, ChannelList *activeChannels) override;
    void updateChannel(Channel *channel) override;
    void removeChannel(Channel *channel, bool fdClosed) override;
    void resetAfterFork() override;
    // False when no ring could be created.  Poller::newPoller()
    // checks this and falls back to EpollPoller, which is safe
    // because no channel can be registered before the poller
    // exists.
    bool isValid() const
    {
        return ringValid_;
    }
    // Number of buffers successfully registered with
    // IORING_REGISTER_BUFFERS for this ring (0 when registration
    // failed or was not attempted). Registered buffers are
    // provisioned for future multishot-recv/send-zc data paths;
    // the poll_add readiness path itself does not consume them.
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
        int desiredEvents{0};   // last mask from updateChannel()
        int inflightEvents{0};  // mask of the pending poll_add, 0 if none
    };
    struct PendingRemoval
    {
        int fd{-1};
        Channel *channel{nullptr};  // carried by value only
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
    // Fixed buffer group registered for the ring lifetime:
    // kRegisteredBufferCount buffers of kRegisteredBufferSize
    // bytes in one flat allocation, described by registeredIovecs_.
    // Kept alive until ring destruction (or re-registration after
    // fork); registration failure leaves both empty and the poller
    // fully functional via poll_add.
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
    // Channel pointers (by value) whose poll_remove SQE was
    // submitted but whose completion is not drained yet.  A new
    // poll_add for the same channel is deferred until then so a
    // late poll_remove can never match the fresh request, which
    // shares the same user_data encoding.
    std::unordered_set<Channel *> removeAwaiting_;
};

}  // namespace trantor

#endif  // defined(__linux__) && defined(TRANTOR_USE_IO_URING)
