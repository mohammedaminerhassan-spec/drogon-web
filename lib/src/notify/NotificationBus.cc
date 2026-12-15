#include <drogon/notify/NotificationBus.h>

#include <ultrantor/utils/Logger.h>

#include <algorithm>
#include <atomic>
#include <utility>

namespace drogon
{
namespace notify
{

NotificationBus::SubscriptionId NotificationBus::subscribe(
    std::string subject,
    NotificationHandler handler)
{
    if (!handler)
        return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    const SubscriptionId id = nextId_++;
    subscriptions_.push_back(Subscription{id, std::move(subject),
                                          std::move(handler)});
    return id;
}

bool NotificationBus::unsubscribe(SubscriptionId id)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = std::remove_if(
        subscriptions_.begin(), subscriptions_.end(),
        [id](const Subscription &sub) { return sub.id == id; });
    if (it == subscriptions_.end())
        return false;
    subscriptions_.erase(it, subscriptions_.end());
    return true;
}

void NotificationBus::attachProvider(NotificationProviderPtr provider,
                                     std::string subject,
                                     NotificationCallback completion)
{
    if (!provider)
        return;
    subscribe(std::move(subject),
              [provider, completion](const NotificationMessage &message) {
                  try
                  {
                      provider->send(message, completion);
                  }
                  catch (const std::exception &e)
                  {
                      LOG_ERROR << "NotificationBus: provider "
                                << provider->name()
                                << " threw: " << e.what();
                      if (completion)
                      {
                          NotificationResult result;
                          result.error = e.what();
                          completion(result);
                      }
                  }
                  catch (...)
                  {
                      LOG_ERROR << "NotificationBus: provider "
                                << provider->name()
                                << " threw an unknown exception";
                      if (completion)
                      {
                          NotificationResult result;
                          result.error = "provider threw";
                          completion(result);
                      }
                  }
              });
}

size_t NotificationBus::publish(const NotificationMessage &message)
{
    std::vector<NotificationHandler> handlers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++published_;
        for (const auto &sub : subscriptions_)
        {
            if (sub.subject == message.subject || sub.subject == "*")
                handlers.push_back(sub.handler);
        }
    }
    size_t delivered = 0;
    for (auto &handler : handlers)
    {
        try
        {
            handler(message);
            ++delivered;
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "NotificationBus: handler for subject "
                      << message.subject << " threw: " << e.what();
            std::lock_guard<std::mutex> lock(mutex_);
            ++handlerErrors_;
        }
        catch (...)
        {
            LOG_ERROR << "NotificationBus: handler for subject "
                      << message.subject << " threw an unknown exception";
            std::lock_guard<std::mutex> lock(mutex_);
            ++handlerErrors_;
        }
    }
    return delivered;
}

size_t NotificationBus::publish(std::string subject, const JsonValue &payload)
{
    NotificationMessage message;
    message.subject = std::move(subject);
    message.payload = payload;
    return publish(message);
}

uint64_t NotificationBus::publishedCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return published_;
}

uint64_t NotificationBus::handlerErrorCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return handlerErrors_;
}

size_t NotificationBus::subscriberCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return subscriptions_.size();
}

}
}
