#pragma once

#include <drogon/nosql/RedisClient.h>
#include <list>
#include <atomic>
#include <mutex>
#include <utility>

namespace drogon::nosql
{
class SubscribeContext
{
  public:
    static std::shared_ptr<SubscribeContext> newContext(
        std::weak_ptr<RedisSubscriber> &&weakSub,
        const std::string &channel,
        bool isPattern = false)
    {
        return std::shared_ptr<SubscribeContext>(
            new SubscribeContext(std::move(weakSub), channel, isPattern));
    }

    unsigned long long contextId() const
    {
        return contextId_;
    }

    const std::string &subscribeCommand() const
    {
        return subscribeCommand_;
    }

    const std::string &unsubscribeCommand() const
    {
        return unsubscribeCommand_;
    }

    void addMessageCallback(RedisMessageCallback &&messageCallback)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        messageCallbacks_.emplace_back(std::move(messageCallback));
    }

    void disable()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        disabled_ = true;
        messageCallbacks_.clear();
        markUnsubscribed();
    }

    // Subscription dedup state (Phase-1 F18). subscribeSent_ is set when a
    // SUBSCRIBE command has been handed to the current connection, so
    // additional callback registrations for the same channel do not emit
    // duplicate SUBSCRIBE commands. It is reset on unsubscribe and on
    // connection loss (clearConnection via resetSubscriptionState), which
    // is what makes pipelined resubscribe on reconnect send exactly once
    // per channel. subscribed_ tracks the server ack.
    bool tryBeginSubscribe()
    {
        return !subscribeSent_.exchange(true, std::memory_order_acq_rel);
    }
    void markSubscribed()
    {
        subscribeSent_.store(true, std::memory_order_relaxed);
        subscribed_.store(true, std::memory_order_relaxed);
    }
    void markUnsubscribed()
    {
        subscribeSent_.store(false, std::memory_order_relaxed);
        subscribed_.store(false, std::memory_order_relaxed);
    }
    void resetSubscriptionState()
    {
        markUnsubscribed();
    }
    bool isSubscribed() const
    {
        return subscribed_.load(std::memory_order_relaxed);
    }
    bool subscribeSent() const
    {
        return subscribeSent_.load(std::memory_order_relaxed);
    }

    void onMessage(const std::string &channel, const std::string &message);
    void onSubscribe(const std::string &channel, long long numChannels);
    void onUnsubscribe(const std::string &channel, long long numChannels);

    bool alive() const
    {
        return !disabled_ && weakSub_.lock() != nullptr;
    }

  private:
    SubscribeContext(std::weak_ptr<RedisSubscriber> &&weakSub,
                     const std::string &channel,
                     bool isPattern);
    static std::atomic<unsigned long long> maxContextId_;

    unsigned long long contextId_;
    std::weak_ptr<RedisSubscriber> weakSub_;
    std::string subscribeCommand_;
    std::string unsubscribeCommand_;
    std::mutex mutex_;
    std::list<RedisMessageCallback> messageCallbacks_;
    bool disabled_{false};
    std::atomic<bool> subscribeSent_{false};
    std::atomic<bool> subscribed_{false};
};

}
