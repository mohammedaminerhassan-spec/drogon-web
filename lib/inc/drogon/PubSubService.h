#pragma once

#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/NonCopyable.h>
#include <exception>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <memory>
#include <unordered_map>

namespace drogon
{
using SubscriberID = uint64_t;
template <typename MessageType>
class Topic : public ultrantor::NonCopyable
{
  public:
    using MessageHandler = std::function<void(const MessageType &)>;
#if __cplusplus >= 201703L | defined _WIN32
    using SharedMutex = std::shared_mutex;
#else
    using SharedMutex = std::shared_timed_mutex;
#endif
    void publish(const MessageType &message) const
    {
        std::shared_ptr<const HandlerMap> handlers;
        {
            std::shared_lock<SharedMutex> lock(mutex_);
            handlers = handlersMap_;
        }
        for (const auto &pair : *handlers)
        {
            // Isolate subscriber failures: one throwing handler must not
            // skip the remaining subscribers or poison the publisher.
            try
            {
                (*pair.second)(message);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "PubSubService: subscriber threw: " << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "PubSubService: subscriber threw an unknown "
                             "exception";
            }
        }
    }
    SubscriberID subscribe(const MessageHandler &handler)
    {
        std::unique_lock<SharedMutex> lock(mutex_);
        auto handlers = std::make_shared<HandlerMap>(*handlersMap_);
        (*handlers)[++id_] = std::make_shared<const MessageHandler>(handler);
        handlersMap_ = std::move(handlers);
        return id_;
    }
    SubscriberID subscribe(MessageHandler &&handler)
    {
        std::unique_lock<SharedMutex> lock(mutex_);
        auto handlers = std::make_shared<HandlerMap>(*handlersMap_);
        (*handlers)[++id_] =
            std::make_shared<const MessageHandler>(std::move(handler));
        handlersMap_ = std::move(handlers);
        return id_;
    }
    void unsubscribe(SubscriberID id)
    {
        std::unique_lock<SharedMutex> lock(mutex_);
        if (handlersMap_->find(id) == handlersMap_->end())
            return;
        auto handlers = std::make_shared<HandlerMap>(*handlersMap_);
        handlers->erase(id);
        handlersMap_ = std::move(handlers);
    }
    bool empty() const
    {
        std::shared_lock<SharedMutex> lock(mutex_);
        return handlersMap_->empty();
    }
    void clear()
    {
        std::unique_lock<SharedMutex> lock(mutex_);
        handlersMap_ = std::make_shared<HandlerMap>();
    }

  private:
    using HandlerMap =
        std::unordered_map<SubscriberID, std::shared_ptr<const MessageHandler>>;
    std::shared_ptr<const HandlerMap> handlersMap_ =
        std::make_shared<HandlerMap>();
    mutable SharedMutex mutex_;
    SubscriberID id_{0};
};
template <typename MessageType>
class PubSubService : public ultrantor::NonCopyable
{
  public:
    using MessageHandler =
        std::function<void(const std::string &, const MessageType &)>;
#if __cplusplus >= 201703L | defined _WIN32
    using SharedMutex = std::shared_mutex;
#else
    using SharedMutex = std::shared_timed_mutex;
#endif
    void publish(const std::string &topicName, const MessageType &message) const
    {
        std::shared_ptr<Topic<MessageType>> topicPtr;
        {
            std::shared_lock<SharedMutex> lock(mutex_);
            auto iter = topicMap_.find(topicName);
            if (iter != topicMap_.end())
            {
                topicPtr = iter->second;
            }
            else
            {
                return;
            }
        }
        topicPtr->publish(message);
    }
    SubscriberID subscribe(const std::string &topicName,
                           const MessageHandler &handler)
    {
        auto topicHandler = [topicName, handler](const MessageType &message) {
            handler(topicName, message);
        };
        return subscribeToTopic(topicName, std::move(topicHandler));
    }
    SubscriberID subscribe(const std::string &topicName,
                           MessageHandler &&handler)
    {
        auto topicHandler = [topicName, handler = std::move(handler)](
                                const MessageType &message) {
            handler(topicName, message);
        };
        return subscribeToTopic(topicName, std::move(topicHandler));
    }
    void unsubscribe(const std::string &topicName, SubscriberID id)
    {
        {
            std::shared_lock<SharedMutex> lock(mutex_);
            auto iter = topicMap_.find(topicName);
            if (iter == topicMap_.end())
            {
                return;
            }
            iter->second->unsubscribe(id);
            if (!iter->second->empty())
                return;
        }
        std::unique_lock<SharedMutex> lock(mutex_);
        auto iter = topicMap_.find(topicName);
        if (iter == topicMap_.end())
        {
            return;
        }
        if (iter->second->empty())
            topicMap_.erase(iter);
    }
    size_t size() const
    {
        std::shared_lock<SharedMutex> lock(mutex_);
        return topicMap_.size();
    }
    void clear()
    {
        std::unique_lock<SharedMutex> lock(mutex_);
        topicMap_.clear();
    }
    void removeTopic(const std::string &topicName)
    {
        std::unique_lock<SharedMutex> lock(mutex_);
        topicMap_.erase(topicName);
    }
    bool isTopicEmpty(const std::string &topicName) const
    {
        std::shared_ptr<Topic<MessageType>> topicPtr;
        {
            std::shared_lock<SharedMutex> lock(mutex_);
            auto iter = topicMap_.find(topicName);
            if (iter != topicMap_.end())
            {
                topicPtr = iter->second;
            }
            else
            {
                return true;
            }
        }
        return topicPtr->empty();
    }

  private:
    SafeStringMap<std::shared_ptr<Topic<MessageType>>> topicMap_;
    mutable SharedMutex mutex_;

    SubscriberID subscribeToTopic(
        const std::string &topicName,
        typename Topic<MessageType>::MessageHandler &&handler)
    {
        {
            std::shared_lock<SharedMutex> lock(mutex_);
            auto iter = topicMap_.find(topicName);
            if (iter != topicMap_.end())
            {
                return iter->second->subscribe(std::move(handler));
            }
        }
        std::unique_lock<SharedMutex> lock(mutex_);
        auto iter = topicMap_.find(topicName);
        if (iter != topicMap_.end())
        {
            return iter->second->subscribe(std::move(handler));
        }
        auto topicPtr = std::make_shared<Topic<MessageType>>();
        auto id = topicPtr->subscribe(std::move(handler));
        topicMap_[topicName] = std::move(topicPtr);
        return id;
    }
};
}
