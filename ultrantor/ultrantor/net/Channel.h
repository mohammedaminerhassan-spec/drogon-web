#pragma once

#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/exports.h>
#include <functional>
#include <assert.h>
#include <cstdint>
#include <memory>
namespace ultrantor
{
class EventLoop;
class ULTRANTOR_EXPORT Channel : NonCopyable
{
  public:
    using EventCallback = std::function<void()>;
    Channel(EventLoop *loop, int fd);
    ~Channel();
    void setReadCallback(const EventCallback &cb)
    {
        readCallback_ = cb;
    };
    void setReadCallback(EventCallback &&cb)
    {
        readCallback_ = std::move(cb);
    }
    void setWriteCallback(const EventCallback &cb)
    {
        writeCallback_ = cb;
    };
    void setWriteCallback(EventCallback &&cb)
    {
        writeCallback_ = std::move(cb);
    }
    void setCloseCallback(const EventCallback &cb)
    {
        closeCallback_ = cb;
    }
    void setCloseCallback(EventCallback &&cb)
    {
        closeCallback_ = std::move(cb);
    }
    void setErrorCallback(const EventCallback &cb)
    {
        errorCallback_ = cb;
    }
    void setErrorCallback(EventCallback &&cb)
    {
        errorCallback_ = std::move(cb);
    }
    void setEventCallback(const EventCallback &cb)
    {
        eventCallback_ = cb;
    }
    void setEventCallback(EventCallback &&cb)
    {
        eventCallback_ = std::move(cb);
    }
    int fd() const
    {
        return fd_;
    }
    int events() const
    {
        return events_;
    }
    int revents() const
    {
        return revents_;
    }
    bool isNoneEvent() const
    {
        return events_ == kNoneEvent;
    };
    void disableAll()
    {
        if (events_ != kNoneEvent)
        {
            events_ = kNoneEvent;
            update();
        }
    }
    void remove();
    void removeAfterClose();
    EventLoop *ownerLoop()
    {
        return loop_;
    };
    void enableReading()
    {
        if (!(events_ & kReadEvent))
        {
            events_ |= kReadEvent;
            update();
        }
    }
    void disableReading()
    {
        if (events_ & kReadEvent)
        {
            events_ &= ~kReadEvent;
            update();
        }
    }
    void enableWriting()
    {
        if (!(events_ & kWriteEvent))
        {
            events_ |= kWriteEvent;
            update();
        }
    }
    void disableWriting()
    {
        if (events_ & kWriteEvent)
        {
            events_ &= ~kWriteEvent;
            update();
        }
    }
    bool isWriting() const
    {
        return events_ & kWriteEvent;
    }
    bool isReading() const
    {
        return events_ & kReadEvent;
    }
    void updateEvents(int events)
    {
        if (events_ != events)
        {
            events_ = events;
            update();
        }
    }
    void tie(const std::shared_ptr<void> &obj)
    {
        tie_ = obj;
        tied_ = true;
    }

    static const int kNoneEvent;
    static const int kReadEvent;
    static const int kWriteEvent;

  private:
    friend class EventLoop;
    friend class EpollPoller;
    friend class IoUringPoller;
    friend class KqueuePoller;
    friend class PollPoller;
    void update();
    void handleEvent();
    void handleEventSafely();
    int setRevents(int revt)
    {
        revents_ = revt;
        return revt;
    };
    int index()
    {
        return index_;
    };
    void setIndex(int index)
    {
        index_ = index;
    };
    EventLoop *loop_;
    const int fd_;
    int events_;
    int revents_;
    int index_;
    // EpollPoller-owned (friend): last event mask successfully
    // registered with epoll_ctl, -1 when not registered. Replaces the
    // poller's per-fd unordered_map (hash + heap node per connection).
    int registeredEvents_{-1};
    // EpollPoller intrusive registry of channels known to the
    // poller (for resetAfterFork re-registration). Doubly linked
    // through the poller's head pointer; epollListed_ guards
    // duplicate links.
    Channel *epollNext_{nullptr};
    Channel *epollPrev_{nullptr};
    bool epollListed_{false};
    // IoUringPoller bookkeeping: pollerDirty_ marks channels whose
    // desired events changed since the last poll scan (dirty-list
    // driven arming instead of a full channelsByFd_ scan);
    // pollerDeliveredGeneration_ deduplicates CQE delivery within
    // one poll() without a temporary hash set.
    bool pollerDirty_{false};
    std::uint64_t pollerDeliveredGeneration_{0};
    EventCallback readCallback_;
    EventCallback writeCallback_;
    EventCallback errorCallback_;
    EventCallback closeCallback_;
    EventCallback eventCallback_;
    std::weak_ptr<void> tie_;
    bool tied_;
};
}
