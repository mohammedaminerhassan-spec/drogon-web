#pragma once

#include <drogon/Cookie.h>
#include <drogon/HttpClient.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/Resolver.h>
#include <ultrantor/net/TcpClient.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <functional>
#include <future>
#include <deque>
#include <list>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <utility>
#include <vector>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include "http2/Http2Client.h"
#ifdef USE_HTTP3
#if defined(__has_include)
#if __has_include("http3/Http3Client.h")
#define DROGON_HTTPCLIENTIMPL_HAVE_HTTP3 1
#include "http3/Http3Client.h"
#endif
#endif
#endif
#include "impl_forwards.h"

namespace drogon
{
class HttpClientImpl;

struct RequestCallbackParams
{
    RequestCallbackParams(HttpReqCallback &&cb,
                          std::shared_ptr<HttpClientImpl> client)
        : callback(std::move(cb)), clientPtr(std::move(client))
    {
    }

    HttpReqCallback callback;
    std::shared_ptr<HttpClientImpl> clientPtr;
    bool timeoutFlag{false};
    // Identity of this request's entry in HttpClientImpl::deadlines_
    // (set ordering key is deadline+sequence, so the pair suffices
    // to find and erase the entry on completion). deadlineErased
    // makes the erase exactly-once across every completion path:
    // TimedRequestCallback delivery, fireRequestDeadline (where
    // drainDeadlines has already popped the entry), retries (the
    // single entry spans the whole retry chain), and rejections.
    std::optional<std::chrono::steady_clock::time_point> deadline;
    uint64_t deadlineSequence{0};
    bool deadlineErased{false};
};

class HttpClientImpl final : public HttpClient,
                             public std::enable_shared_from_this<HttpClientImpl>
{
  public:
    // Erases the request-timeout deadline entry for completed
    // requests; called by TimedRequestCallback in the .cc file
    // (internal header only, not part of the public HttpClient API).
    void eraseRequestDeadline(RequestCallbackParams &params);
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

    ~HttpClientImpl();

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
        return cachedPort_.load(std::memory_order_relaxed);
    }

    std::string host() const override
    {
        std::lock_guard<std::mutex> lock(hostMutex_);
        return *hostCache_;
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
    void setConnectTimeout(double seconds) override;
    double connectTimeout() const override;
    void setDnsCacheTimeout(size_t seconds) override;
    void setSsrfPolicy(const security::SsrfPolicy &policy) override;
    void disableSsrfGuard() override;
    void setMaxInFlightRequests(size_t limit) override;
    void setMaxPooledBytes(size_t maxBytes) override;
    void setMaxResponseBodySize(size_t maxBytes) override;
    void setHttp2Enabled(bool enabled) override;
    bool isHttp2Enabled() const override
    {
        return http2Enabled_.load(std::memory_order_relaxed);
    }
    void setConnectionSharing(bool enabled) override;
    bool connectionSharingEnabled() const override
    {
        return connectionSharing_.load(std::memory_order_relaxed);
    }
    void setHttp3Enabled(bool enabled) override;
    bool http3Enabled() const override
    {
        return http3Enabled_.load(std::memory_order_relaxed);
    }
    void setDnsCacheTtl(std::chrono::seconds ttl) override;
    void setCircuitBreakerConfig(const CircuitBreakerConfig &config) override;
    void setStreamDeadlines(const StreamDeadlineConfig &config) override;
    void setFollowRedirects(bool enabled, size_t maxHops) override;
    bool followRedirectsEnabled() const override
    {
        return followRedirects_.load(std::memory_order_relaxed);
    }
    size_t followRedirectMaxHops() const override
    {
        return followRedirectMaxHops_.load(std::memory_order_relaxed);
    }

    void setSockOptCallback(std::function<void(int)> cb) override;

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
        double timeout{0};
        std::shared_ptr<HttpClientImpl> clientRef;
    };

    void enqueueRequest(const HttpRequestPtr &req,
                        HttpReqCallback callback,
                        double timeout = 0)
    {
        requestsBuffer_.push_back(PendingRequest{req,
                                                 std::move(callback),
                                                 0,
                                                 timeout,
                                                 weak_from_this().lock()});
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

    using RequestBufferIter = std::deque<PendingRequest>::iterator;

    void eraseRequest(RequestBufferIter iter)
    {
        requestsBuffer_.erase(iter);
        requestsBufferSize_.fetch_sub(1, std::memory_order_relaxed);
    }

  private:
    struct Proxy
    {
        std::string host;
        ultrantor::InetAddress address;
        std::string targetAuthority;
        bool targetPortSpecified;
    };

    ultrantor::EventLoop *loop_;
    ultrantor::InetAddress serverAddr_;
    bool useSSL_;
    bool validateCert_;
    std::optional<Proxy> proxy_;

    bool usesTunnel() const
    {
        return proxy_ && useSSL_;
    }

    const ultrantor::InetAddress &connectAddress() const
    {
        return proxy_ ? proxy_->address : serverAddr_;
    }
    struct Connection;
    enum class DeadlineKind
    {
        RequestTimeout,
        StreamTotal,
        StreamIdle
    };
    struct DeadlineEntry
    {
        std::chrono::steady_clock::time_point deadline{};
        uint64_t sequence{0};
        DeadlineKind kind{DeadlineKind::RequestTimeout};
        std::weak_ptr<RequestCallbackParams> params;
        std::weak_ptr<Connection> conn;
        uint64_t generation{0};
        uint64_t tag{0};
        bool isHttp2{false};
        int32_t http2StreamId{0};
    };
    struct DeadlineOrder
    {
        bool operator()(const DeadlineEntry &lhs,
                        const DeadlineEntry &rhs) const
        {
            if (lhs.deadline != rhs.deadline)
                return lhs.deadline < rhs.deadline;
            return lhs.sequence < rhs.sequence;
        }
    };
    using DeadlineSet = std::set<DeadlineEntry, DeadlineOrder>;
    using DeadlineIterator = DeadlineSet::iterator;
    struct InflightRequest
    {
        HttpRequestPtr req;
        HttpReqCallback callback;
        size_t retriesUsed{0};
        size_t streamedBytes{0};
        bool responseStarted{false};
        bool sentOnReusedConnection{false};
        double timeout{0};
        std::shared_ptr<HttpClientImpl> clientRef;
        uint64_t streamTimerGeneration{0};
        uint64_t streamIdleGeneration{0};
        uint64_t streamTag{0};
        bool streamTotalArmed{false};
        std::optional<DeadlineIterator> streamTotalHeapIt;
        std::optional<DeadlineIterator> streamIdleHeapIt;
        std::chrono::steady_clock::time_point lastIdleRearm{};
    };
    struct Connection
    {
        std::shared_ptr<ultrantor::TcpClient> tcpClient;
        std::queue<InflightRequest> inflight;
        std::unordered_map<int32_t, InflightRequest> http2Inflight;
        std::shared_ptr<Http2ClientSession> http2Session;
        bool http2Capable{false};
        bool http2CleartextCandidate{false};
        std::string key;
        bool closing{false};
        bool established{false};
        bool tunnelReady{false};
        bool fromPool{false};
        std::chrono::steady_clock::time_point idleSince{};
        size_t retainedBytes{0};
        bool tracked{false};
        std::weak_ptr<HttpClientImpl> owner;
        uint64_t happyEyeballsGeneration{0};
        bool socketOptionsApplied{false};
    };
    using ConnectionPtr = std::shared_ptr<Connection>;

    ultrantor::TLSPolicyPtr makeTlsPolicy() const;
    const std::string &connectionKey();
    void refreshHostCache();
    void applyAddHeader(std::string field, const std::string &value);
    void applyAddSSLConfigs(
        const std::vector<std::pair<std::string, std::string>> &sslConfCmds);
    void onProxyConnectResponse(const ConnectionPtr &conn,
                                const ultrantor::TcpConnectionPtr &connPtr,
                                ultrantor::MsgBuffer *msg);
    void sendReq(const ultrantor::TcpConnectionPtr &connPtr,
                 const HttpRequestPtr &req);
    void sendRequestInLoop(const HttpRequestPtr &req,
                           HttpReqCallback &&callback,
                           double timeout = 0);
    void sendRequestInLoopImpl(const HttpRequestPtr &req,
                               HttpReqCallback &&callback,
                               double timeout,
                               bool redirectHop);
    bool installHttp2Session(const ConnectionPtr &conn,
                             const ultrantor::TcpConnectionPtr &connPtr);
    void teardownHttp2Connection(const ConnectionPtr &conn);
    std::pair<std::shared_ptr<HttpClientImpl>, ConnectionPtr>
    resolveTrackedConnection(const std::weak_ptr<Connection> &weakConn);
    ConnectionPtr findHttp2Connection(bool &full);
    void sendHttp2Request(const ConnectionPtr &conn,
                          const ultrantor::TcpConnectionPtr &connPtr,
                          PendingRequest &&pending,
                          bool fromPool);
    void completeHttp2Request(const ConnectionPtr &conn,
                              const ultrantor::TcpConnectionPtr &connPtr,
                              InflightRequest &&entry,
                              ReqResult result,
                              const HttpResponseImplPtr &resp,
                              bool responseStarted,
                              size_t streamedBytes);
    void drainHttp2Entries(
        const ConnectionPtr &conn,
        const ultrantor::TcpConnectionPtr &connPtr,
        std::vector<Http2ClientSession::DrainedStream> &&drained,
        std::unordered_map<int32_t, InflightRequest> &&entries,
        ReqResult fallback);
    bool prepareClientResponse(const HttpResponseImplPtr &resp,
                               size_t streamedBytes);
    static size_t samplePooledConnectionBytes(const ConnectionPtr &conn);
    size_t idlePooledBytesEstimate() const;
    void evictIdleByBytes();
    void handleCookies(const HttpResponseImplPtr &resp);
    bool handleResponse(const HttpResponseImplPtr &resp,
                        InflightRequest &&entry,
                        const ConnectionPtr &conn,
                        const ultrantor::TcpConnectionPtr &connPtr);
    ConnectionPtr createConnection(const ultrantor::InetAddress &address,
                                   uint64_t happyEyeballsGeneration = 0);
    void connectToEndpoint();
    void handleResolvedAddresses(std::vector<ultrantor::InetAddress> addresses);
    struct HappyEyeballsRace
    {
        uint64_t generation{0};
        std::vector<ultrantor::InetAddress> candidates;
        size_t nextIndex{0};
        std::vector<ConnectionPtr> attempts;
        bool winnerChosen{false};
        bool finished{false};
        ultrantor::TimerId staggerTimer{ultrantor::InvalidTimerId};
    };
    void launchHappyEyeballsAttempt(
        const std::shared_ptr<HappyEyeballsRace> &race);
    bool handleHappyEyeballsEstablished(const ConnectionPtr &conn);
    bool handleHappyEyeballsAttemptFailed(const ConnectionPtr &conn,
                                          ReqResult result);
    void cancelHappyEyeballsConnection(const ConnectionPtr &conn);
    bool hasSsrfPolicy() const;
    bool sharingEligible() const;
    struct SharedPoolEntry
    {
        ConnectionPtr conn;
        std::chrono::steady_clock::time_point expiresAt{};
    };
    static std::unordered_map<std::string, std::deque<SharedPoolEntry>> &
    sharedPoolForLoop(ultrantor::EventLoop *loop);
    bool tryCheckoutSharedConnection(ConnectionPtr &out);
    bool releaseConnectionToSharedPool(const ConnectionPtr &conn);
    struct CircuitBreakerState
    {
        enum class Phase
        {
            Closed,
            Open,
            HalfOpen
        };
        Phase phase{Phase::Closed};
        size_t consecutiveFailures{0};
        std::chrono::steady_clock::time_point openedAt{};
        bool probeInFlight{false};
    };
    bool breakerAllowsRequest();
    void recordRequestSuccess();
    void recordRequestFailure();
    void armStreamTotalTimer(const ConnectionPtr &conn,
                             InflightRequest &entry,
                             bool isHttp2,
                             int32_t http2StreamId);
    void rearmStreamIdleTimer(const ConnectionPtr &conn,
                              InflightRequest &entry,
                              bool isHttp2,
                              int32_t http2StreamId);
    void noteStreamProgress(const ConnectionPtr &conn,
                            InflightRequest &entry,
                            bool isHttp2,
                            int32_t http2StreamId);
    void disarmStreamTimer(InflightRequest &entry);
    void onStreamDeadlineFired(const ConnectionPtr &conn,
                               uint64_t generation,
                               uint64_t tag,
                               bool isHttp2,
                               int32_t http2StreamId,
                               bool idlePhase);
    void armDeadlineTimer();
    void drainDeadlines();
    void fireRequestDeadline(
        const std::shared_ptr<RequestCallbackParams> &params);
    std::string sslContextFingerprint() const;
    ultrantor::SSLContextPtr cachedSslContextFor(
        const ultrantor::TLSPolicyPtr &policy);
    struct RedirectState
    {
        HttpRequestPtr originalReq;
        HttpRequestPtr currentReq;
        HttpReqCallback userCallback;
        double timeout{0};
        size_t maxHops{5};
        size_t hopsUsed{0};
        std::string currentUrl;
        std::unordered_set<std::string> visited;
        std::shared_ptr<HttpClientImpl> hopClient;
        std::shared_ptr<HttpClientImpl> originClient;
        bool finished{false};
    };
    bool redirectFollowable(const HttpRequestPtr &req) const;
    std::string initialRedirectUrl(const HttpRequestPtr &req) const;
    HttpReqCallback makeRedirectHopCallback(
        const std::shared_ptr<RedirectState> &state);
    void handleRedirectCompletion(const std::shared_ptr<RedirectState> &state,
                                  ReqResult result,
                                  const HttpResponsePtr &resp);
    HttpRequestPtr buildRedirectRequest(const HttpRequestPtr &currentReq,
                                        HttpMethod newMethod,
                                        bool preserveBody,
                                        bool crossOrigin,
                                        const std::string &path,
                                        const std::string &query,
                                        bool hasQuery);
    void copySettingsToRedirectClient(HttpClientImpl &other,
                                      bool stripSensitiveHeaders) const;
#ifdef DROGON_HTTPCLIENTIMPL_HAVE_HTTP3
    std::string http3CacheKey(const std::string &host, uint16_t port) const;
    std::shared_ptr<http3::Http3Client> http3ClientFor(const std::string &host,
                                                       uint16_t port);
    void eraseHttp3Client(const std::string &key,
                          const http3::Http3Client *client);
#endif
    void storeCookie(Cookie &&cookie);
    void pruneExpiredCookies();
    void completeHttp3Attempt(const HttpRequestPtr &req,
                              HttpReqCallback &&callback,
                              const HttpResponsePtr &resp,
                              bool threw,
                              double timeout,
                              bool idempotent);
    void dispatchRequests();
    ConnectionPtr checkoutIdleConnection();
    ConnectionPtr findPipeliningConnection();
    void releaseConnection(const ConnectionPtr &conn);
    void dropConnection(const ConnectionPtr &conn);
    void failConnection(const ConnectionPtr &conn, ReqResult result);
    void failPendingRequests(ReqResult result, bool allowRetry = true);
    void onConnectionClosed(const ConnectionPtr &conn,
                            const ultrantor::TcpConnectionPtr &connPtr);
    bool scheduleRetryOrFail(InflightRequest entry, ReqResult result);
    bool scheduleRetryOrFailInternal(InflightRequest entry, ReqResult result);
    bool scheduleRetryOrFail(PendingRequest entry, ReqResult result);
    void scheduleRetry(PendingRequest &&entry);
    void sweepIdleConnections();
    void schedulePoolTimer();
    void trimIdlePool();
    std::deque<PendingRequest> requestsBuffer_;
    std::vector<ConnectionPtr> activeConns_;
    std::vector<ConnectionPtr> idleConns_;
    ultrantor::MsgBuffer sendScratch_;
    // Reused gather slices for trySendRequestGathered (loop thread
    // only); capacity retained across requests instead of one
    // vector allocation per request.
    std::vector<ultrantor::IoSlice> sendSlices_;
    std::string keyCache_;
    bool keyCacheValid_{false};
    bool keyCacheHttp2_{false};
    ultrantor::TimerId poolTimerId_{ultrantor::InvalidTimerId};
    void onRecvMessage(const ConnectionPtr &conn,
                       const ultrantor::TcpConnectionPtr &,
                       ultrantor::MsgBuffer *);
    std::string domain_;
    bool isDomainName_{true};
    std::atomic<std::size_t> outstandingRequests_{0};
    std::atomic<std::size_t> requestsBufferSize_{0};
    size_t pipeliningDepth_{0};
    bool enableCookies_{false};
    std::vector<Cookie> validCookies_;
    SafeStringMap<std::string> headers_;
    std::atomic<size_t> bytesSent_{0};
    std::atomic<size_t> bytesReceived_{0};
    mutable std::mutex hostMutex_;
    std::shared_ptr<const std::string> hostCache_{
        std::make_shared<const std::string>()};
    // serverAddr_.toIp() cached by refreshHostCache() (ctor / loop
    // thread only, like domain_) so the per-request Host header
    // path does not re-run inet_ntop + allocate per request.
    std::string cachedServerIp_;
    std::atomic<uint16_t> cachedPort_{0};
    bool dns_{false};
    std::shared_ptr<ultrantor::Resolver> resolverPtr_;
    std::string userAgent_{"DrogonClient"};
    std::vector<std::pair<std::string, std::string>> sslConfCmds_;
    std::string clientCertPath_;
    std::string clientKeyPath_;
    std::function<void(int)> sockOptCallback_;
    StreamCallback streamCallback_;
    std::atomic<size_t> maxIdleConnections_{4};
    std::atomic<size_t> maxPooledConnections_{8};
    std::atomic<size_t> poolIdleTimeoutSeconds_{60};
    std::atomic<size_t> maxRetries_{0};
    std::atomic<double> connectTimeoutSeconds_{10.0};
    std::atomic<bool> retryNonIdempotent_{false};
    std::atomic<size_t> dnsCacheTimeout_{600};
    mutable std::mutex ssrfPolicyMutex_;
    std::shared_ptr<const security::SsrfPolicy> ssrfPolicy_{
        std::make_shared<const security::SsrfPolicy>(
            security::SsrfGuard::tieredDefaultPolicy())};
    std::atomic<size_t> maxInFlightRequests_{0};
    std::atomic<size_t> maxPooledBytes_{4 * 1024 * 1024};
    std::atomic<size_t> maxResponseBodySize_{64 * 1024 * 1024};
    std::atomic<bool> http2Enabled_{false};
    std::atomic<bool> connectionSharing_{false};
    std::atomic<bool> http3Enabled_{false};
    std::atomic<bool> breakerEnabled_{false};
    std::atomic<size_t> breakerFailureThreshold_{5};
    std::atomic<size_t> breakerCooldownSeconds_{30};
    std::atomic<size_t> streamMaxDurationSeconds_{0};
    std::atomic<size_t> streamIdleTimeoutSeconds_{0};
    CircuitBreakerState breakerState_;
    std::shared_ptr<HappyEyeballsRace> happyEyeballsRace_;
    uint64_t happyEyeballsGenerationCounter_{0};
    uint64_t streamSequence_{0};
    DeadlineSet deadlines_;
    ultrantor::TimerId requestDeadlineTimerId_{ultrantor::InvalidTimerId};
    std::chrono::steady_clock::time_point requestDeadlineTimerAt_{};
    bool requestDeadlineTimerArmed_{false};
    uint64_t requestDeadlineSequence_{0};
    ultrantor::SSLContextPtr cachedSslContext_;
    std::string cachedSslFingerprint_;
    std::atomic<bool> followRedirects_{false};
    std::atomic<size_t> followRedirectMaxHops_{5};
#ifdef DROGON_HTTPCLIENTIMPL_HAVE_HTTP3
    std::unordered_map<std::string, std::weak_ptr<http3::Http3Client>>
        http3ClientCache_;
#endif
    // Bounded cache of ephemeral cross-origin redirect hop clients,
    // keyed by origin URL + cert paths. Per-instance (not global):
    // a cached hop client carries this client's copied settings
    // and cookie jar, i.e. the same context as direct requests
    // through this client. Entries are weak_ptrs pruned lazily on
    // insert.
    std::unordered_map<std::string, std::weak_ptr<HttpClientImpl>>
        redirectClientCache_;
    size_t validCookiesBytes_{0};
    bool cookieOversizeWarned_{false};
};

using HttpClientImplPtr = std::shared_ptr<HttpClientImpl>;
}
