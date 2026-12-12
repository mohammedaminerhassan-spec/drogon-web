#pragma once

#include <drogon/exports.h>
#include <drogon/HttpTypes.h>
#include <drogon/drogon_callbacks.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpRequest.h>
#include <trantor/utils/NonCopyable.h>
#include <trantor/net/EventLoop.h>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <future>
#include "drogon/HttpBinder.h"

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
class DROGON_EXPORT HttpClient : public trantor::NonCopyable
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
        std::promise<std::pair<ReqResult, HttpResponsePtr>> prom;
        auto f = prom.get_future();
        sendRequest(
            req,
            [&prom](ReqResult r, const HttpResponsePtr &resp) {
                prom.set_value({r, resp});
            },
            timeout);
        return f.get();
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
                                       trantor::EventLoop *loop = nullptr,
                                       bool validateCert = true);
    virtual trantor::EventLoop *getLoop() = 0;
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

    /// Callback invoked with each downloaded body chunk while a
    /// response is streaming in. See setStreamCallback().
    using StreamCallback =
        std::function<void(const char *data, size_t length)>;

    /**
     * @brief Enable incremental streaming download for responses.
     *
     * When set, each response body chunk (as parsed: de-chunked for
     * chunked encoding, content-length framed otherwise) is delivered
     * to the callback on the client's event loop as soon as it is
     * parsed, instead of being buffered whole. Delivered bytes are
     * drained from the parser, so memory stays bounded by roughly one
     * receive batch regardless of body size. The final completion
     * callback still fires with the full headers/status, but with an
     * empty body (everything was streamed) and without content
     * decoding: gzip/brotli/zstd bodies are delivered still-encoded.
     * Errors after streaming has started are reported through the
     * completion callback; already-delivered bytes are not retracted.
     * The callback runs on the loop thread and there is no read
     * backpressure signal: keep it fast or hand off to your own queue.
     * Passing an empty callback restores buffered delivery.
     */
    virtual void setStreamCallback(StreamCallback callback) = 0;

    /**
     * @brief Connection pool sizing (per HttpClient instance).
     *
     * Connections are pooled per endpoint identity (resolved
     * host/IP, port, TLS on/off, proxy target). A connection returns
     * to the pool only after its response was fully consumed and the
     * response permits reuse (not `Connection: close`, not HTTP/1.0
     * without keep-alive). Reuse also reuses the established TLS
     * session, avoiding a fresh handshake.
     * @param maxIdle Idle connections retained per endpoint key.
     * Default 4. 0 closes every connection after its response.
     */
    virtual void setMaxIdleConnections(size_t maxIdle) = 0;
    /**
     * @brief Hard cap on pooled + active connections per instance.
     * Bounds pool growth; requests beyond the cap wait in the
     * existing internal queue. Default 8. Values < 1 are clamped to 1.
     */
    virtual void setMaxPooledConnections(size_t maxTotal) = 0;
    /**
     * @brief Idle pooled connections are closed after this duration.
     * Default 60s. 0 disables idle retention (same as
     * setMaxIdleConnections(0)).
     */
    virtual void setPoolIdleTimeout(std::chrono::seconds timeout) = 0;

    /**
     * @brief Automatic retry for failed requests (default 0 = off,
     * preserving historical behavior).
     *
     * A request is retried only when ALL of the following hold:
     * the failure happened before any response bytes were received
     * (connect/DNS/TLS handshake failure, or connection loss before
     * the response started), the result is retryable
     * (BadServerAddress, HandshakeError or NetworkFailure), and the
     * method is idempotent (GET/HEAD/PUT/DELETE/OPTIONS) unless
     * setRetryNonIdempotent(true) was called. Retries never happen
     * after response start, on BadResponse, InvalidCertificate,
     * EncryptionFailure or Timeout. Backoff is exponential
     * (200ms doubling, capped at 5s) with equal jitter, scheduled on
     * the event loop (never sleeping the loop). A per-request
     * `timeout` passed to sendRequest() spans all attempts.
     * Independently of this setting, a request sent on a reused
     * pooled connection that dies before any response bytes arrive
     * is resent once on a fresh connection for idempotent methods:
     * the pooled connection was already dead, so the request never
     * reached the server (stale-connection recovery).
     */
    virtual void setMaxRetries(size_t maxRetries) = 0;
    /// Allow configured retries for non-idempotent methods too.
    /// Default false.
    virtual void setRetryNonIdempotent(bool allow) = 0;

    /**
     * @brief TTL (seconds) of the resolver DNS cache used by this
     * client. Both trantor resolvers cache positive results globally
     * with this TTL (0 = cache forever). Default 600 (unchanged
     * historical behavior). Applies from the next resolution after
     * the call.
     */
    virtual void setDnsCacheTimeout(size_t seconds) = 0;

    /**
     * @brief Maximum simultaneously outstanding requests for this
     * client (its single endpoint). Default 0 = unlimited
     * (historical behavior: excess requests queue internally).
     * When limited, a request submitted at the limit fails fast:
     * its callback is invoked immediately on the loop with
     * ReqResult::NetworkFailure and no request is sent.
     */
    virtual void setMaxInFlightRequests(size_t limit) = 0;
    static HttpClientPtr newHttpClient(const std::string &hostString,
                                       trantor::EventLoop *loop = nullptr,
                                       bool validateCert = true);
    static HttpClientPtr newHttpClientWithProxy(
        const std::string &hostString,
        const std::string &proxyUrl,
        trantor::EventLoop *loop = nullptr,
        bool validateCert = true);

    virtual ~HttpClient()
    {
    }

  protected:
    HttpClient() = default;
};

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
