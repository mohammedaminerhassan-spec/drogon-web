#pragma once

#include <drogon/HttpClient.h>
#include <drogon/notify/NotificationBus.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace drogon
{
namespace notify
{

struct WebhookConfig
{
    std::string endpoint;
    std::string secret;
    double timeoutSeconds{10.0};
    size_t maxAttempts{3};
    double initialBackoffSeconds{1.0};
    double maxBackoffSeconds{30.0};
};
class DROGON_EXPORT WebhookNotifier : public INotificationProvider
{
  public:
    explicit WebhookNotifier(WebhookConfig config,
                             HttpClientPtr client = {});
    std::string name() const override
    {
        return "webhook";
    }
    void send(const NotificationMessage &message,
              NotificationCallback callback) override;
    static std::string buildBody(const NotificationMessage &message,
                                 int64_t timestamp);
    static std::string signatureFor(const std::string &secret,
                                    int64_t timestamp,
                                    const std::string &body);

  private:
    WebhookConfig config_;
    HttpClientPtr client_;
};

}
}
