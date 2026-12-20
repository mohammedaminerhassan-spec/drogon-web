#include <drogon/notify/ApnsNotifier.h>

#include <drogon/security/Jwt.h>
#include <ultrantor/utils/Logger.h>

#include <ctime>
#include <utility>

namespace drogon
{
namespace notify
{
namespace
{

void finish(NotificationCallback &callback, const NotificationResult &result)
{
    if (callback)
    {
        auto cb = std::move(callback);
        callback = {};
        cb(result);
    }
}

}

ApnsNotifier::ApnsNotifier(ApnsConfig config, HttpClientPtr client)
    : config_(std::move(config)), client_(std::move(client))
{
    if (config_.tokenRefreshAfterSeconds < 60)
        config_.tokenRefreshAfterSeconds = 60;
    if (config_.tokenRefreshAfterSeconds > 2700)
        config_.tokenRefreshAfterSeconds = 2700;
    if (!client_)
    {
        client_ = HttpClient::newHttpClient(endpointFor(config_.production));
    }
    if (client_)
        client_->setHttp2Enabled(true);
}

std::string ApnsNotifier::endpointFor(bool production)
{
    return production ? "https://api.push.apple.com"
                      : "https://api.sandbox.push.apple.com";
}

std::string ApnsNotifier::buildProviderToken(int64_t nowUnixSeconds,
                                             std::string &errorOut)
{
    if (config_.keyId.empty() || config_.teamId.empty() ||
        config_.privateKeyPem.empty())
    {
        errorOut = "APNs team id, key id, and private key are required";
        return {};
    }
    JsonValue claims(JsonValue::Type::Object);
    claims["iss"] = config_.teamId;
    claims["iat"] = JsonValue(nowUnixSeconds);
    const security::JwtKey key = security::JwtKey::fromPemPrivate(
        security::JwtAlgorithm::ES256, config_.privateKeyPem);
    const security::JwtEncodeResult encoded =
        security::encode(claims, key, config_.keyId);
    if (!encoded.ok)
    {
        errorOut = encoded.error.empty() ? "APNs token signing failed"
                                         : encoded.error;
        return {};
    }
    return encoded.token;
}

std::string ApnsNotifier::cachedProviderToken(int64_t nowUnixSeconds,
                                              std::string &errorOut)
{
    {
        std::lock_guard<std::mutex> lock(tokenMutex_);
        if (!cachedToken_.empty() &&
            nowUnixSeconds - cachedTokenIssuedAt_ <
                config_.tokenRefreshAfterSeconds)
        {
            return cachedToken_;
        }
    }
    std::string freshError;
    std::string token = buildProviderToken(nowUnixSeconds, freshError);
    if (token.empty())
    {
        errorOut = freshError;
        return {};
    }
    {
        std::lock_guard<std::mutex> lock(tokenMutex_);
        cachedToken_ = token;
        cachedTokenIssuedAt_ = nowUnixSeconds;
    }
    return token;
}

namespace
{
// Apple device tokens are hex strings. Validate the charset so a
// hostile token can never alter the request path ("/3/device/<token>")
// with '/', '?', '#', or control characters.
bool isValidDeviceToken(const std::string &token)
{
    if (token.empty() || token.size() > 256)
        return false;
    for (const char c : token)
    {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                        (c >= 'A' && c <= 'F');
        if (!ok)
            return false;
    }
    return true;
}
}  // namespace

bool ApnsNotifier::extractTarget(const NotificationMessage &message,
                                 std::string &deviceToken,
                                 JsonValue &bodyOut)
{
    const auto attrIt = message.attributes.find("deviceToken");
    if (attrIt != message.attributes.end() && !attrIt->second.empty())
        deviceToken = attrIt->second;
    bodyOut = message.payload;
    if (bodyOut.isObject() && bodyOut.isMember("deviceToken") &&
        bodyOut["deviceToken"].isString())
    {
        if (deviceToken.empty())
            deviceToken = bodyOut["deviceToken"].asString();
        bodyOut.removeMember("deviceToken");
    }
    if (deviceToken.empty() || !bodyOut.isObject())
        return false;
    if (!isValidDeviceToken(deviceToken))
    {
        deviceToken.clear();
        return false;
    }
    return true;
}

void ApnsNotifier::send(const NotificationMessage &message,
                        NotificationCallback callback)
{
    std::string deviceToken;
    JsonValue body;
    if (!extractTarget(message, deviceToken, body))
    {
        NotificationResult result;
        result.error = "APNs device token is missing or payload is not "
                       "an object";
        finish(callback, result);
        return;
    }
    if (config_.topic.empty() || !client_)
    {
        NotificationResult result;
        result.error = config_.topic.empty() ? "APNs topic is required"
                                             : "no APNs client";
        finish(callback, result);
        return;
    }

    std::string tokenError;
    const std::string token =
        cachedProviderToken(static_cast<int64_t>(std::time(nullptr)),
                            tokenError);
    if (token.empty())
    {
        NotificationResult result;
        result.error = tokenError.empty() ? "APNs token build failed"
                                          : tokenError;
        finish(callback, result);
        return;
    }

    auto request = HttpRequest::newHttpRequest();
    request->setMethod(Post);
    request->setPath("/3/device/" + deviceToken);
    request->setContentTypeString("application/json");
    request->addHeader("authorization", "bearer " + token);
    request->addHeader("apns-topic", config_.topic);
    if (!message.idempotencyKey.empty())
        request->addHeader("apns-collapse-id", message.idempotencyKey);
    const auto priorityIt = message.attributes.find("apnsPriority");
    if (priorityIt != message.attributes.end() &&
        !priorityIt->second.empty())
    {
        request->addHeader("apns-priority", priorityIt->second);
    }
    request->setBody(body.toJsonString());
    client_->sendRequest(
        request,
        [callback = std::move(callback)](
            ReqResult reqResult, const HttpResponsePtr &resp) mutable {
            NotificationResult result;
            result.ok = reqResult == ReqResult::Ok && resp &&
                        static_cast<int>(resp->statusCode()) >= 200 &&
                        static_cast<int>(resp->statusCode()) < 300;
            if (resp)
                result.statusCode = static_cast<int>(resp->statusCode());
            if (!result.ok)
            {
                result.error = "APNs send failed with status " +
                               std::to_string(result.statusCode);
                if (resp && !resp->getHeader("apns-id").empty())
                {
                    result.error.append(" apns-id=");
                    result.error.append(resp->getHeader("apns-id"));
                }
            }
            finish(callback, result);
        },
        config_.timeoutSeconds);
}

}
}
