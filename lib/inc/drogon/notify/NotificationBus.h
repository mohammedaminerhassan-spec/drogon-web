#pragma once

#include <drogon/JsonValue.h>
#include <drogon/exports.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace drogon
{
namespace notify
{

struct NotificationMessage
{
    std::string subject;
    JsonValue payload;
    std::string idempotencyKey;
    std::map<std::string, std::string> attributes;
};

struct NotificationResult
{
    bool ok{false};
    int statusCode{0};
    std::string error;
};

using NotificationCallback =
    std::function<void(const NotificationResult &result)>;

class DROGON_EXPORT INotificationProvider
{
  public:
    virtual ~INotificationProvider() = default;
    virtual std::string name() const = 0;
    virtual void send(const NotificationMessage &message,
                      NotificationCallback callback) = 0;
};

using NotificationProviderPtr = std::shared_ptr<INotificationProvider>;
using NotificationHandler =
    std::function<void(const NotificationMessage &message)>;
class DROGON_EXPORT NotificationBus
{
  public:
    using SubscriptionId = uint64_t;

    SubscriptionId subscribe(std::string subject,
                             NotificationHandler handler);
    bool unsubscribe(SubscriptionId id);
    void attachProvider(NotificationProviderPtr provider,
                        std::string subject,
                        NotificationCallback completion = {});
    size_t publish(const NotificationMessage &message);
    size_t publish(std::string subject, const JsonValue &payload);

    uint64_t publishedCount() const;
    uint64_t handlerErrorCount() const;
    size_t subscriberCount() const;

  private:
    struct Subscription
    {
        SubscriptionId id{0};
        std::string subject;
        NotificationHandler handler;
    };
    mutable std::mutex mutex_;
    std::vector<Subscription> subscriptions_;
    SubscriptionId nextId_{1};
    uint64_t published_{0};
    uint64_t handlerErrors_{0};
};

using NotificationBusPtr = std::shared_ptr<NotificationBus>;

}
}
