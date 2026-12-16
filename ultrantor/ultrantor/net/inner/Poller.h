#pragma once
#include "NonCopyable.h"
#include "EventLoop.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <map>

namespace ultrantor
{
class Channel;
#ifdef _WIN32
using EventCallback = std::function<void(uint64_t)>;
#endif
class Poller : NonCopyable
{
  public:
    explicit Poller(EventLoop *loop) : ownerLoop_(loop)
    {
    }
    virtual ~Poller()
    {
    }
    void assertInLoopThread()
    {
        ownerLoop_->assertInLoopThread();
    }
    virtual void poll(int timeoutMs, ChannelList *activeChannels) = 0;
    virtual void flush()
    {
    }
    virtual void updateChannel(Channel *channel) = 0;
    virtual void removeChannel(Channel *channel, bool fdClosed) = 0;
#ifdef _WIN32
    virtual void postEvent(uint64_t event) = 0;
    virtual void setEventCallback(const EventCallback &cb) = 0;
#endif
    virtual void resetAfterFork()
    {
    }
    // Called from ~Channel so pollers can drop any registry node
    // pointing at the dying channel. Default: no-op (pollers that
    // keep no intrusive registry). Must not touch the fd or the
    // loop thread: destruction may happen on any thread, and the
    // normal removeChannel path already unregistered the fd.
    virtual void onChannelDestroyed(Channel *channel)
    {
        (void)channel;
    }
    using SendCompletion = std::function<void(std::int64_t)>;
    // Result of prepareIoUringSend(). kDuplicatePending means the
    // exact (fd, buffer, length) is already owned by an outstanding
    // SQE: the caller must neither resubmit it nor send the same
    // buffer synchronously, and should wait for its completion.
    // The other negative results mean nothing was submitted and the
    // caller may fall back to a synchronous send.
    enum class IoUringSendStatus
    {
        kSubmitted,
        kUnsupported,
        kDuplicatePending,
        kInvalidArgument,
        kUnavailable
    };
    virtual bool supportsIoUringSend() const
    {
        return false;
    }
    virtual bool supportsIoUringSendZc() const
    {
        return false;
    }
    virtual bool supportsMultishotRecv() const
    {
        return false;
    }
    virtual IoUringSendStatus prepareIoUringSend(
        int fd,
        const void *data,
        std::size_t len,
        bool zeroCopy,
        SendCompletion completion)
    {
        (void)fd;
        (void)data;
        (void)len;
        (void)zeroCopy;
        (void)completion;
        return IoUringSendStatus::kUnsupported;
    }
    virtual bool channelUsesMultishotRecv(Channel *channel) const
    {
        (void)channel;
        return false;
    }
    virtual std::size_t stagedRecvBytes(Channel *channel) const
    {
        (void)channel;
        return 0;
    }
    virtual bool takeStagedRecv(Channel *channel,
                                char *dst,
                                std::size_t cap,
                                std::size_t *outLen)
    {
        (void)channel;
        (void)dst;
        (void)cap;
        (void)outLen;
        return false;
    }
    virtual void disarmMultishotRecv(Channel *channel)
    {
        (void)channel;
    }
    virtual bool takeMultishotEof(Channel *channel)
    {
        (void)channel;
        return false;
    }
    static Poller *newPoller(EventLoop *loop);

  private:
    EventLoop *ownerLoop_;
};
}
