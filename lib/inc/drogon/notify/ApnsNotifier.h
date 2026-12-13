#pragma once

#include <drogon/HttpClient.h>
#include <drogon/notify/NotificationBus.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace drogon
{
namespace notify
{

struct ApnsConfig
{
    std::string teamId;
    std::string keyId;
    std::string privateKeyPem;
    std::string topic;
    bool production{true};
    int64_t tokenRefreshAfterSeconds{2400};
    double timeoutSeconds{10.0};
};
class DROGON_EXPORT ApnsNotifier : public INotificationProvider
{
  public:
    explicit ApnsNotifier(ApnsConfig config, HttpClientPtr client = {});
    std::string name() const override
    {
        return "apns";
    }
    void send(const NotificationMessage &message,
              NotificationCallback callback) override;

    std::string buildProviderToken(int64_t nowUnixSeconds,
                                   std::string &errorOut);
    std::string cachedProviderToken(int64_t nowUnixSeconds,
                                    std::string &errorOut);
    static std::string endpointFor(bool production);
    static bool extractTarget(const NotificationMessage &message,
                              std::string &deviceToken,
                              JsonValue &bodyOut);

  private:
    ApnsConfig config_;
    HttpClientPtr client_;
    mutable std::mutex tokenMutex_;
    std::string cachedToken_;
    int64_t cachedTokenIssuedAt_{0};
};

}
}
