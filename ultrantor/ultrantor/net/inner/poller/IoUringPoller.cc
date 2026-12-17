#if defined(__linux__) && defined(ULTRANTOR_USE_IO_URING)
#include <ultrantor/utils/Logger.h>
#include "Channel.h"
#include "IoUringPoller.h"

#include <poll.h>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace ultrantor
{
namespace
{
const int kNew = -1;
const int kAdded = 1;
const int kDeleted = 2;
constexpr unsigned kInitialRingEntries = 1024;
constexpr unsigned kMinimumRingEntries = 64;

bool envFlagEnabled(const char *name)
{
    const char *value = std::getenv(name);
    if (value == nullptr)
        return false;
    return std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 ||
           std::strcmp(value, "TRUE") == 0 || std::strcmp(value, "on") == 0 ||
           std::strcmp(value, "ON") == 0 || std::strcmp(value, "yes") == 0 ||
           std::strcmp(value, "YES") == 0;
}
bool multishotRecvEnvEnabled()
{
    return envFlagEnabled("ULTRANTOR_IO_URING_RECV_MULTISHOT");
}
bool sqPollEnvEnabled()
{
    return envFlagEnabled("ULTRANTOR_IO_URING_SQPOLL");
}
bool singleIssuerEnvEnabled()
{
    return envFlagEnabled("ULTRANTOR_IO_URING_SINGLE_ISSUER");
}
bool registerRingFdsEnvEnabled()
{
    return envFlagEnabled("ULTRANTOR_IO_URING_REGISTER_RING_FDS");
}
}

IoUringPoller::IoUringPoller(EventLoop *loop) : Poller(loop)
{
    ringValid_ = initRing();
    if (ringValid_)
    {
        probeFeatures();
        tryRegisterRingFd();
        if (multishotRecvEnvEnabled() && supportsRecv_)
        {
            if (trySetupBufRing())
                multishotRecvEnabled_ = true;
        }
    }
}

IoUringPoller::~IoUringPoller()
{
    if (ringValid_)
    {
        teardownBufRing();
        teardownRingFd();
        io_uring_queue_exit(&ring_);
        ringValid_ = false;
    }
    pendingSends_.clear();
    pendingSendResults_.clear();
    sendKeyById_.clear();
    pendingSendKeys_.clear();
}

bool IoUringPoller::initRing()
{
    unsigned flagAttempts[4];
    std::size_t attemptCount = 0;
#if defined(IORING_SETUP_SQPOLL) && defined(IORING_SETUP_SINGLE_ISSUER)
    if (sqPollEnvEnabled())
    {
        flagAttempts[attemptCount++] = IORING_SETUP_COOP_TASKRUN |
                                       IORING_SETUP_SQPOLL |
                                       IORING_SETUP_SINGLE_ISSUER;
    }
#endif
#if defined(IORING_SETUP_SINGLE_ISSUER)
    if (singleIssuerEnvEnabled())
    {
        flagAttempts[attemptCount++] = IORING_SETUP_COOP_TASKRUN |
                                       IORING_SETUP_SINGLE_ISSUER;
    }
#endif
    flagAttempts[attemptCount++] = IORING_SETUP_COOP_TASKRUN;
    flagAttempts[attemptCount++] = 0;

    int lastRet = 0;
    for (std::size_t attempt = 0; attempt < attemptCount; ++attempt)
    {
        unsigned entries = kInitialRingEntries;
        for (;;)
        {
            struct io_uring_params params;
            std::memset(&params, 0, sizeof(params));
            params.flags = flagAttempts[attempt];
            params.cq_entries = entries * 4;
            const int ret =
                io_uring_queue_init_params(entries, &ring_, &params);
            if (ret == 0)
            {
                setupFlagsUsed_ = flagAttempts[attempt];
                return true;
            }
            lastRet = ret;
            if (entries <= kMinimumRingEntries)
                break;
            entries /= 4;
        }
    }
    LOG_ERROR << "IoUringPoller: io_uring_queue_init_params failed: "
              << std::strerror(-lastRet)
              << " (continuing with EpollPoller fallback expected)";
    return false;
}

void IoUringPoller::probeFeatures()
{
    supportsSend_ = false;
    supportsSendZc_ = false;
    supportsRecv_ = false;
    struct io_uring_probe *probe = io_uring_get_probe_ring(&ring_);
    if (probe == nullptr)
    {
        LOG_WARN << "IoUringPoller: io_uring probe unavailable "
                    "(completion features disabled)";
        return;
    }
    supportsSend_ = io_uring_opcode_supported(probe, IORING_OP_SEND) != 0;
    supportsSendZc_ =
        io_uring_opcode_supported(probe, IORING_OP_SEND_ZC) != 0;
    supportsRecv_ = io_uring_opcode_supported(probe, IORING_OP_RECV) != 0;
    io_uring_free_probe(probe);
    LOG_TRACE << "IoUringPoller: send=" << supportsSend_
              << " send_zc=" << supportsSendZc_ << " recv=" << supportsRecv_
              << " setup_flags=" << setupFlagsUsed_;
}

void IoUringPoller::tryRegisterRingFd()
{
    ringFdRegistered_ = false;
    if (!registerRingFdsEnvEnabled())
        return;
    const int ret = io_uring_register_ring_fd(&ring_);
    if (ret < 0)
    {
        LOG_WARN << "IoUringPoller: io_uring_register_ring_fd failed: "
                 << std::strerror(-ret)
                 << " (continuing without a registered ring fd)";
        return;
    }
    ringFdRegistered_ = true;
}

void IoUringPoller::teardownRingFd()
{
    if (!ringFdRegistered_)
        return;
    ringFdRegistered_ = false;
    const int unreg = io_uring_unregister_ring_fd(&ring_);
    if (unreg < 0)
        LOG_TRACE << "IoUringPoller: io_uring_unregister_ring_fd failed: "
                  << std::strerror(-unreg);
    const int closeRet = io_uring_close_ring_fd(&ring_);
    if (closeRet < 0)
        LOG_TRACE << "IoUringPoller: io_uring_close_ring_fd failed: "
                  << std::strerror(-closeRet);
}

bool IoUringPoller::trySetupBufRing()
{
    teardownBufRing();
#if defined(IORING_RECV_MULTISHOT) && defined(IOSQE_BUFFER_SELECT)
    int ret = 0;
    bufRing_ = io_uring_setup_buf_ring(&ring_,
                                       kBufRingEntries,
                                       kBufGroupId,
                                       0,
                                       &ret);
    if (bufRing_ == nullptr || ret < 0)
    {
        LOG_WARN << "IoUringPoller: io_uring_setup_buf_ring failed: "
                 << (ret < 0 ? std::strerror(-ret) : "unknown error")
                 << " (multishot recv disabled)";
        bufRing_ = nullptr;
        multishotRecvEnabled_ = false;
        bufRingRegistered_ = false;
        return false;
    }
    bufRingStorage_.assign(static_cast<std::size_t>(kBufRingEntries) *
                               kBufRingBufferSize,
                           0);
    io_uring_buf_ring_init(bufRing_);
    const int mask = io_uring_buf_ring_mask(kBufRingEntries);
    for (unsigned i = 0; i < kBufRingEntries; ++i)
    {
        io_uring_buf_ring_add(
            bufRing_,
            bufRingStorage_.data() +
                static_cast<std::size_t>(i) * kBufRingBufferSize,
            static_cast<unsigned>(kBufRingBufferSize),
            static_cast<unsigned short>(i),
            mask,
            static_cast<int>(i));
    }
    io_uring_buf_ring_advance(bufRing_, static_cast<int>(kBufRingEntries));
    bufRingRegistered_ = true;
    return true;
#else
    LOG_WARN << "IoUringPoller: multishot recv buffer-select unsupported "
                "by headers (multishot recv disabled)";
    multishotRecvEnabled_ = false;
    return false;
#endif
}

void IoUringPoller::teardownBufRing()
{
    if (bufRing_ != nullptr)
    {
        io_uring_free_buf_ring(&ring_,
                               bufRing_,
                               kBufRingEntries,
                               kBufGroupId);
        bufRing_ = nullptr;
    }
    bufRingRegistered_ = false;
    bufRingStorage_.clear();
    bufRingStorage_.shrink_to_fit();
}

void IoUringPoller::recycleBufRingBuffer(std::uint32_t flags)
{
#if defined(IORING_CQE_F_BUFFER)
    if (bufRing_ == nullptr || (flags & IORING_CQE_F_BUFFER) == 0)
        return;
    const unsigned bit = static_cast<unsigned>(flags >> 16);
    if (bit >= kBufRingEntries)
        return;
    const int mask = io_uring_buf_ring_mask(kBufRingEntries);
    io_uring_buf_ring_add(
        bufRing_,
        bufRingStorage_.data() +
            static_cast<std::size_t>(bit) * kBufRingBufferSize,
        static_cast<unsigned>(kBufRingBufferSize),
        static_cast<unsigned short>(bit),
        mask,
        0);
    io_uring_buf_ring_advance(bufRing_, 1);
#else
    (void)flags;
#endif
}

bool IoUringPoller::armMultishotRecv(Channel *channel, int fd)
{
#if defined(IORING_RECV_MULTISHOT) && defined(IOSQE_BUFFER_SELECT)
    if (!bufRingRegistered_ || channel == nullptr ||
        multishotDisabledFds_.count(fd) != 0 ||
        multishotExcluded_.count(channel) != 0 ||
        multishotArmed_.count(channel) != 0)
        return false;
    struct io_uring_sqe *sqe = getSqe();
    if (sqe == nullptr)
        return false;
    io_uring_prep_recv_multishot(sqe, fd, nullptr, 0, 0);
    sqe->flags |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = static_cast<__u16>(kBufGroupId);
    sqe->user_data = encodeUserData(channel, kTagMultishotRecv);
    multishotArmed_.insert(channel);
    return true;
#else
    (void)channel;
    (void)fd;
    return false;
#endif
}

bool IoUringPoller::cancelMultishotRecv(Channel *channel)
{
    if (channel == nullptr || multishotArmed_.count(channel) == 0)
        return false;
    struct io_uring_sqe *sqe = getSqe();
    if (sqe == nullptr)
        return false;
    io_uring_prep_cancel(
        sqe,
        reinterpret_cast<void *>(
            encodeUserData(channel, kTagMultishotRecv)),
        0);
    sqe->user_data = encodeUserData(channel, kTagPollRemove);
    multishotArmed_.erase(channel);
    multishotCancelAwaiting_.insert(channel);
    return true;
}

IoUringPoller::IoUringSendStatus IoUringPoller::prepareIoUringSend(
    int fd,
    const void *data,
    std::size_t len,
    bool zeroCopy,
    SendCompletion completion)
{
    if (!ringValid_)
        return IoUringSendStatus::kUnavailable;
    if (fd < 0 || data == nullptr || len == 0)
        return IoUringSendStatus::kInvalidArgument;
    if (zeroCopy)
    {
        if (!supportsSendZc_)
            return IoUringSendStatus::kUnsupported;
    }
    else if (!supportsSend_)
    {
        return IoUringSendStatus::kUnsupported;
    }
    const PendingSendKey key{fd, data, len};
    if (pendingSendKeys_.count(key) != 0)
        return IoUringSendStatus::kDuplicatePending;
    const std::uint64_t id = nextSendId_;
    if (pendingSends_.count(id) != 0)
        return IoUringSendStatus::kDuplicatePending;
    struct io_uring_sqe *sqe = getSqe();
    if (sqe == nullptr)
        return IoUringSendStatus::kUnavailable;
    ++nextSendId_;
    if (zeroCopy)
        io_uring_prep_send_zc(sqe, fd, data, len, 0, 0);
    else
        io_uring_prep_send(sqe, fd, data, len, 0);
    sqe->user_data = (id << 3) | kTagSend;
    pendingSends_.emplace(id, std::move(completion));
    sendKeyById_.emplace(id, key);
    pendingSendKeys_.insert(key);
    return IoUringSendStatus::kSubmitted;
}

bool IoUringPoller::channelUsesMultishotRecv(Channel *channel) const
{
    if (channel == nullptr)
        return false;
    if (multishotArmed_.count(channel) != 0 ||
        multishotEofPending_.count(channel) != 0)
        return true;
    const auto it = stagedByChannel_.find(channel);
    return it != stagedByChannel_.end() && !it->second.empty();
}

std::size_t IoUringPoller::stagedRecvBytes(Channel *channel) const
{
    if (channel == nullptr)
        return 0;
    const auto it = stagedByChannel_.find(channel);
    return it == stagedByChannel_.end() ? 0 : it->second.size();
}

bool IoUringPoller::takeStagedRecv(Channel *channel,
                                   char *dst,
                                   std::size_t cap,
                                   std::size_t *outLen)
{
    if (outLen != nullptr)
        *outLen = 0;
    if (channel == nullptr || dst == nullptr || cap == 0)
        return false;
    auto it = stagedByChannel_.find(channel);
    if (it == stagedByChannel_.end() || it->second.empty())
        return false;
    const std::size_t take = (std::min)(cap, it->second.size());
    std::memcpy(dst, it->second.data(), take);
    it->second.erase(it->second.begin(),
                     it->second.begin() + static_cast<std::ptrdiff_t>(take));
    if (it->second.empty())
        stagedByChannel_.erase(it);
    if (outLen != nullptr)
        *outLen = take;
    return true;
}

void IoUringPoller::disarmMultishotRecv(Channel *channel)
{
    if (channel == nullptr)
        return;
    multishotExcluded_.insert(channel);
    if (multishotArmed_.count(channel) != 0)
        cancelMultishotRecv(channel);
}

bool IoUringPoller::takeMultishotEof(Channel *channel)
{
    if (channel == nullptr)
        return false;
    const auto it = multishotEofPending_.find(channel);
    if (it == multishotEofPending_.end())
        return false;
    multishotEofPending_.erase(it);
    return true;
}

void IoUringPoller::onChannelDestroyed(Channel *channel)
{
    const auto it = channelsByFd_.find(channel->fd());
    if (it != channelsByFd_.end() && it->second.channel == channel)
    {
        if (it->second.inflightEvents != 0 && inflightChannelCount_ > 0)
            --inflightChannelCount_;
        channelsByFd_.erase(it);
    }
    dirtyChannels_.erase(
        std::remove(dirtyChannels_.begin(), dirtyChannels_.end(), channel),
        dirtyChannels_.end());
    multishotArmed_.erase(channel);
    multishotCancelAwaiting_.erase(channel);
    removeAwaiting_.erase(channel);
    multishotExcluded_.erase(channel);
    multishotEofPending_.erase(channel);
    stagedByChannel_.erase(channel);
    fdByChannel_.erase(channel);
}

void IoUringPoller::resetAfterFork()
{
    if (ringValid_)
    {
        teardownBufRing();
        teardownRingFd();
        io_uring_queue_exit(&ring_);
        ringValid_ = false;
    }
    multishotRecvEnabled_ = false;
    supportsSend_ = false;
    supportsSendZc_ = false;
    supportsRecv_ = false;
    pendingSends_.clear();
    pendingSendResults_.clear();
    sendKeyById_.clear();
    pendingSendKeys_.clear();
    stagedByChannel_.clear();
    multishotArmed_.clear();
    multishotCancelAwaiting_.clear();
    multishotExcluded_.clear();
    multishotEofPending_.clear();
    multishotDisabledFds_.clear();
    sqPending_ = false;
    removeAwaiting_.clear();
    pendingRemovals_.clear();
    dirtyChannels_.clear();
    inflightChannelCount_ = 0;
    for (auto &entry : channelsByFd_)
    {
        entry.second.inflightEvents = 0;
        Channel *channel = entry.second.channel;
        if (channel != nullptr)
        {
            channel->pollerDirty_ = false;
            // The fresh ring has nothing in flight: re-arm every
            // channel that wants events on the next poll turn
            // (mirrors EpollPoller::resetAfterFork re-adding all
            // registered channels). Without this the fork child is
            // deaf — no listener or connection ever gets a
            // poll_add/multishot SQE.
            if (entry.second.desiredEvents != 0)
                markDirty(channel);
        }
    }
    // initRing() does not set ringValid_ itself (the constructor
    // assigns it); omitting the assignment here left poll() taking
    // the invalid-ring sleep path forever in the fork child, so no
    // timer ever fired (fork tests b42_m1/ub10 under io_uring).
    ringValid_ = initRing();
    if (ringValid_)
    {
        probeFeatures();
        tryRegisterRingFd();
        if (multishotRecvEnvEnabled() && supportsRecv_ &&
            trySetupBufRing())
        {
            multishotRecvEnabled_ = true;
        }
    }
}

struct io_uring_sqe *IoUringPoller::getSqe()
{
    struct io_uring_sqe *sqe = io_uring_get_sqe(&ring_);
    if (sqe != nullptr)
    {
        sqPending_ = true;
        return sqe;
    }
    submitPending();
    sqe = io_uring_get_sqe(&ring_);
    if (sqe != nullptr)
    {
        sqPending_ = true;
        return sqe;
    }
    LOG_ERROR << "IoUringPoller: io_uring_get_sqe failed";
    return sqe;
}

int IoUringPoller::submitPending()
{
    if (!sqPending_)
        return 0;
    sqPending_ = false;
    const int ret = io_uring_submit(&ring_);
    if (ret < 0)
    {
        LOG_ERROR << "IoUringPoller: io_uring_submit failed: "
                  << std::strerror(-ret);
    }
    return ret;
}

void IoUringPoller::markDirty(Channel *channel)
{
    if (channel == nullptr || channel->pollerDirty_)
        return;
    channel->pollerDirty_ = true;
    dirtyChannels_.push_back(channel);
}

void IoUringPoller::setInflightEvents(ChannelState &state, int events)
{
    const bool wasInflight = state.inflightEvents != 0;
    const bool isInflight = events != 0;
    state.inflightEvents = events;
    if (wasInflight && !isInflight && inflightChannelCount_ > 0)
        --inflightChannelCount_;
    else if (!wasInflight && isInflight)
        ++inflightChannelCount_;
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
            continue;
        }
        if (!preparePollRemove(channel))
        {
            pendingRemovals_.push_back(rec);
            continue;
        }
        removeAwaiting_.insert(channel);
        if (sameChannel)
            setInflightEvents(it->second, 0);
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
            it->second.desiredEvents = channel->events();
        }
        else
        {
            if (it->second.inflightEvents != 0)
            {
                queueRemoval(fd,
                             it->second.channel,
                             it->second.inflightEvents);
            }
            setInflightEvents(it->second, 0);
            it->second = ChannelState{channel, channel->events(), 0};
        }
        fdByChannel_[channel] = fd;
        channel->setIndex(kAdded);
        markDirty(channel);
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
        markDirty(channel);
    }
    else
    {
        if (it->second.desiredEvents != channel->events())
        {
            it->second.desiredEvents = channel->events();
            markDirty(channel);
        }
    }
}

void IoUringPoller::removeChannel(Channel *channel, bool fdClosed)
{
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
        setInflightEvents(it->second, 0);
        channelsByFd_.erase(it);
    }
    channel->pollerDirty_ = false;
    if (multishotArmed_.count(channel) != 0)
        cancelMultishotRecv(channel);
    stagedByChannel_.erase(channel);
    multishotEofPending_.erase(channel);
    multishotExcluded_.erase(channel);
    multishotDisabledFds_.erase(fd);
    fdByChannel_.erase(channel);
    channel->setIndex(kNew);
}

void IoUringPoller::processDirtyChannel(Channel *channel, int fd)
{
    auto stateIt = channelsByFd_.find(fd);
    if (stateIt == channelsByFd_.end() ||
        stateIt->second.channel != channel)
        return;
    ChannelState &state = stateIt->second;
    if (state.desiredEvents == 0)
    {
        if (multishotArmed_.count(state.channel) != 0 &&
            !cancelMultishotRecv(state.channel))
            markDirty(state.channel);
        if (state.inflightEvents != 0 &&
            removeAwaiting_.count(state.channel) == 0)
        {
            if (preparePollRemove(state.channel))
            {
                removeAwaiting_.insert(state.channel);
                setInflightEvents(state, 0);
            }
            else
                markDirty(state.channel);
        }
        return;
    }
    const bool wantMultishot =
        multishotRecvEnabled_ &&
        (state.desiredEvents & POLLIN) != 0 &&
        (state.desiredEvents & POLLOUT) == 0 &&
        multishotDisabledFds_.count(fd) == 0 &&
        multishotExcluded_.count(state.channel) == 0;
    if (wantMultishot)
    {
        if (multishotArmed_.count(state.channel) != 0)
            return;
        if (multishotCancelAwaiting_.count(state.channel) != 0)
            return;
        if (state.inflightEvents != 0)
        {
            if (removeAwaiting_.count(state.channel) == 0)
            {
                if (preparePollRemove(state.channel))
                {
                    removeAwaiting_.insert(state.channel);
                    setInflightEvents(state, 0);
                }
                else
                    markDirty(state.channel);
            }
            return;
        }
        if (removeAwaiting_.count(state.channel) != 0)
            return;
        if (armMultishotRecv(state.channel, fd))
            return;
    }
    else if (multishotArmed_.count(state.channel) != 0)
    {
        if (!cancelMultishotRecv(state.channel))
            markDirty(state.channel);
        return;
    }
    else if (multishotCancelAwaiting_.count(state.channel) != 0)
    {
        return;
    }
    if (state.inflightEvents == state.desiredEvents)
        return;
    if (state.inflightEvents != 0)
    {
        if (removeAwaiting_.count(state.channel) == 0)
        {
            if (preparePollRemove(state.channel))
            {
                removeAwaiting_.insert(state.channel);
                setInflightEvents(state, 0);
            }
            else
                markDirty(state.channel);
        }
        return;
    }
    if (removeAwaiting_.count(state.channel) != 0)
        return;
    if (preparePollAdd(state.channel, fd, state.desiredEvents))
        setInflightEvents(state, state.desiredEvents);
    else
        markDirty(state.channel);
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
    flushPendingRemovals();
    const size_t dirtySnapshot = dirtyChannels_.size();
    for (size_t i = 0; i < dirtySnapshot; ++i)
    {
        Channel *channel = dirtyChannels_[i];
        auto fdIt = fdByChannel_.find(channel);
        if (fdIt == fdByChannel_.end())
            continue;
        channel->pollerDirty_ = false;
        processDirtyChannel(channel, fdIt->second);
    }
    dirtyChannels_.erase(dirtyChannels_.begin(),
                         dirtyChannels_.begin() +
                             static_cast<std::ptrdiff_t>(dirtySnapshot));
    submitPending();

    const bool anyPending = !removeAwaiting_.empty() ||
                            !multishotArmed_.empty() || !pendingSends_.empty() ||
                            inflightChannelCount_ > 0;
    if (!anyPending)
    {
        if (timeoutMs != 0)
            ::poll(nullptr, 0, timeoutMs);
        return;
    }

    // Bounded wait instead of the former per-iteration timeout SQE:
    // the SQE forced an extra submit on every idle poll turn (~2
    // syscalls/iteration) for nothing. io_uring_wait_cqe_timeout with
    // the loop's own timeout also guarantees poll() returns even if a
    // completion never arrives (stuck removal, dropped multishot):
    // -ETIME returns to the loop, which re-evaluates next turn.
    struct __kernel_timespec waitTs{};
    struct __kernel_timespec *waitTsPtr = nullptr;
    if (timeoutMs >= 0)
    {
        waitTs.tv_sec = timeoutMs / 1000;
        waitTs.tv_nsec = static_cast<long>((timeoutMs % 1000) * 1000000L);
        waitTsPtr = &waitTs;
    }
    struct io_uring_cqe *cqe = nullptr;
    const int ret = io_uring_wait_cqe_timeout(&ring_, &cqe, waitTsPtr);
    if (ret < 0)
    {
        if (ret != -EINTR && ret != -ETIME)
        {
            LOG_ERROR << "IoUringPoller: io_uring_wait_cqe_timeout failed: "
                      << std::strerror(-ret);
        }
        return;
    }

    if (activeChannels->capacity() < channelsByFd_.size())
        activeChannels->reserve(channelsByFd_.size());

    ++pollGeneration_;
    for (;;)
    {
        struct io_uring_cqe *cur = nullptr;
        if (io_uring_peek_cqe(&ring_, &cur) != 0 || cur == nullptr)
            break;
        const std::uintptr_t userData =
            static_cast<std::uintptr_t>(cur->user_data);
        const int res = cur->res;
        const std::uint32_t cqeFlags = cur->flags;
        io_uring_cqe_seen(&ring_, cur);

        const std::uintptr_t tag = userData & kTagMask;
        if (tag == kTagSend || tag == kTagSendNotif)
        {
            const std::uint64_t sendId = userData >> 3;
#if defined(IORING_CQE_F_NOTIF) && defined(IORING_CQE_F_MORE)
            if ((cqeFlags & IORING_CQE_F_NOTIF) != 0)
            {
                // Notification CQE of a SEND_ZC send: the kernel is
                // done with the buffer. Complete with the result
                // recorded from the first CQE (this CQE's res is 0).
                auto sendIt = pendingSends_.find(sendId);
                if (sendIt != pendingSends_.end())
                {
                    SendCompletion completion = std::move(sendIt->second);
                    pendingSends_.erase(sendIt);
                    int result = res;
                    auto resultIt = pendingSendResults_.find(sendId);
                    if (resultIt != pendingSendResults_.end())
                    {
                        result = resultIt->second;
                        pendingSendResults_.erase(resultIt);
                    }
                    auto keyIt = sendKeyById_.find(sendId);
                    if (keyIt != sendKeyById_.end())
                    {
                        pendingSendKeys_.erase(keyIt->second);
                        sendKeyById_.erase(keyIt);
                    }
                    if (completion)
                        completion(static_cast<std::int64_t>(result));
                }
                continue;
            }
            if ((cqeFlags & IORING_CQE_F_MORE) != 0)
            {
                // First CQE of a zero-copy send with a notification
                // still pending: record the result but keep the entry
                // and the buffer key. The kernel may still DMA from
                // the buffer until the NOTIF CQE; completing or
                // releasing the pin here would recycle the slab
                // mid-DMA and corrupt the wire data.
                pendingSendResults_[sendId] = res;
                continue;
            }
#endif
            // Terminal CQE (plain send, or zero-copy send with no
            // pending notification): the kernel is done with the
            // buffer; complete now.
            auto sendIt = pendingSends_.find(sendId);
            if (sendIt != pendingSends_.end())
            {
                SendCompletion completion = std::move(sendIt->second);
                pendingSends_.erase(sendIt);
                pendingSendResults_.erase(sendId);
                auto keyIt = sendKeyById_.find(sendId);
                if (keyIt != sendKeyById_.end())
                {
                    pendingSendKeys_.erase(keyIt->second);
                    sendKeyById_.erase(keyIt);
                }
                if (completion)
                    completion(static_cast<std::int64_t>(res));
            }
            continue;
        }
        if (tag == kTagMultishotRecv)
        {
            Channel *mchannel = decodeChannel(userData);
#if defined(IORING_CQE_F_BUFFER)
            const bool hadBuffer = (cqeFlags & IORING_CQE_F_BUFFER) != 0;
            if (hadBuffer && res > 0 && bufRing_ != nullptr)
            {
                const unsigned bid = static_cast<unsigned>(cqeFlags >> 16);
                if (bid < kBufRingEntries)
                {
                    const unsigned char *src =
                        bufRingStorage_.data() +
                        static_cast<std::size_t>(bid) * kBufRingBufferSize;
                    std::vector<char> &staged = stagedByChannel_[mchannel];
                    staged.insert(staged.end(),
                                  reinterpret_cast<const char *>(src),
                                  reinterpret_cast<const char *>(src) +
                                      static_cast<std::size_t>(res));
                }
            }
            if (hadBuffer)
                recycleBufRingBuffer(cqeFlags);
            const bool moreComing =
                (cqeFlags & IORING_CQE_F_MORE) != 0;
#else
            const bool moreComing = false;
#endif
            if (multishotCancelAwaiting_.count(mchannel) != 0)
            {
                multishotCancelAwaiting_.erase(mchannel);
                continue;
            }
            auto mFdIt = fdByChannel_.find(mchannel);
            if (res < 0)
            {
                multishotArmed_.erase(mchannel);
                if (mFdIt != fdByChannel_.end())
                {
                    multishotDisabledFds_.insert(mFdIt->second);
                    markDirty(mchannel);
                }
                if (res != -ECANCELED)
                {
                    LOG_TRACE << "IoUringPoller: multishot recv failed: "
                              << std::strerror(-res)
                              << " (falling back to poll_add)";
                }
                continue;
            }
            if (!moreComing)
            {
                multishotArmed_.erase(mchannel);
                if (mFdIt != fdByChannel_.end())
                    markDirty(mchannel);
            }
            if (mFdIt == fdByChannel_.end())
                continue;
            auto mStateIt = channelsByFd_.find(mFdIt->second);
            if (mStateIt == channelsByFd_.end() ||
                mStateIt->second.channel != mchannel)
                continue;
            int mRevents = POLLIN;
            if (res == 0)
            {
                multishotArmed_.erase(mchannel);
                multishotDisabledFds_.insert(mFdIt->second);
                multishotEofPending_.insert(mchannel);
                const auto stagedIt = stagedByChannel_.find(mchannel);
                if (stagedIt == stagedByChannel_.end() ||
                    stagedIt->second.empty())
                {
                    mRevents = POLLHUP;
                }
            }
            if (mchannel->pollerDeliveredGeneration_ == pollGeneration_)
            {
                mchannel->setRevents(mchannel->revents() | mRevents);
                continue;
            }
            mchannel->pollerDeliveredGeneration_ = pollGeneration_;
            mchannel->setRevents(mRevents);
            activeChannels->push_back(mchannel);
            continue;
        }
        Channel *channel = decodeChannel(userData);
        if (tag == kTagPollRemove)
        {
            removeAwaiting_.erase(channel);
            multishotCancelAwaiting_.erase(channel);
            if (res < 0 && res != -ENOENT && res != -EALREADY)
            {
                LOG_TRACE << "IoUringPoller: poll_remove failed: "
                          << std::strerror(-res);
            }
            if (fdByChannel_.count(channel) != 0)
                markDirty(channel);
            continue;
        }
        if (tag != kTagChannel)
        {
            LOG_ERROR << "IoUringPoller: unknown CQE tag " << tag;
            continue;
        }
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
        setInflightEvents(state, 0);
        markDirty(channel);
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
        if (channel->pollerDeliveredGeneration_ == pollGeneration_)
        {
            channel->setRevents(channel->revents() | revents);
            continue;
        }
        channel->pollerDeliveredGeneration_ = pollGeneration_;
        channel->setRevents(revents);
        activeChannels->push_back(channel);
    }
}
}

#endif
