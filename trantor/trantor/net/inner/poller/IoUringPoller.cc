#if defined(__linux__) && defined(TRANTOR_USE_IO_URING)
#include <trantor/utils/Logger.h>
#include "Channel.h"
#include "IoUringPoller.h"

#include <poll.h>
#include <cerrno>
#include <cstring>

namespace trantor
{
namespace
{
// Same index protocol as EpollPoller: Channel starts at -1.
const int kNew = -1;
const int kAdded = 1;
const int kDeleted = 2;
constexpr unsigned kInitialRingEntries = 1024;
constexpr unsigned kMinimumRingEntries = 64;
}  // namespace

IoUringPoller::IoUringPoller(EventLoop *loop) : Poller(loop)
{
    ringValid_ = initRing();
    if (ringValid_)
        tryRegisterBuffers();
}

IoUringPoller::~IoUringPoller()
{
    if (ringValid_)
    {
        if (registeredBuffers_)
            io_uring_unregister_buffers(&ring_);
        io_uring_queue_exit(&ring_);
        ringValid_ = false;
    }
}

bool IoUringPoller::initRing()
{
    unsigned entries = kInitialRingEntries;
    int lastRet = 0;
    for (;;)
    {
        struct io_uring_params params;
        std::memset(&params, 0, sizeof(params));
        params.flags = IORING_SETUP_COOP_TASKRUN;
        params.cq_entries = entries * 4;
        int ret = io_uring_queue_init_params(entries, &ring_, &params);
        if (ret == 0)
            return true;
        lastRet = ret;
        if (ret == -EINVAL)
        {
            // COOP_TASKRUN needs a newer kernel than the ring
            // itself; retry once without it at the same size.
            std::memset(&params, 0, sizeof(params));
            params.cq_entries = entries * 4;
            ret = io_uring_queue_init_params(entries, &ring_, &params);
            if (ret == 0)
                return true;
            lastRet = ret;
        }
        if (entries <= kMinimumRingEntries)
            break;
        entries /= 4;
    }
    LOG_ERROR << "IoUringPoller: io_uring_queue_init_params failed: "
              << std::strerror(-lastRet)
              << " (continuing with EpollPoller fallback expected)";
    return false;
}

bool IoUringPoller::tryRegisterBuffers()
{
    // Register a fixed buffer group for the ring lifetime. The
    // poll_add readiness path does not consume registered buffers
    // (poll ops never touch buffer groups), so nothing in the
    // current data path depends on this call; the group is
    // provisioned now so future multishot-recv / send-zc data
    // paths can consume buffer ids without a registration round
    // trip, and so unsupported kernels/limits are detected once
    // at ring creation instead of mid-flight. Failure is clean:
    // storage is dropped and the poller continues unregistered.
    registeredStorage_.assign(kRegisteredBufferCount *
                                  kRegisteredBufferSize,
                              0);
    registeredIovecs_.clear();
    registeredIovecs_.reserve(kRegisteredBufferCount);
    for (std::size_t i = 0; i < kRegisteredBufferCount; ++i)
    {
        struct iovec iov;
        iov.iov_base = registeredStorage_.data() +
                       i * kRegisteredBufferSize;
        iov.iov_len = kRegisteredBufferSize;
        registeredIovecs_.push_back(iov);
    }
    const int ret = io_uring_register_buffers(
        &ring_,
        registeredIovecs_.data(),
        static_cast<unsigned>(registeredIovecs_.size()));
    if (ret == 0)
    {
        registeredBuffers_ = true;
        registeredBufferCount_ = registeredIovecs_.size();
        return true;
    }
    registeredBuffers_ = false;
    registeredBufferCount_ = 0;
    registeredStorage_.clear();
    registeredStorage_.shrink_to_fit();
    registeredIovecs_.clear();
    LOG_WARN << "IoUringPoller: io_uring_register_buffers failed: "
             << (ret < 0 ? std::strerror(-ret) : "unknown error")
             << " (continuing without registered buffers)";
    return false;
}

void IoUringPoller::resetAfterFork()
{
    // The inherited ring fd shares kernel state with the parent,
    // so drop it and create a fresh ring.  The registration maps
    // survive; inflight requests do not, so clearing them makes
    // the next poll() re-arm every wanted channel.
    if (ringValid_)
    {
        if (registeredBuffers_)
            io_uring_unregister_buffers(&ring_);
        io_uring_queue_exit(&ring_);
        ringValid_ = false;
        registeredBuffers_ = false;
    }
    timeoutPending_ = false;
    removeAwaiting_.clear();
    pendingRemovals_.clear();
    for (auto &entry : channelsByFd_)
        entry.second.inflightEvents = 0;
    if (initRing())
        tryRegisterBuffers();
}

struct io_uring_sqe *IoUringPoller::getSqe()
{
    struct io_uring_sqe *sqe = io_uring_get_sqe(&ring_);
    if (sqe != nullptr)
        return sqe;
    // SQ ring is full: flush what is queued and retry once.
    // This is the only path that submits before the single
    // submit at the end of poll().
    submitPending();
    sqe = io_uring_get_sqe(&ring_);
    if (sqe == nullptr)
    {
        LOG_ERROR << "IoUringPoller: io_uring_get_sqe failed";
    }
    return sqe;
}

int IoUringPoller::submitPending()
{
    const int ret = io_uring_submit(&ring_);
    if (ret < 0)
    {
        LOG_ERROR << "IoUringPoller: io_uring_submit failed: "
                  << std::strerror(-ret);
    }
    return ret;
}

bool IoUringPoller::preparePollAdd(Channel *channel, int fd, int mask)
{
    struct io_uring_sqe *sqe = getSqe();
    if (sqe == nullptr)
        return false;
    io_uring_prep_poll_add(sqe, fd, static_cast<unsigned>(mask));
    sqe->user_data = encodeUserData(channel, kTagChannel);
    return true;
}

bool IoUringPoller::preparePollRemove(Channel *channel)
{
    struct io_uring_sqe *sqe = getSqe();
    if (sqe == nullptr)
        return false;
    // The argument identifies the poll_add request by the exact
    // user_data it was submitted with; the SQE own user_data
    // carries the poll_remove tag back in its completion.
    io_uring_prep_poll_remove(sqe, encodeUserData(channel, kTagChannel));
    sqe->user_data = encodeUserData(channel, kTagPollRemove);
    return true;
}

void IoUringPoller::queueRemoval(int fd, Channel *channel, int inflightEvents)
{
    if (inflightEvents == 0 || channel == nullptr)
        return;
    for (const auto &pending : pendingRemovals_)
    {
        if (pending.fd == fd && pending.channel == channel)
            return;
    }
    pendingRemovals_.push_back(PendingRemoval{fd, channel, inflightEvents});
}

void IoUringPoller::flushPendingRemovals()
{
    if (pendingRemovals_.empty())
        return;
    std::vector<PendingRemoval> pending;
    pending.swap(pendingRemovals_);
    for (const auto &rec : pending)
    {
        Channel *channel = rec.channel;
        if (channel == nullptr || removeAwaiting_.count(channel) != 0)
            continue;
        auto it = channelsByFd_.find(rec.fd);
        const bool sameChannel =
            it != channelsByFd_.end() && it->second.channel == channel;
        if (sameChannel && it->second.inflightEvents == rec.inflightEvents &&
            it->second.desiredEvents == rec.inflightEvents)
        {
            // Disabled and re-enabled with the same mask between
            // two polls: the kernel request never stopped being
            // exactly what the channel wants, so keep it.
            continue;
        }
        if (!preparePollRemove(channel))
        {
            // Retry on the next poll() instead of dropping the
            // state: inflightEvents stays set, so poll() will
            // not submit a duplicate poll_add meanwhile.
            pendingRemovals_.push_back(rec);
            continue;
        }
        removeAwaiting_.insert(channel);
        if (sameChannel)
            it->second.inflightEvents = 0;
    }
}

void IoUringPoller::updateChannel(Channel *channel)
{
    assertInLoopThread();
    assert(channel->fd() >= 0);

    const int fd = channel->fd();
    const int index = channel->index();
    if (index == kNew || index == kDeleted)
    {
        auto it = channelsByFd_.find(fd);
        if (it == channelsByFd_.end())
        {
            channelsByFd_.emplace(fd, ChannelState{channel,
                                                    channel->events(), 0});
        }
        else if (it->second.channel == channel)
        {
            // Re-adding a previously disabled channel: keep any
            // still-inflight poll record for it, the desire mask
            // is refreshed and poll() reconciles the difference.
            it->second.desiredEvents = channel->events();
        }
        else
        {
            // fd reused by a new channel while the old state was
            // still present: retire the old inflight poll by its
            // own user_data and start the new channel fresh.
            if (it->second.inflightEvents != 0)
            {
                queueRemoval(fd,
                             it->second.channel,
                             it->second.inflightEvents);
            }
            it->second = ChannelState{channel, channel->events(), 0};
        }
        fdByChannel_[channel] = fd;
        channel->setIndex(kAdded);
        return;
    }
    assert(index == kAdded);
    auto it = channelsByFd_.find(fd);
    assert(it != channelsByFd_.end() && it->second.channel == channel);
    if (it == channelsByFd_.end())
        return;
    if (channel->isNoneEvent())
    {
        it->second.desiredEvents = 0;
        if (it->second.inflightEvents != 0)
        {
            queueRemoval(fd, channel, it->second.inflightEvents);
        }
        channel->setIndex(kDeleted);
    }
    else
    {
        it->second.desiredEvents = channel->events();
    }
}

void IoUringPoller::removeChannel(Channel *channel, bool fdClosed)
{
    // poll_remove identifies its target by user_data, not by fd,
    // so it stays correct when the fd is already closed and when
    // the fd number has been reused for another channel.
    (void)fdClosed;
    assertInLoopThread();
    assert(channel->isNoneEvent());
    const int index = channel->index();
    assert(index == kAdded || index == kDeleted);
    (void)index;
    const int fd = channel->fd();
    auto it = channelsByFd_.find(fd);
    if (it != channelsByFd_.end() && it->second.channel == channel)
    {
        if (it->second.inflightEvents != 0)
        {
            queueRemoval(fd, channel, it->second.inflightEvents);
        }
        channelsByFd_.erase(it);
    }
    fdByChannel_.erase(channel);
    channel->setIndex(kNew);
}

void IoUringPoller::poll(int timeoutMs, ChannelList *activeChannels)
{
    if (!ringValid_)
    {
        LOG_ERROR << "IoUringPoller::poll() on an invalid ring";
        if (timeoutMs != 0)
            ::poll(nullptr, 0, timeoutMs);
        return;
    }

    // Removals queued by updateChannel()/removeChannel() since
    // the last round go first, in the same submission batch.
    flushPendingRemovals();

    // Prepare phase: arm every channel whose wanted mask is not
    // already inflight.  Nothing is submitted yet unless the SQ
    // ring fills up (see getSqe()).
    for (auto &entry : channelsByFd_)
    {
        const int fd = entry.first;
        ChannelState &state = entry.second;
        if (state.desiredEvents == 0)
        {
            if (state.inflightEvents != 0 &&
                removeAwaiting_.count(state.channel) == 0 &&
                preparePollRemove(state.channel))
            {
                removeAwaiting_.insert(state.channel);
                state.inflightEvents = 0;
            }
            continue;
        }
        if (state.inflightEvents == state.desiredEvents)
            continue;
        if (state.inflightEvents != 0)
        {
            // Mask changed while the old poll is still pending.
            // Remove it now and defer the new poll_add until its
            // completion is drained (see removeAwaiting_).
            if (removeAwaiting_.count(state.channel) == 0 &&
                preparePollRemove(state.channel))
            {
                removeAwaiting_.insert(state.channel);
                state.inflightEvents = 0;
            }
            continue;
        }
        if (removeAwaiting_.count(state.channel) != 0)
            continue;
        if (preparePollAdd(state.channel, fd, state.desiredEvents))
            state.inflightEvents = state.desiredEvents;
    }

    // Timeout as its own unlinked SQE, armed once and reused
    // across rounds until its completion is drained.  Linking it
    // to the poll_adds would sequence it behind them instead of
    // bounding the wait, so it stays independent; a channel
    // completion arriving first simply leaves it pending for
    // the next wait, bounded by its original deadline.
    if (timeoutMs >= 0 && !timeoutPending_)
    {
        struct io_uring_sqe *sqe = getSqe();
        if (sqe != nullptr)
        {
            timeoutTs_.tv_sec = timeoutMs / 1000;
            timeoutTs_.tv_nsec = (timeoutMs % 1000) * 1000000;
            io_uring_prep_timeout(sqe, &timeoutTs_, 0, 0);
            sqe->user_data = encodeUserData(nullptr, kTagTimeout);
            timeoutPending_ = true;
        }
    }

    // The one submission for this round.
    submitPending();

    bool anyPending = timeoutPending_ || !removeAwaiting_.empty();
    if (!anyPending)
    {
        for (const auto &entry : channelsByFd_)
        {
            if (entry.second.inflightEvents != 0)
            {
                anyPending = true;
                break;
            }
        }
    }
    if (!anyPending)
    {
        // No kernel request could wake the wait below.  Sleep
        // out the requested timeout instead of blocking in
        // io_uring_wait_cqe() forever; the eventfd wakeup
        // channel is a registered channel like any other, so
        // this only happens with no armed channel at all or
        // after a submission failure.
        if (timeoutMs != 0)
            ::poll(nullptr, 0, timeoutMs);
        return;
    }

    struct io_uring_cqe *cqe = nullptr;
    const int ret = io_uring_wait_cqe(&ring_, &cqe);
    if (ret < 0)
    {
        if (ret != -EINTR)
        {
            LOG_ERROR << "IoUringPoller: io_uring_wait_cqe failed: "
                      << std::strerror(-ret);
        }
        return;
    }

    if (activeChannels->capacity() < channelsByFd_.size())
        activeChannels->reserve(channelsByFd_.size());

    std::unordered_set<Channel *> delivered;
    for (;;)
    {
        struct io_uring_cqe *cur = nullptr;
        if (io_uring_peek_cqe(&ring_, &cur) != 0 || cur == nullptr)
            break;
        // Copy the fields we need, then consume the entry:
        // peek+seen stays correct across liburing versions,
        // unlike the for_each_cqe head accounting which changed.
        const std::uintptr_t userData =
            static_cast<std::uintptr_t>(cur->user_data);
        const int res = cur->res;
        io_uring_cqe_seen(&ring_, cur);

        const std::uintptr_t tag = userData & kTagMask;
        if (tag == kTagTimeout)
        {
            timeoutPending_ = false;
            continue;
        }
        Channel *channel = decodeChannel(userData);
        if (tag == kTagPollRemove)
        {
            removeAwaiting_.erase(channel);
            if (res < 0 && res != -ENOENT && res != -EALREADY)
            {
                LOG_TRACE << "IoUringPoller: poll_remove failed: "
                          << std::strerror(-res);
            }
            continue;
        }
        if (tag != kTagChannel)
        {
            LOG_ERROR << "IoUringPoller: unknown CQE tag " << tag;
            continue;
        }

        // The channel pointer from user_data is used by value
        // only until both registries confirm it is still the
        // registered channel for its fd; the dereferences below
        // happen solely behind that check.
        auto fdIt = fdByChannel_.find(channel);
        if (fdIt == fdByChannel_.end())
            continue;
        auto stateIt = channelsByFd_.find(fdIt->second);
        if (stateIt == channelsByFd_.end() ||
            stateIt->second.channel != channel)
        {
            continue;
        }
        ChannelState &state = stateIt->second;
        state.inflightEvents = 0;  // single-shot request consumed
        if (res < 0)
        {
            if (res != -ECANCELED)
            {
                LOG_ERROR << "IoUringPoller: poll_add fd = "
                          << fdIt->second << " failed: "
                          << std::strerror(-res);
            }
            continue;
        }
        constexpr int kAlwaysReported = POLLERR | POLLHUP | POLLNVAL;
        const int revents = res & (state.desiredEvents | kAlwaysReported);
        if (revents == 0)
            continue;
        if (delivered.count(channel) != 0)
        {
            channel->setRevents(channel->revents() | revents);
            continue;
        }
        delivered.insert(channel);
        channel->setRevents(revents);
        activeChannels->push_back(channel);
    }
}
}  // namespace trantor

#endif  // defined(__linux__) && defined(TRANTOR_USE_IO_URING)
