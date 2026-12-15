#pragma once

#include <drogon/exports.h>
#include <drogon/HttpTypes.h>
#include <drogon/drogon_callbacks.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpRequest.h>
#include <drogon/security/SsrfGuard.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/EventLoop.h>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <future>
#include "drogon/HttpBinder.h"

#if defined(__has_include)
#if __cplusplus >= 202002L && __has_include(<semaphore>)
#define DROGON_HTTPCLIENT_SYNC_SEMAPHORE 1
#include <atomic>
#include <semaphore>
#endif
#endif

#ifdef __cpp_impl_coroutine
#include <drogon/utils/coroutine.h>
#endif

namespace drogon
{
class HttpClient;
using HttpClientPtr = std::shared_ptr<HttpClient>;
#ifdef __cpp_impl_coroutine
namespace internal
{
struct HttpRespAwaiter : public CallbackAwaiter<HttpResponsePtr>
{
    HttpRespAwaiter(HttpClient *client, HttpRequestPtr req, double timeout)
        : client_(client), req_(std::move(req)), timeout_(timeout)
    {
    }

    void await_suspend(std::coroutine_handle<> handle);

  private:
    HttpClient *client_;
    HttpRequestPtr req_;
    double timeout_;
};

}
#endif
#ifdef DROGON_HTTPCLIENT_SYNC_SEMAPHORE
namespace internal
{
struct SyncRequestState
{
    std::binary_semaphore done{0};
    std::atomic<bool> delivered{false};
    ReqResult result{ReqResult::NetworkFailure};
    HttpResponsePtr response;
};
}
#endif
class DROGON_EXPORT HttpClient : public ultrantor::NonCopyable
{
  public:
    virtual void sendRequest(const HttpRequestPtr &req,
                             const HttpReqCallback &callback,
                             double timeout = 0) = 0;
    virtual void sendRequest(const HttpRequestPtr &req,
                             HttpReqCallback &&callback,
                             double timeout = 0) = 0;
    std::pair<ReqResult, HttpResponsePtr> sendRequest(const HttpRequestPtr &req,
                                                      double timeout = 0)
    {
        assert(!getLoop()->isInLoopThread() &&
               "Deadlock detected! Calling a sync API from the same loop as "
               "the HTTP client processes on will deadlock the event loop");
#ifdef DROGON_HTTPCLIENT_SYNC_SEMAPHORE
        auto state = std::make_shared<internal::SyncRequestState>();
        sendRequest(
            req,
            [state](ReqResult r, const HttpResponsePtr &resp) {
                if (state->delivered.exchange(true,
                                              std::memory_order_acq_rel))
                    return;
                state->result = r;
                state->response = resp;
                state->done.release();
            },
            timeout);
        state->done.acquire();
        return {state->result, state->response};
#else
        std::promise<std::pair<ReqResult, HttpResponsePtr>> prom;
        auto f = prom.get_future();
        sendRequest(
            req,
            [&prom](ReqResult r, const HttpResponsePtr &resp) {
                prom.set_value({r, resp});
            },
            timeout);
        return f.get();
#endif
    }

#ifdef __cpp_impl_coroutine
    internal::HttpRespAwaiter sendRequestCoro(HttpRequestPtr req,
                                              double timeout = 0)
    {
        return internal::HttpRespAwaiter(this, std::move(req), timeout);
    }
#endif
    virtual void setSockOptCallback(std::function<void(int)> cb) = 0;
    virtual std::size_t requestsBufferSize() = 0;
    virtual std::size_t outstandingRequests() const = 0;
    virtual void setPipeliningDepth(size_t depth) = 0;
    virtual void enableCookies(bool flag = true) = 0;
    virtual void addCookie(const std::string &key,
                           const std::string &value) = 0;
    virtual void addCookie(const Cookie &cookie) = 0;
    virtual void addHeader(std::string field, const std::string &value) = 0;
    virtual void setUserAgent(const std::string &userAgent) = 0;
    static HttpClientPtr newHttpClient(const std::string &ip,
                                       uint16_t port,
                                       bool useSSL = false,
                                       ultrantor::EventLoop *loop = nullptr,
                                       bool validateCert = true);
    virtual ultrantor::EventLoop *getLoop() = 0;
    virtual size_t bytesSent() const = 0;
    virtual size_t bytesReceived() const = 0;

    virtual std::string host() const = 0;

    std::string getHost() const
    {
        return host();
    }

    virtual uint16_t port() const = 0;

    uint16_t getPort() const
    {
        return port();
    }

    virtual bool secure() const = 0;

    bool onDefaultPort() const
    {
        if (secure())
            return port() == 443;
        return port() == 80;
    }
    virtual void setCertPath(const std::string &cert,
                             const std::string &key) = 0;
    virtual void addSSLConfigs(
        const std::vector<std::pair<std::string, std::string>>
            &sslConfCmds) = 0;
    using StreamCallback =
        std::function<void(const char *data, size_t length)>;
    virtual void setStreamCallback(StreamCallback callback) = 0;
    virtual void setMaxIdleConnections(size_t maxIdle) = 0;
    virtual void setMaxPooledConnections(size_t maxTotal) = 0;
    virtual void setPoolIdleTimeout(std::chrono::seconds timeout) = 0;
    virtual void setMaxPooledBytes(size_t maxBytes) = 0;
    virtual void setMaxRetries(size_t maxRetries) = 0;
    virtual void setRetryNonIdempotent(bool allow) = 0;
    // Bound each TCP connect attempt (Happy Eyeballs candidates race
    // individually). 0 waits for the OS timeout. Default implementation
    // keeps a 10 second bound in HttpClientImpl.
    virtual void setConnectTimeout(double seconds)
    {
        (void)seconds;
    }
    virtual double connectTimeout() const
    {
        return 0.0;
    }
    virtual void setDnsCacheTimeout(size_t seconds) = 0;
    virtual void setSsrfPolicy(const security::SsrfPolicy &policy)
    {
        (void)policy;
    }
    virtual void disableSsrfGuard()
    {
    }
    virtual void setMaxInFlightRequests(size_t limit) = 0;
    virtual void setMaxResponseBodySize(size_t maxBytes) = 0;
    virtual void setHttp2Enabled(bool enabled = true) = 0;
    virtual bool isHttp2Enabled() const = 0;
    virtual void setConnectionSharing(bool enabled)
    {
        (void)enabled;
    }
    virtual bool connectionSharingEnabled() const
    {
        return false;
    }
    virtual void setHttp3Enabled(bool enabled = true)
    {
        (void)enabled;
    }
    virtual bool http3Enabled() const
    {
        return false;
    }
    virtual void setDnsCacheTtl(std::chrono::seconds ttl)
    {
        (void)ttl;
    }
    struct CircuitBreakerConfig
    {
        bool enabled{false};
        size_t failureThreshold{5};
        std::chrono::seconds cooldown{30};
    };
    virtual void setCircuitBreakerConfig(const CircuitBreakerConfig &config)
    {
        (void)config;
    }
    struct StreamDeadlineConfig
    {
        std::chrono::seconds maxDuration{0};
        std::chrono::seconds idleTimeout{0};
    };
    virtual void setStreamDeadlines(const StreamDeadlineConfig &config)
    {
        (void)config;
    }
    // Follow redirect responses (301/302/303/307/308) when enabled.
    // Disabled by default: when off, redirect responses are delivered
    // unchanged, exactly as before this API existed. When enabled, each
    // hop is a fresh request: through this client for a same-origin
    // target, or through an ephemeral client configured like this one
    // for a cross-origin target. The caller timeout applies per hop.
    // 301/302 turn POST into GET and preserve other methods, 303 turns
    // every method except HEAD into GET, and 307/308 preserve method
    // and body; a downgrade to GET drops the body. A relative Location
    // resolves against the current hop URL. Authorization and Cookie
    // values are stripped on cross-origin hops, and the SSRF policy is
    // inherited and rechecked per hop. Requests that cannot be
    // replayed (streaming bodies, file uploads, pass-through requests,
    // clients with a stream callback, and cross-origin targets of
    // proxy clients) are never followed: the redirect response is
    // delivered as-is, as are responses with a missing, empty, or
    // unparseable Location. Redirect loops and chains longer than
    // maxHops fail the request with ReqResult::NetworkFailure instead
    // of delivering the redirect response.
    virtual void setFollowRedirects(bool enabled = false, size_t maxHops = 5)
    {
        (void)enabled;
        (void)maxHops;
    }
    virtual bool followRedirectsEnabled() const
    {
        return false;
    }
    virtual size_t followRedirectMaxHops() const
    {
        return 0;
    }
    static HttpClientPtr newHttpClient(const std::string &hostString,
                                       ultrantor::EventLoop *loop = nullptr,
                                       bool validateCert = true);
    static HttpClientPtr newHttpClientWithProxy(
        const std::string &hostString,
        const std::string &proxyUrl,
        ultrantor::EventLoop *loop = nullptr,
        bool validateCert = true);

    virtual ~HttpClient()
    {
    }

  protected:
    HttpClient() = default;
};

#ifdef DROGON_HTTPCLIENT_SYNC_SEMAPHORE
#undef DROGON_HTTPCLIENT_SYNC_SEMAPHORE
#endif

#ifdef __cpp_impl_coroutine

class HttpException : public std::exception
{
  public:
    HttpException() = delete;

    explicit HttpException(ReqResult res)
        : resultCode_(res), message_(to_string_view(res))
    {
    }

    const char *what() const noexcept override
    {
        return message_.data();
    }

    ReqResult code() const
    {
        return resultCode_;
    }

  private:
    ReqResult resultCode_;
    std::string_view message_;
};

inline void internal::HttpRespAwaiter::await_suspend(
    std::coroutine_handle<> handle)
{
    assert(client_ != nullptr);
    assert(req_ != nullptr);
    client_->sendRequest(
        req_,
        [handle, this](ReqResult result, const HttpResponsePtr &resp) {
            if (result == ReqResult::Ok)
                setValue(resp);
            else
                setException(std::make_exception_ptr(HttpException(result)));
            handle.resume();
        },
        timeout_);
}
#endif

}
