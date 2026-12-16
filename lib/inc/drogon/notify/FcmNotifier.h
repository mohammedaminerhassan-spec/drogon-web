#pragma once

#include <drogon/HttpClient.h>
#include <drogon/notify/NotificationBus.h>
#include <drogon/security/Jwt.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace drogon
{
namespace notify
{

struct FcmConfig
{
    std::string projectId;
    std::string serviceAccountEmail;
    std::string privateKeyPem;
    security::JwtAlgorithm algorithm{security::JwtAlgorithm::RS256};
    std::string tokenEndpoint{"https://oauth2.googleapis.com/token"};
    std::string scope{"https://www.googleapis.com/auth/firebase.messaging"};
    std::string apiEndpoint{"https://fcm.googleapis.com"};
    double timeoutSeconds{10.0};
};
// enable_shared_from_this: the token-exchange and send callbacks are
// asynchronous and outlive the calling scope, so they capture a
// shared_ptr (via shared_from_this) to keep the notifier alive instead
// of a raw `this` that would dangle if the provider is destroyed mid
// fetch. Providers are held by shared_ptr (NotificationProviderPtr), so
// this is safe; a stack/raw-pointer FcmNotifier calling send() would
// misuse the async contract.
class DROGON_EXPORT FcmNotifier : public INotificationProvider,
                                  public std::enable_shared_from_this<FcmNotifier>
{
  public:
    explicit FcmNotifier(FcmConfig config, HttpClientPtr client = {});
    std::string name() const override
    {
        return "fcm";
    }
    void send(const NotificationMessage &message,
              NotificationCallback callback) override;
    std::string buildAssertion(int64_t nowUnixSeconds,
                               std::string &errorOut) const;
    static JsonValue buildMessageBody(const JsonValue &payload,
                                      std::string &errorOut);

  private:
    void ensureToken(const std::function<void(const std::string &)> &done);

    FcmConfig config_;
    HttpClientPtr client_;
    HttpClientPtr tokenClient_;
    mutable std::mutex tokenMutex_;
    std::string accessToken_;
    int64_t accessTokenExpiresAt_{0};
    bool tokenFetchInFlight_{false};
    std::vector<std::function<void(const std::string &)>> tokenWaiters_;
};

}
}
