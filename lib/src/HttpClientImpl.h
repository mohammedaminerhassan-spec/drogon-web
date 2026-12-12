#pragma once

#include <drogon/Cookie.h>
#include <drogon/HttpClient.h>
#include <trantor/net/EventLoop.h>
#include <trantor/net/Resolver.h>
#include <trantor/net/TcpClient.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <functional>
#include <future>
#include <list>
#include <mutex>
#include <optional>
#include <queue>
#include <utility>
#include <vector>
#include <chrono>
#include "impl_forwards.h"

namespace drogon
{
class HttpClientImpl final : public HttpClient,
                             public std::enable_shared_from_this<HttpClientImpl>
{
  public:
    HttpClientImpl(trantor::EventLoop *loop,
                   const trantor::InetAddress &addr,
                   bool useSSL = false,
                   bool validateCert = true);
    HttpClientImpl(trantor::EventLoop *loop,
                   const std::string &hostString,
                   bool validateCert = true);
    HttpClientImpl(trantor::EventLoop *loop,
                   const std::string &hostString,
                   const std::string &proxyUrl,
                   bool validateCert);
    void sendRequest(const HttpRequestPtr &req,
                     const HttpReqCallback &callback,
                     double timeout = 0) override;
    void sendRequest(const HttpRequestPtr &req,
                     HttpReqCallback &&callback,
                     double timeout = 0) override;

    trantor::EventLoop *getLoop() override
    {
        return loop_;
    }

    void setPipeliningDepth(size_t depth) override
    {
        pipeliningDepth_ = depth;
    }

    ~HttpClientImpl();

    void enableCookies(bool flag = true) override
    {
        enableCookies_ = flag;
    }

    void addCookie(const std::string &key, const std::string &value) override
    {
        validCookies_.emplace_back(Cookie(key, value));
    }

    void addCookie(const Cookie &cookie) override
    {
        validCookies_.emplace_back(cookie);
    }

    void addHeader(std::string field, const std::string &value) override
    {
        std::transform(field.begin(),
                       field.end(),
                       field.begin(),
                       [](unsigned char c) { return tolower(c); });
        headers_[std::move(field)] = value;
    }

    size_t bytesSent() const override
    {
        return bytesSent_;
    }

    size_t bytesReceived() const override
    {
        return bytesReceived_;
    }

    void setUserAgent(const std::string &userAgent) override
    {
        userAgent_ = userAgent;
    }

    uint16_t port() const override
    {
        return serverAddr_.toPort();
    }

    std::string host() const override
    {
        if (domain_.empty())
            return serverAddr_.toIp();
        return domain_;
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
    void setMaxRetries(size_t maxRetries) override;
    void setRetryNonIdempotent(bool allow) override;
    void setDnsCacheTimeout(size_t seconds) override;
    void setMaxInFlightRequests(size_t limit) override;

    void setSockOptCallback(std::function<void(int)> cb) override
    {
        sockOptCallback_ = std::move(cb);
    }

    std::size_t outstandingRequests() const override
    {
        return outstandingRequests_.load(std::memory_order_relaxed);
    }

    std::size_t requestsBufferSize() override
    {
        return requestsBufferSize_.load(std::memory_order_relaxed);
    }

    struct PendingRequest
    {
        HttpRequestPtr req;
        HttpReqCallback callback;
        size_t retriesUsed{0};
    };

    void enqueueRequest(const HttpRequestPtr &req, HttpReqCallback callback)
    {
        requestsBuffer_.push_back(PendingRequest{req, std::move(callback), 0});
        requestsBufferSize_.fetch_add(1, std::memory_order_relaxed);
    }

    void popFrontRequest()
    {
        if (!requestsBuffer_.empty())
        {
            requestsBuffer_.pop_front();
            requestsBufferSize_.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    using RequestBufferIter = std::list<PendingRequest>::iterator;

    void eraseRequest(RequestBufferIter iter)
    {
        requestsBuffer_.erase(iter);
        requestsBufferSize_.fetch_sub(1, std::memory_order_relaxed);
    }

  private:
    struct Proxy
    {
        std::string host;
        trantor::InetAddress address;
        std::string targetAuthority;
        bool targetPortSpecified;
    };

    trantor::EventLoop *loop_;
    trantor::InetAddress serverAddr_;
    bool useSSL_;
    bool validateCert_;
    std::optional<Proxy> proxy_;

    bool usesTunnel() const
    {
        return proxy_ && useSSL_;
    }

    const trantor::InetAddress &connectAddress() const
    {
        return proxy_ ? proxy_->address : serverAddr_;
    }

    // A request already sent on a connection, awaiting its response.
    // Responses on one connection complete in FIFO order.
    struct InflightRequest
    {
        HttpRequestPtr req;
        HttpReqCallback callback;
        size_t retriesUsed{0};
        size_t streamedBytes{0};
        bool responseStarted{false};
        bool sentOnReusedConnection{false};
    };

    // One pooled/active TCP(+TLS) connection and its in-flight queue.
    // All fields are touched only on loop_ (callbacks fire there);
    // connection identity is `key` (see connectionKey()).
    struct Connection
    {
        std::shared_ptr<trantor::TcpClient> tcpClient;
        std::queue<InflightRequest> inflight;
        std::string key;
        bool closing{false};      // peer asked to close / shutting down
        bool established{false};  // TCP up, response parser installed
        bool tunnelReady{false};  // proxy CONNECT + TLS upgrade done
        bool fromPool{false};     // checked out of the idle pool
        std::chrono::steady_clock::time_point idleSince{};
    };
    using ConnectionPtr = std::shared_ptr<Connection>;

    trantor::TLSPolicyPtr makeTlsPolicy() const;
    std::string connectionKey() const;
    void onProxyConnectResponse(const ConnectionPtr &conn,
                                const trantor::TcpConnectionPtr &connPtr,
                                trantor::MsgBuffer *msg);
    void sendReq(const trantor::TcpConnectionPtr &connPtr,
                 const HttpRequestPtr &req);
    void sendRequestInLoop(const HttpRequestPtr &req,
                           HttpReqCallback &&callback);
    void sendRequestInLoop(const HttpRequestPtr &req,
                           HttpReqCallback &&callback,
                           double timeout);
    void handleCookies(const HttpResponseImplPtr &resp);
    bool handleResponse(const HttpResponseImplPtr &resp,
                        InflightRequest &&entry,
                        const ConnectionPtr &conn,
                        const trantor::TcpConnectionPtr &connPtr);
    ConnectionPtr createConnection(const trantor::InetAddress &address);
    void connectToEndpoint();
    void dispatchRequests();
    ConnectionPtr checkoutIdleConnection();
    ConnectionPtr findPipeliningConnection();
    void releaseConnection(const ConnectionPtr &conn);
    void dropConnection(const ConnectionPtr &conn);
    void failConnection(const ConnectionPtr &conn, ReqResult result);
    void failPendingRequests(ReqResult result);
    void onConnectionClosed(const ConnectionPtr &conn,
                            const trantor::TcpConnectionPtr &connPtr);
    bool scheduleRetryOrFail(InflightRequest entry, ReqResult result);
    bool scheduleRetryOrFail(PendingRequest entry, ReqResult result);
    void scheduleRetry(PendingRequest &&entry);
    void sweepIdleConnections();
    void schedulePoolTimer();
    void trimIdlePool();
    std::list<PendingRequest> requestsBuffer_;
    std::vector<ConnectionPtr> activeConns_;
    std::vector<ConnectionPtr> idleConns_;
    trantor::TimerId poolTimerId_{trantor::InvalidTimerId};
    void onRecvMessage(const ConnectionPtr &conn,
                       const trantor::TcpConnectionPtr &,
                       trantor::MsgBuffer *);
    std::string domain_;
    bool isDomainName_{true};
    std::atomic<std::size_t> outstandingRequests_{0};
    std::atomic<std::size_t> requestsBufferSize_{0};
    size_t pipeliningDepth_{0};
    bool enableCookies_{false};
    std::vector<Cookie> validCookies_;
    SafeStringMap<std::string> headers_;
    size_t bytesSent_{0};
    size_t bytesReceived_{0};
    bool dns_{false};
    std::shared_ptr<trantor::Resolver> resolverPtr_;
    std::string userAgent_{"DrogonClient"};
    std::vector<std::pair<std::string, std::string>> sslConfCmds_;
    std::string clientCertPath_;
    std::string clientKeyPath_;
    std::function<void(int)> sockOptCallback_;

    // Pool/retry/stream configuration. Written by setters (following
    // the existing unsynchronised-setter pattern, configure before
    // use), scalars are atomic so loop-thread reads never race a
    // stray setter call. streamCallback_ follows sockOptCallback_.
    StreamCallback streamCallback_;
    std::atomic<size_t> maxIdleConnections_{4};
    std::atomic<size_t> maxPooledConnections_{8};
    std::atomic<size_t> poolIdleTimeoutSeconds_{60};
    std::atomic<size_t> maxRetries_{0};
    std::atomic<bool> retryNonIdempotent_{false};
    std::atomic<size_t> dnsCacheTimeout_{600};
    std::atomic<size_t> maxInFlightRequests_{0};
};

using HttpClientImplPtr = std::shared_ptr<HttpClientImpl>;
}
