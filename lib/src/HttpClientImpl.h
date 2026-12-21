#pragma once

// drogon's HttpClient is a binding over ultrantor::http::HttpClient:
// ultrantor owns the HTTP/1.1 client wire protocol (request serialization,
// response parsing, keep-alive); this class only maps drogon's request and
// response objects onto it.

#include <drogon/Cookie.h>
#include <drogon/HttpClient.h>
#include <ultrantor/http/HttpClient.h>
#include <ultrantor/http2/Http2Client.h>
#include <ultrantor/http3/Http3Client.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/net/Resolver.h>
#include <ultrantor/net/TcpClient.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace drogon
{
class HttpClientImpl;
using HttpClientImplPtr = std::shared_ptr<HttpClientImpl>;

class HttpClientImpl final : public HttpClient,
                             public std::enable_shared_from_this<HttpClientImpl>
{
  public:
    HttpClientImpl(ultrantor::EventLoop *loop,
                   const ultrantor::InetAddress &addr,
                   bool useSSL = false,
                   bool validateCert = true);
    HttpClientImpl(ultrantor::EventLoop *loop,
                   const std::string &hostString,
                   bool validateCert = true);
    HttpClientImpl(ultrantor::EventLoop *loop,
                   const std::string &hostString,
                   const std::string &proxyUrl,
                   bool validateCert);
    ~HttpClientImpl() override;

    void sendRequest(const HttpRequestPtr &req,
                     const HttpReqCallback &callback,
                     double timeout = 0) override;
    void sendRequest(const HttpRequestPtr &req,
                     HttpReqCallback &&callback,
                     double timeout = 0) override;

    ultrantor::EventLoop *getLoop() override
    {
        return loop_;
    }

    void setPipeliningDepth(size_t depth) override;
    void enableCookies(bool flag = true) override;
    void addCookie(const std::string &key, const std::string &value) override;
    void addCookie(const Cookie &cookie) override;
    void addHeader(std::string field, const std::string &value) override;

    size_t bytesSent() const override
    {
        return bytesSent_.load(std::memory_order_relaxed);
    }
    size_t bytesReceived() const override
    {
        return bytesReceived_.load(std::memory_order_relaxed);
    }

    void setUserAgent(const std::string &userAgent) override;

    uint16_t port() const override
    {
        return port_;
    }

    std::string host() const override
    {
        return host_;
    }

    bool secure() const override
    {
        return useSSL_;
    }

    void setCertPath(const std::string &cert, const std::string &key) override;
    void addSSLConfigs(const std::vector<std::pair<std::string, std::string>>
                           &sslConfCmds) override;
    void setStreamCallback(StreamCallback callback) override;
    void setMaxIdleConnections(size_t maxIdle) override;
    void setMaxPooledConnections(size_t maxTotal) override;
    void setPoolIdleTimeout(std::chrono::seconds timeout) override;
    void setMaxPooledBytes(size_t maxBytes) override;
    void setMaxRetries(size_t maxRetries) override;
    void setRetryNonIdempotent(bool allow) override;
    void setConnectTimeout(double seconds) override;
    double connectTimeout() const override;
    void setDnsCacheTimeout(size_t seconds) override;
    void setMaxInFlightRequests(size_t limit) override;
    void setMaxResponseBodySize(size_t maxBytes) override;
    void setHttp2Enabled(bool enabled = true) override;
    bool isHttp2Enabled() const override
    {
        return http2Enabled_;
    }
    void setHttp3Enabled(bool enabled = true) override;
    bool http3Enabled() const override
    {
        return http3Enabled_;
    }
    void setFollowRedirects(bool enabled = false, size_t maxHops = 5) override;
    bool followRedirectsEnabled() const override
    {
        return followRedirects_;
    }
    size_t followRedirectMaxHops() const override
    {
        return followRedirectMaxHops_;
    }
    void setSockOptCallback(std::function<void(int)> cb) override;

    std::size_t outstandingRequests() const override
    {
        return outstanding_.load(std::memory_order_relaxed);
    }

    std::size_t requestsBufferSize() override
    {
        return outstanding_.load(std::memory_order_relaxed);
    }

  private:
    struct PendingRequest
    {
        HttpRequestPtr req;
        HttpReqCallback callback;
        double timeout{0};
        size_t redirectHops{0};
    };

    void sendRequestInLoop(PendingRequest pending);
    bool ensureResolved();
    void ensureHttp1Client();
    void ensureH2Client();
    void onH2Disconnected();
    void ensureH3Client();
    ultrantor::http::HttpClientRequest buildUreq(const PendingRequest &pending);
    void onResponse(PendingRequest pending,
                    ultrantor::http::ClientError err,
                    const ultrantor::http::HttpResponseView *resp);

    ultrantor::EventLoop *loop_;
    std::string host_;
    uint16_t port_{80};
    bool useSSL_{false};
    bool validateCert_{true};
    ultrantor::InetAddress serverAddr_;
    bool addrKnown_{false};

    // Loop-thread state.
    std::shared_ptr<ultrantor::http::HttpClient> client_;
    std::shared_ptr<ultrantor::Resolver> resolver_;
    std::deque<PendingRequest> waitingForResolve_;
    bool resolving_{false};
    bool http2Enabled_{false};
    bool http3Enabled_{false};
    bool h2Unavailable_{false};
    bool h2Connecting_{false};
    std::shared_ptr<ultrantor::TcpClient> h2TcpClient_;
    std::shared_ptr<ultrantor::http2::Http2ClientSession> h2Session_;
    std::deque<PendingRequest> waitingForH2_;
    std::shared_ptr<ultrantor::http3::Http3Client> h3Client_;

    std::atomic<size_t> bytesSent_{0};
    std::atomic<size_t> bytesReceived_{0};
    std::atomic<size_t> outstanding_{0};

    std::mutex mutex_;
    std::vector<std::pair<std::string, std::string>> defaultHeaders_;
    std::string userAgent_;
    std::unordered_map<std::string, Cookie> cookies_;
    bool cookiesEnabled_{false};
    std::string certPath_;
    std::string keyPath_;
    std::vector<std::pair<std::string, std::string>> sslConfCmds_;
    StreamCallback streamCallback_;
    bool followRedirects_{false};
    size_t followRedirectMaxHops_{5};
    double connectTimeout_{0};
    size_t maxResponseBodySize_{0};
    std::function<void(int)> sockOptCallback_;
};
}  // namespace drogon
