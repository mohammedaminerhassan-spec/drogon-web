#pragma once

#include <drogon/HttpClient.h>
#include <drogon/notify/NotificationBus.h>

#include <memory>
#include <string>

namespace drogon
{
namespace notify
{

struct SmsWebhookConfig
{
    std::string endpoint;
    std::string authHeaderName;
    std::string authHeaderValue;
    std::string bodyTemplate;
    std::string contentType{"application/json"};
    double timeoutSeconds{10.0};
};
class DROGON_EXPORT SmsWebhookNotifier : public INotificationProvider
{
  public:
    explicit SmsWebhookNotifier(SmsWebhookConfig config,
                                HttpClientPtr client = {});
    std::string name() const override
    {
        return "sms-webhook";
    }
    void send(const NotificationMessage &message,
              NotificationCallback callback) override;

    static bool resolveFields(const NotificationMessage &message,
                              std::string &to,
                              std::string &text);
    static std::string renderBody(const SmsWebhookConfig &config,
                                  const NotificationMessage &message,
                                  const std::string &to,
                                  const std::string &text);

  private:
    SmsWebhookConfig config_;
    HttpClientPtr client_;
};

}
}
