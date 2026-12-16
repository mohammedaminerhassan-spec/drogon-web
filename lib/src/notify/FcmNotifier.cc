#include <drogon/notify/FcmNotifier.h>

#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>

#include <chrono>
#include <ctime>
#include <utility>
#include <vector>

namespace drogon
{
namespace notify
{
namespace
{

bool parseEndpoint(const std::string &endpoint,
                   std::string &clientHost,
                   std::string &path)
{
    std::string_view rest;
    std::string scheme;
    if (endpoint.compare(0, 7, "http://") == 0)
    {
        scheme = "http";
        rest = std::string_view(endpoint).substr(7);
    }
    else if (endpoint.compare(0, 8, "https://") == 0)
    {
        scheme = "https";
        rest = std::string_view(endpoint).substr(8);
    }
    else
    {
        return false;
    }
    if (rest.empty())
        return false;
    const size_t slash = rest.find('/');
    std::string_view authority = rest;
    path = "/";
    if (slash != std::string_view::npos)
    {
        authority = rest.substr(0, slash);
        path.assign(rest.substr(slash));
    }
    if (authority.empty() ||
        authority.find('@') != std::string_view::npos ||
        authority.find_first_of(" \t\r\n") != std::string_view::npos)
    {
        return false;
    }
    clientHost = scheme + "://" + std::string(authority);
    return true;
}

int64_t nowSeconds()
{
    return static_cast<int64_t>(std::time(nullptr));
}

void finish(NotificationCallback &callback, NotificationResult result)
{
    if (callback)
    {
        auto cb = std::move(callback);
        callback = {};
        cb(result);
    }
}

}

FcmNotifier::FcmNotifier(FcmConfig config, HttpClientPtr client)
    : config_(std::move(config)), client_(std::move(client))
{
    const bool suppliedClient = client_ != nullptr;
    if (!client_)
    {
        std::string host;
        std::string path;
        if (parseEndpoint(config_.apiEndpoint, host, path))
            client_ = HttpClient::newHttpClient(host);
    }
    if (suppliedClient)
    {
        tokenClient_ = client_;
    }
    else
    {
        std::string host;
        std::string path;
        if (parseEndpoint(config_.tokenEndpoint, host, path))
            tokenClient_ = HttpClient::newHttpClient(host);
    }
}

std::string FcmNotifier::buildAssertion(int64_t nowUnixSeconds,
                                        std::string &errorOut) const
{
    if (config_.serviceAccountEmail.empty() ||
        config_.privateKeyPem.empty())
    {
        errorOut = "service account email and private key are required";
        return {};
    }
    if (config_.projectId.empty())
    {
        errorOut = "FCM project id is required";
        return {};
    }
    JsonValue claims(JsonValue::Type::Object);
    claims["iss"] = config_.serviceAccountEmail;
    claims["scope"] = config_.scope;
    claims["aud"] = config_.tokenEndpoint;
    claims["iat"] = JsonValue(nowUnixSeconds);
    claims["exp"] = JsonValue(nowUnixSeconds + 3600);

    const security::JwtKey key =
        security::JwtKey::fromPemPrivate(config_.algorithm,
                                         config_.privateKeyPem);
    const security::JwtEncodeResult encoded = security::encode(claims, key);
    if (!encoded.ok)
    {
        errorOut = encoded.error.empty() ? "JWT assertion signing failed"
                                         : encoded.error;
        return {};
    }
    return encoded.token;
}

JsonValue FcmNotifier::buildMessageBody(const JsonValue &payload,
                                        std::string &errorOut)
{
    JsonValue body(JsonValue::Type::Object);
    if (!payload.isObject())
    {
        errorOut = "FCM payload must be a JSON object";
        return body;
    }
    if (payload.isMember("message") && payload["message"].isObject())
    {
        body["message"] = payload["message"];
        return body;
    }
    JsonValue message(JsonValue::Type::Object);
    bool hasTarget = false;
    if (payload.isMember("token") && payload["token"].isString())
    {
        message["token"] = payload["token"];
        hasTarget = true;
    }
    if (payload.isMember("topic") && payload["topic"].isString())
    {
        message["topic"] = payload["topic"];
        hasTarget = true;
    }
    if (!hasTarget)
    {
        errorOut = "FCM payload needs message, token, or topic";
        return body;
    }
    for (const auto &kv : payload.members())
    {
        if (kv.first == "token" || kv.first == "topic" ||
            kv.first == "message")
            continue;
        message[kv.first] = kv.second;
    }
    body["message"] = std::move(message);
    return body;
}

void FcmNotifier::ensureToken(
    const std::function<void(const std::string &)> &done)
{
    bool startFetch = false;
    std::string cached;
    {
        std::lock_guard<std::mutex> lock(tokenMutex_);
        if (!accessToken_.empty() &&
            accessTokenExpiresAt_ > nowSeconds() + 60)
        {
            cached = accessToken_;
        }
        else
        {
            tokenWaiters_.push_back(done);
            if (!tokenFetchInFlight_)
            {
                tokenFetchInFlight_ = true;
                startFetch = true;
            }
        }
    }
    if (!cached.empty())
    {
        done(cached);
        return;
    }
    if (!startFetch)
        return;

    // Keep the notifier alive for the whole async token exchange by
    // capturing a shared_ptr instead of a raw `this` (which would
    // dangle if the provider is destroyed while the request is in
    // flight).
    auto self = shared_from_this();
    auto completeAll = [self](const std::string &token,
                              int64_t expiresAt) {
        std::vector<std::function<void(const std::string &)>> waiters;
        {
            std::lock_guard<std::mutex> lock(self->tokenMutex_);
            if (!token.empty())
            {
                self->accessToken_ = token;
                self->accessTokenExpiresAt_ = expiresAt;
            }
            else
            {
                self->accessToken_.clear();
                self->accessTokenExpiresAt_ = 0;
            }
            self->tokenFetchInFlight_ = false;
            waiters = std::move(self->tokenWaiters_);
            self->tokenWaiters_.clear();
        }
        for (auto &waiter : waiters)
            waiter(token);
    };

    std::string error;
    const std::string assertion = buildAssertion(nowSeconds(), error);
    if (assertion.empty() || !tokenClient_)
    {
        if (error.empty())
            error = "no token endpoint client";
        LOG_ERROR << "FcmNotifier: " << error;
        completeAll({}, 0);
        return;
    }

    std::string tokenPath = "/";
    {
        std::string host;
        parseEndpoint(config_.tokenEndpoint, host, tokenPath);
    }
    auto request = HttpRequest::newHttpRequest();
    request->setMethod(Post);
    request->setPath(tokenPath);
    request->setContentTypeString("application/x-www-form-urlencoded");
    std::string bodyText =
        "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer"
        "&assertion=";
    bodyText.append(assertion);
    request->setBody(std::move(bodyText));
    tokenClient_->sendRequest(
        request,
        [completeAll](ReqResult result,
                      const HttpResponsePtr &resp) mutable {
            std::string token;
            int64_t expiresAt = 0;
            if (result == ReqResult::Ok && resp &&
                static_cast<int>(resp->statusCode()) >= 200 &&
                static_cast<int>(resp->statusCode()) < 300)
            {
                JsonValue parsed;
                std::string parseError;
                if (JsonValue::tryParse(resp->getBody(), parsed,
                                        &parseError) &&
                    parsed.isObject() && parsed.isMember("access_token") &&
                    parsed["access_token"].isString())
                {
                    token = parsed["access_token"].asString();
                    int64_t lifetime = 3600;
                    if (parsed.isMember("expires_in") &&
                        parsed["expires_in"].isNumeric())
                    {
                        lifetime = parsed["expires_in"].asInt64();
                        if (lifetime <= 0)
                            lifetime = 3600;
                    }
                    expiresAt = nowSeconds() + lifetime;
                }
                else
                {
                    LOG_ERROR << "FcmNotifier: token response missing "
                                 "access_token";
                }
            }
            else
            {
                LOG_WARN << "FcmNotifier: token exchange failed";
            }
            completeAll(token, expiresAt);
        },
        config_.timeoutSeconds);
}

void FcmNotifier::send(const NotificationMessage &message,
                       NotificationCallback callback)
{
    std::string buildError;
    JsonValue body = buildMessageBody(message.payload, buildError);
    if (!buildError.empty() || !client_)
    {
        NotificationResult result;
        result.error = buildError.empty() ? "no FCM client" : buildError;
        finish(callback, result);
        return;
    }

    // Capture a shared_ptr (not `this`) so the notifier stays alive
    // across the async token exchange + send; a raw `this` would dangle
    // if the provider is destroyed mid-flight.
    auto self = shared_from_this();
    ensureToken([self, body = std::move(body), callback = std::move(callback)](
                    const std::string &accessToken) mutable {
        NotificationCallback done = std::move(callback);
        if (accessToken.empty())
        {
            NotificationResult result;
            result.error = "access token exchange failed";
            finish(done, result);
            return;
        }
        std::string apiPath = "/v1/projects/" + self->config_.projectId +
                              "/messages:send";
        auto request = HttpRequest::newHttpRequest();
        request->setMethod(Post);
        request->setPath(apiPath);
        request->setContentTypeString("application/json");
        request->addHeader("authorization", "Bearer " + accessToken);
        request->setBody(body.toJsonString());
        self->client_->sendRequest(
            request,
            [done](ReqResult reqResult,
                   const HttpResponsePtr &resp) mutable {
                NotificationResult result;
                result.ok = reqResult == ReqResult::Ok && resp &&
                            static_cast<int>(resp->statusCode()) >= 200 &&
                            static_cast<int>(resp->statusCode()) < 300;
                if (resp)
                    result.statusCode = static_cast<int>(resp->statusCode());
                if (!result.ok)
                    result.error = "FCM send failed with status " +
                                   std::to_string(result.statusCode);
                finish(done, result);
            },
            self->config_.timeoutSeconds);
    });
}

}
}
