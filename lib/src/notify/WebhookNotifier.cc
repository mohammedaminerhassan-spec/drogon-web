#include <drogon/notify/WebhookNotifier.h>

#include <drogon/utils/Utilities.h>
#include <trantor/net/EventLoop.h>
#include <trantor/utils/Logger.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <memory>
#include <utility>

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
        authority.find_first_of(" \t\r\n") != std::string_view::npos ||
        path.find_first_of(" \t\r\n") != std::string_view::npos)
    {
        return false;
    }
    clientHost = scheme + "://" + std::string(authority);
    return true;
}

int64_t nowUnixSeconds()
{
    return static_cast<int64_t>(std::time(nullptr));
}

struct AttemptState
{
    WebhookConfig config;
    HttpClientPtr client;
    std::string clientHost;
    std::string path;
    std::string body;
    int64_t timestamp{0};
    size_t attempt{0};
    NotificationCallback callback;
};

void deliver(AttemptState &state, const NotificationResult &result)
{
    if (state.callback)
    {
        auto callback = std::move(state.callback);
        state.callback = {};
        callback(result);
    }
}

}

WebhookNotifier::WebhookNotifier(WebhookConfig config, HttpClientPtr client)
    : config_(std::move(config)), client_(std::move(client))
{
    if (config_.maxAttempts == 0)
        config_.maxAttempts = 1;
}

std::string WebhookNotifier::buildBody(const NotificationMessage &message,
                                       int64_t timestamp)
{
    JsonValue envelope(JsonValue::Type::Object);
    envelope["subject"] = message.subject;
    envelope["timestamp"] = JsonValue(timestamp);
    if (!message.idempotencyKey.empty())
        envelope["idempotencyKey"] = message.idempotencyKey;
    envelope["payload"] = message.payload;
    return envelope.toJsonString();
}

std::string WebhookNotifier::signatureFor(const std::string &secret,
                                          int64_t timestamp,
                                          const std::string &body)
{
    std::string signedText = std::to_string(timestamp);
    signedText.push_back('.');
    signedText.append(body);
    std::string hex = utils::hmacSha256Hex(secret, signedText);
    for (char &ch : hex)
    {
        if (ch >= 'A' && ch <= 'F')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return hex;
}

void WebhookNotifier::send(const NotificationMessage &message,
                           NotificationCallback callback)
{
    auto state = std::make_shared<AttemptState>();
    state->config = config_;
    state->timestamp = nowUnixSeconds();
    state->body = buildBody(message, state->timestamp);
    state->callback = std::move(callback);

    std::string clientHost;
    std::string path;
    if (!parseEndpoint(config_.endpoint, clientHost, path))
    {
        NotificationResult result;
        result.error = "invalid webhook endpoint";
        deliver(*state, result);
        return;
    }
    state->clientHost = clientHost;
    state->path = std::move(path);
    state->client = client_;
    if (!state->client)
        state->client = HttpClient::newHttpClient(state->clientHost);
    if (!state->client)
    {
        NotificationResult result;
        result.error = "no HTTP client available";
        deliver(*state, result);
        return;
    }

    auto step = std::make_shared<std::function<void()>>();
    *step = [state, step]() mutable {
        auto request = HttpRequest::newHttpRequest();
        request->setMethod(Post);
        request->setPath(state->path);
        request->setContentTypeString("application/json");
        request->addHeader("x-drogon-notification-timestamp",
                           std::to_string(state->timestamp));
        if (!state->config.secret.empty())
        {
            request->addHeader(
                "x-drogon-notification-signature",
                "sha256=" + signatureFor(state->config.secret,
                                         state->timestamp,
                                         state->body));
        }
        request->setBody(state->body);
        ++state->attempt;
        state->client->sendRequest(
            request,
            [state, step](ReqResult reqResult,
                          const HttpResponsePtr &resp) mutable {
                NotificationResult result;
                result.ok = reqResult == ReqResult::Ok && resp &&
                            static_cast<int>(resp->statusCode()) >= 200 &&
                            static_cast<int>(resp->statusCode()) < 300;
                if (resp)
                    result.statusCode =
                        static_cast<int>(resp->statusCode());
                if (!result.ok)
                {
                    result.error =
                        "webhook delivery failed with status " +
                        std::to_string(result.statusCode);
                }
                const bool retryable =
                    reqResult != ReqResult::Ok || result.statusCode == 429 ||
                    result.statusCode >= 500;
                if (!result.ok && retryable &&
                    state->attempt < state->config.maxAttempts)
                {
                    double backoff = state->config.initialBackoffSeconds;
                    for (size_t i = 1; i < state->attempt; ++i)
                        backoff *= 2.0;
                    if (backoff > state->config.maxBackoffSeconds)
                        backoff = state->config.maxBackoffSeconds;
                    if (backoff < 0.0)
                        backoff = 0.0;
                    auto *loop = state->client->getLoop();
                    if (loop)
                    {
                        loop->runAfter(backoff, [step]() mutable { (*step)(); });
                        return;
                    }
                    LOG_WARN << "WebhookNotifier: no loop for retry delay";
                }
                deliver(*state, result);
            },
            state->config.timeoutSeconds);
    };
    (*step)();
}

}
}
