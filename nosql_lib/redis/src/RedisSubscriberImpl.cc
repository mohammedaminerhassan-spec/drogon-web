#include "RedisSubscriberImpl.h"

#include <vector>

using namespace drogon::nosql;

RedisSubscriberImpl::~RedisSubscriberImpl()
{
    RedisConnectionPtr conn;
    std::lock_guard<std::mutex> lock(mutex_);
    if (conn_)
    {
        conn.swap(conn_);
        conn->getLoop()->runInLoop([conn]() {
            conn->disconnect();
        });
    }
}

void RedisSubscriberImpl::subscribe(
    const std::string &channel,
    RedisMessageCallback &&messageCallback) noexcept
{
    LOG_TRACE << "Subscribe " << channel;

    std::shared_ptr<SubscribeContext> subCtx;
    RedisConnectionPtr connPtr;
    bool shouldSend = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto iter = subContexts_.find(channel);
        if (iter != subContexts_.end())
        {
            subCtx = iter->second;
        }
        else
        {
            subCtx = SubscribeContext::newContext(shared_from_this(), channel);
            subContexts_.emplace(channel, subCtx);
        }
        subCtx->addMessageCallback(std::move(messageCallback));
        connPtr = conn_;
        // Dedup: only the first registration on this connection sends
        // SUBSCRIBE; later callbacks for the same channel just join the
        // existing context (F18).
        shouldSend = connPtr && subCtx->tryBeginSubscribe();
    }

    if (shouldSend)
    {
        connPtr->sendSubscribe(subCtx);
    }
    else if (connPtr)
    {
        LOG_TRACE << "already subscribed on this connection, skipping "
                     "duplicate subscribe command";
    }
    else
    {
        LOG_TRACE << "no subscribe connection available, wait for connection";
    }
}

void RedisSubscriberImpl::psubscribe(
    const std::string &pattern,
    RedisMessageCallback &&messageCallback) noexcept
{
    LOG_TRACE << "Psubscribe " << pattern;

    std::shared_ptr<SubscribeContext> subCtx;
    RedisConnectionPtr connPtr;
    bool shouldSend = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto iter = psubContexts_.find(pattern);
        if (iter != psubContexts_.end())
        {
            subCtx = iter->second;
        }
        else
        {
            subCtx =
                SubscribeContext::newContext(shared_from_this(), pattern, true);
            psubContexts_.emplace(pattern, subCtx);
        }
        subCtx->addMessageCallback(std::move(messageCallback));
        connPtr = conn_;
        shouldSend = connPtr && subCtx->tryBeginSubscribe();
    }

    if (shouldSend)
    {
        connPtr->sendSubscribe(subCtx);
    }
    else if (connPtr)
    {
        LOG_TRACE << "already subscribed on this connection, skipping "
                     "duplicate subscribe command";
    }
    else
    {
        LOG_TRACE << "no subscribe connection available, wait for connection";
    }
}

void RedisSubscriberImpl::unsubscribe(const std::string &channel) noexcept
{
    LOG_TRACE << "Unsubscribe " << channel;

    std::shared_ptr<SubscribeContext> subCtx;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto iter = subContexts_.find(channel);
        if (iter == subContexts_.end())
        {
            LOG_DEBUG << "Attempt to unsubscribe from unknown channel "
                      << channel;
            return;
        }
        subCtx = std::move(iter->second);
        subContexts_.erase(iter);
    }
    subCtx->disable();

    RedisConnectionPtr connPtr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        connPtr = conn_;
    }
    if (!connPtr)
    {
        LOG_TRACE << "Connection unavailable, no need to send unsub command";
        return;
    }

    connPtr->sendUnsubscribe(subCtx);
}

void RedisSubscriberImpl::punsubscribe(const std::string &pattern) noexcept
{
    LOG_TRACE << "Punsubscribe " << pattern;

    std::shared_ptr<SubscribeContext> subCtx;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto iter = psubContexts_.find(pattern);
        if (iter == psubContexts_.end())
        {
            LOG_DEBUG << "Attempt to punsubscribe from unknown pattern "
                      << pattern;
            return;
        }
        subCtx = std::move(iter->second);
        psubContexts_.erase(iter);
    }
    subCtx->disable();

    RedisConnectionPtr connPtr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        connPtr = conn_;
    }
    if (!connPtr)
    {
        LOG_TRACE << "Connection unavailable, no need to send unsub command";
        return;
    }

    connPtr->sendUnsubscribe(subCtx);
}

void RedisSubscriberImpl::setConnection(const RedisConnectionPtr &conn)
{
    assert(conn);
    std::lock_guard<std::mutex> lock(mutex_);
    assert(!conn_);
    conn_ = conn;
}

void RedisSubscriberImpl::clearConnection()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (conn_)
    {
        conn_ = nullptr;
        tasks_.clear();
        // The new connection has none of these subscriptions; reset the
        // dedup state so subscribeAll() resends each channel exactly once.
        for (auto &item : subContexts_)
        {
            item.second->resetSubscriptionState();
        }
        for (auto &item : psubContexts_)
        {
            item.second->resetSubscriptionState();
        }
    }
}

void RedisSubscriberImpl::subscribeNext()
{
    RedisConnectionPtr connPtr;
    std::shared_ptr<std::function<void(const RedisConnectionPtr &)>> taskPtr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!conn_ || tasks_.empty())
        {
            return;
        }
        connPtr = conn_;
        taskPtr = std::move(tasks_.front());
        tasks_.pop_front();
    }
    (*taskPtr)(connPtr);
}

void RedisSubscriberImpl::subscribeAll()
{
    // Pipelined resubscribe (Phase-1 F18): send every SUBSCRIBE on the
    // fresh connection immediately instead of trickling one per ack via
    // tasks_/subscribeNext(). The subscribe connection is a single ordered
    // hiredis context, so pipelining is safe; tryBeginSubscribe dedups
    // against any subscribe() that raced this resubscribe.
    std::vector<std::shared_ptr<SubscribeContext>> contexts;
    RedisConnectionPtr connPtr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        connPtr = conn_;
        if (!connPtr)
        {
            return;
        }
        contexts.reserve(subContexts_.size() + psubContexts_.size());
        for (auto &item : subContexts_)
        {
            contexts.push_back(item.second);
        }
        for (auto &item : psubContexts_)
        {
            contexts.push_back(item.second);
        }
    }
    for (auto &subCtx : contexts)
    {
        if (subCtx->tryBeginSubscribe())
        {
            connPtr->sendSubscribe(subCtx);
        }
    }
}
