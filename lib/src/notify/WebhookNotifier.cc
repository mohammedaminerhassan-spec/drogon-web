#include <drogon/notify/WebhookNotifier.h>

#include <drogon/utils/Utilities.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/Logger.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <exception>
#include <functional>
#include <memory>
#include <random>
#include <stdexcept>
#include <thread>
#include <utility>

#if defined(__has_include)
#if __has_include(<openssl/evp.h>) && __has_include(<openssl/crypto.h>) && \
    __has_include(<openssl/core_names.h>)
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#if defined(OPENSSL_VERSION_NUMBER) && \
    OPENSSL_VERSION_NUMBER >= 0x30000000L
#define DROGON_WEBHOOK_HAVE_OPENSSL_EVP_MAC 1
#endif
#endif
#endif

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

std::string hmacSha256HexOverViews(const std::string &secret,
                                   std::string_view part1,
                                   std::string_view part2)
{
#if defined(DROGON_WEBHOOK_HAVE_OPENSSL_EVP_MAC)
    using MacPtr = std::unique_ptr<EVP_MAC, decltype(&EVP_MAC_free)>;
    using CtxPtr =
        std::unique_ptr<EVP_MAC_CTX, decltype(&EVP_MAC_CTX_free)>;
    MacPtr mac(EVP_MAC_fetch(nullptr, "HMAC", nullptr), &EVP_MAC_free);
    CtxPtr ctx(mac ? EVP_MAC_CTX_new(mac.get()) : nullptr,
               &EVP_MAC_CTX_free);
    if (!ctx)
    {
        throw std::runtime_error(
            "webhook signature: failed to create HMAC context");
    }
    const char *digestName = "SHA256";
    const OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(
            OSSL_MAC_PARAM_DIGEST, const_cast<char *>(digestName), 0),
        OSSL_PARAM_construct_end()};
    unsigned char out[EVP_MAX_MD_SIZE];
    size_t outLen = 0;
    const unsigned char *keyData =
        reinterpret_cast<const unsigned char *>(
            secret.empty() ? "" : secret.data());
    if (EVP_MAC_init(ctx.get(), keyData, secret.size(), params) != 1 ||
        EVP_MAC_update(ctx.get(),
                       reinterpret_cast<const unsigned char *>(part1.data()),
                       part1.size()) != 1 ||
        EVP_MAC_update(ctx.get(),
                       reinterpret_cast<const unsigned char *>(part2.data()),
                       part2.size()) != 1 ||
        EVP_MAC_final(ctx.get(), out, &outLen, sizeof(out)) != 1)
    {
        throw std::runtime_error("webhook signature: HMAC failed");
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(outLen * 2);
    for (size_t i = 0; i < outLen; ++i)
    {
        hex.push_back(kHex[(out[i] >> 4) & 0xF]);
        hex.push_back(kHex[out[i] & 0xF]);
    }
    return hex;
#else
    std::string signedText;
    signedText.reserve(part1.size() + part2.size());
    signedText.append(part1);
    signedText.append(part2);
    return utils::hmacSha256Hex(secret, signedText);
#endif
}

struct AttemptState
{
    WebhookConfig config;
    HttpClientPtr client;
    std::string clientHost;
    std::string path;
    std::string body;
    std::string signature;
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
    if (!client_)
    {
        std::string clientHost;
        std::string path;
        if (parseEndpoint(config_.endpoint, clientHost, path))
        {
            try
            {
                client_ = HttpClient::newHttpClient(clientHost);
            }
            catch (const std::exception &)
            {
                client_ = nullptr;
            }
        }
    }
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
    std::string prefix = std::to_string(timestamp);
    prefix.push_back('.');
    return hmacSha256HexOverViews(secret, prefix, body);
}

void WebhookNotifier::send(const NotificationMessage &message,
                           NotificationCallback callback)
{
    auto state = std::make_shared<AttemptState>();
    state->config = config_;
    state->timestamp = nowUnixSeconds();
    state->body = buildBody(message, state->timestamp);
    if (!config_.secret.empty())
        state->signature =
            signatureFor(config_.secret, state->timestamp, state->body);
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
            request->addHeader("x-drogon-notification-signature",
                               "sha256=" + state->signature);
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
                    // Jitter +/-25% so many webhooks failing at once do
                    // not retry in lockstep (a thundering herd on the
                    // recovering endpoint). thread_local RNG keeps the
                    // per-thread stream independent.
                    {
                        thread_local std::mt19937_64 rng(
                            std::random_device{}() ^
                            (std::hash<std::thread::id>{}(
                                 std::this_thread::get_id())
                             << 32));
                        std::uniform_real_distribution<double> jitter(
                            0.75, 1.25);
                        backoff *= jitter(rng);
                    }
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
