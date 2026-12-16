#include "HttpServer.h"
#include <drogon/HttpResponse.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#ifndef _WIN32
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>
#include "AOPAdvice.h"
#include "MiddlewaresFunction.h"
#include "HttpAppFrameworkImpl.h"
#include "HttpConnectionLimit.h"
#include "HttpControllerBinder.h"
#include "HttpUtils.h"
#include "HttpRequestImpl.h"
#include "HttpRequestParser.h"
#include "http2/Http2Server.h"
#include "HttpResponseImpl.h"
#include "HttpControllersRouter.h"
#include "StaticFileRouter.h"
#include "WebSocketConnectionImpl.h"
#include "impl_forwards.h"
#include "../../nosql_lib/BoundedExecutor.h"

#if COZ_PROFILING
#include <coz.h>
#else
#define COZ_PROGRESS
#define COZ_PROGRESS_NAMED(name)
#define COZ_BEGIN(name)
#define COZ_END(name)
#endif

using namespace std::placeholders;
using namespace drogon;
using namespace ultrantor;

namespace drogon::utils
{
std::string gzipCompressStreaming(const char *data, std::size_t ndata);
}

static const std::shared_ptr<std::atomic<size_t>> &requestsInFlight()
{
    thread_local const auto count = std::make_shared<std::atomic<size_t>>(0);
    return count;
}
static constexpr size_t kDefaultPipeliningLimit = 100;
static constexpr size_t kHttpHighWaterMarkBytes = 1024 * 1024;
static constexpr size_t kLargeBodyForStreamingCompress = 64 * 1024;
static constexpr size_t kOffloopCompressMinBytes = 16 * 1024;
static size_t effectivePipeliningLimit()
{
    const size_t limit =
        HttpAppFrameworkImpl::instance().pipeliningRequestsNumber();
    return limit > 0 ? limit : kDefaultPipeliningLimit;
}

namespace drogon
{
class PendingHttpRequest
{
  public:
    PendingHttpRequest() : count_(requestsInFlight())
    {
        count_->fetch_add(1, std::memory_order_relaxed);
    }

    PendingHttpRequest(PendingHttpRequest &&) = default;

    ~PendingHttpRequest()
    {
        if (count_)
        {
            count_->fetch_sub(1, std::memory_order_release);
        }
    }

  private:
    std::shared_ptr<std::atomic<size_t>> count_;
};
}

struct PendingResponse
{
    PendingHttpRequest request;
    std::atomic<bool> started{false};
};

static inline bool isWebSocket(const HttpRequestImplPtr &req);
static bool isValidWebSocketKey(std::string_view key);
static inline HttpResponsePtr tryDecompressRequest(
    const HttpRequestImplPtr &req);
static inline bool passSyncAdvices(
    const HttpRequestImplPtr &req,
    const std::shared_ptr<HttpRequestParser> &requestParser,
    bool shouldBePipelined,
    bool isHeadMethod,
    uint64_t pipeliningSeq = 0,
    bool hasPipeliningSeq = false);
static inline HttpResponsePtr getCompressedResponse(
    const HttpRequestImplPtr &req,
    const HttpResponsePtr &response,
    bool isHeadMethod);
static inline void applyConnectionDecision(const HttpRequestImplPtr &req,
                                           HttpResponsePtr &resp);

static void handleInvalidHttpMethod(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback);

static void handleHttpOptions(
    const HttpRequestImplPtr &req,
    const std::string &allowMethods,
    std::function<void(const HttpResponsePtr &)> &&callback);

namespace
{
std::mutex &rejectedPeersMutex()
{
    static std::mutex mutex;
    return mutex;
}
std::unordered_set<std::string> &rejectedPeers()
{
    static std::unordered_set<std::string> peers;
    return peers;
}
std::string rejectedPeerKey(const ultrantor::InetAddress &local,
                            const ultrantor::InetAddress &peer)
{
    return local.toIpPort() + "|" + peer.toIpPort();
}
bool makeRejectedPeerKeyFromFd(int fd,
                               const ultrantor::InetAddress &peer,
                               std::string &key)
{
#ifndef _WIN32
    sockaddr_storage ss{};
    socklen_t len = sizeof(ss);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&ss), &len) != 0)
        return false;
    ultrantor::InetAddress local{
        ss.ss_family == AF_INET
            ? ultrantor::InetAddress(
                  *reinterpret_cast<const sockaddr_in *>(&ss))
            : ultrantor::InetAddress(
                  *reinterpret_cast<const sockaddr_in6 *>(&ss))};
    if (ss.ss_family != AF_INET && ss.ss_family != AF_INET6)
        return false;
    key = rejectedPeerKey(local, peer);
    return true;
#else
    (void)fd;
    (void)peer;
    (void)key;
    return false;
#endif
}
std::atomic<size_t> &rejectedPeersCount()
{
    static std::atomic<size_t> count{0};
    return count;
}
// Bound on the rejected-peer backstop table. Entries only cover the
// window between accept-time rejection and the connection callback;
// peers whose connection never reaches onConnection (or whose entry
// is never consumed on the disconnect path) would otherwise grow the
// table without limit under a per-IP connection flood. HttpConnectionLimit
// keeps enforcing the same limits at onConnection regardless, so
// dropping the table under sustained flood is safe: it repopulates as
// new rejections arrive and the early-close backstop merely lags.
static constexpr size_t kMaxRejectedPeers = 1024;
void markRejectedPeer(const std::string &key)
{
    std::lock_guard<std::mutex> lock(rejectedPeersMutex());
    auto &peers = rejectedPeers();
    if (peers.insert(key).second)
    {
        if (peers.size() > kMaxRejectedPeers)
        {
            peers.clear();
            rejectedPeersCount().store(0, std::memory_order_relaxed);
            peers.insert(key);
        }
        rejectedPeersCount().fetch_add(1, std::memory_order_relaxed);
    }
}
bool isRejectedPeer(const std::string &key)
{
    std::lock_guard<std::mutex> lock(rejectedPeersMutex());
    return rejectedPeers().find(key) != rejectedPeers().end();
}
bool consumeRejectedPeer(const std::string &key)
{
    std::lock_guard<std::mutex> lock(rejectedPeersMutex());
    const size_t erased = rejectedPeers().erase(key);
    if (erased > 0)
        rejectedPeersCount().fetch_sub(erased, std::memory_order_relaxed);
    return erased > 0;
}
bool hasRejectedPeers()
{
    return rejectedPeersCount().load(std::memory_order_relaxed) > 0;
}
}

HttpServer::HttpServer(EventLoop *loop,
                       const InetAddress &listenAddr,
                       std::string name)
#ifdef __linux__
    : server_(loop, listenAddr, std::move(name))
#else
    : server_(loop, listenAddr, std::move(name), true, app().reusePort())
#endif
{
    server_.setConnectionCallback(
        [this](const ultrantor::TcpConnectionPtr &conn) {
            onConnection(conn);
            if (connectionCallback_)
                connectionCallback_(conn);
        });
    server_.setAcceptCallback([](int fd, const ultrantor::InetAddress &peer) {
        if (!HttpConnectionLimit::instance().tryAddAcceptedConnection(
                peer.toIp()))
        {
            std::string key;
            if (makeRejectedPeerKeyFromFd(fd, peer, key))
                markRejectedPeer(key);
#ifndef _WIN32
            ::shutdown(fd, SHUT_RDWR);
#else
            ::shutdown(fd, SD_BOTH);
#endif
        }
    });
#if defined(__linux__)
    server_.setZeroCopyEnabled(true);
#endif
    server_.setTlsHandshakeTimeout(
        HttpAppFrameworkImpl::instance().getIdleConnectionTimeout());
    server_.setRecvMessageCallback(onMessage);
    server_.kickoffIdleConnections(
        HttpAppFrameworkImpl::instance().getIdleConnectionTimeout());
}

HttpServer::~HttpServer() = default;

void HttpServer::enableSSL(ultrantor::TLSPolicyPtr policy)
{
    if (policy && HttpAppFrameworkImpl::instance().isHttp2Enabled())
    {
        auto protocols = policy->getAlpnProtocols();
        if (std::find(protocols.begin(), protocols.end(), "h2") ==
            protocols.end())
        {
            protocols.insert(protocols.begin(), "h2");
        }
        if (std::find(protocols.begin(), protocols.end(), "http/1.1") ==
            protocols.end())
        {
            protocols.push_back("http/1.1");
        }
        policy->setAlpnProtocols(protocols);
    }
    server_.enableSSL(std::move(policy));
}

void HttpServer::start()
{
    if (beforeListenSetSockOptCallback_)
    {
        server_.setBeforeListenSockOptCallback(beforeListenSetSockOptCallback_);
    }
    if (afterAcceptSetSockOptCallback_)
    {
        server_.setAfterAcceptSockOptCallback(afterAcceptSetSockOptCallback_);
    }
    LOG_TRACE << "HttpServer[" << server_.name() << "] starts listening on "
              << server_.ipPort();
    server_.start();
}

void HttpServer::stop()
{
    server_.stop();
}

void HttpServer::drainRequests(EventLoop *loop, std::function<void()> drained)
{
    loop->assertInLoopThread();
    if (requestsInFlight()->load(std::memory_order_acquire) == 0)
    {
        drained();
        return;
    }
    loop->runAfter(std::chrono::milliseconds(10),
                   [loop, drained = std::move(drained)]() mutable {
                       drainRequests(loop, std::move(drained));
                   });
}

namespace
{
void disarmProbeTimer(const std::shared_ptr<HttpConnectionContext> &context,
                      ultrantor::EventLoop *loop)
{
    if (context && context->probeTimerArmed)
    {
        if (loop)
        {
            loop->invalidateTimer(context->probeTimerId);
        }
        context->probeTimerArmed = false;
        context->probeTimerId = ultrantor::InvalidTimerId;
    }
}

void armProbeDeadline(const ultrantor::TcpConnectionPtr &conn,
                      const std::shared_ptr<HttpConnectionContext> &context)
{
    if (!HttpAppFrameworkImpl::instance().isHttp2Enabled())
    {
        return;
    }
    const size_t timeout =
        HttpAppFrameworkImpl::instance().getRequestDeadlineTimeout();
    if (timeout == 0)
    {
        return;
    }
    context->probeTimerId = conn->getLoop()->runAfter(
        static_cast<double>(timeout),
        [weakConn = std::weak_ptr<ultrantor::TcpConnection>(conn)]() {
            auto connPtr = weakConn.lock();
            if (!connPtr)
            {
                return;
            }
            auto context = connPtr->getContext<HttpConnectionContext>();
            if (!context || context->http2Decided ||
                context->http2Session)
            {
                return;
            }
            LOG_WARN << "HTTP/2 preface deadline exceeded, closing "
                        "undecided connection";
            connPtr->forceClose();
        });
    context->probeTimerArmed = true;
}
}

void HttpServer::onConnection(const TcpConnectionPtr &conn)
{
    if (conn->connected())
    {
        if (hasRejectedPeers() &&
            isRejectedPeer(rejectedPeerKey(conn->localAddr(),
                                           conn->peerAddr())))
        {
            conn->forceClose();
            return;
        }
        auto context = std::make_shared<HttpConnectionContext>();
        auto parser = std::make_shared<HttpRequestParser>(conn);
        parser->reset();
        context->parser = parser;
        context->acceptedAt = std::chrono::steady_clock::now();
        context->acceptedPending = true;
        conn->setContext(context);
        armProbeDeadline(conn, context);
        bool transferredFromAccept = false;
        if (!HttpConnectionLimit::instance().tryAddConnection(
                conn, &transferredFromAccept))
        {
            LOG_ERROR << "too much connections!force close!";
            conn->forceClose();
            return;
        }
        if (transferredFromAccept)
            context->acceptedPending = false;
        conn->setHighWaterMarkCallback(
            [weakConn = std::weak_ptr<TcpConnection>(conn)](
                const TcpConnectionPtr &, size_t queuedBytes) {
                auto connPtr = weakConn.lock();
                if (!connPtr)
                    return;
                LOG_TRACE << "write queue above high-water mark ("
                          << queuedBytes << " bytes), pause reading";
                connPtr->pauseReading();
            },
            kHttpHighWaterMarkBytes);
        if (!AopAdvice::instance().passNewConnectionAdvices(conn))
        {
            conn->forceClose();
        }
    }
    else if (conn->disconnected())
    {
        LOG_TRACE << "conn disconnected!";
        auto context = conn->getContext<HttpConnectionContext>();
        disarmProbeTimer(context, conn->getLoop());
        if (context && context->http2Session)
        {
            context->http2Session->onDisconnect();
            HttpConnectionLimit::instance().releaseConnection(conn);
            if (context->acceptedPending)
            {
                HttpConnectionLimit::instance().releaseAcceptedConnection(
                    conn->peerAddr().toIp());
                context->acceptedPending = false;
            }
            context->http2Session.reset();
            conn->clearContext();
            return;
        }
        auto requestParser = context ? context->parser : nullptr;
        if (requestParser)
        {
            HttpConnectionLimit::instance().releaseConnection(conn);
            if (context->acceptedPending)
            {
                HttpConnectionLimit::instance().releaseAcceptedConnection(
                    conn->peerAddr().toIp());
                context->acceptedPending = false;
            }
            if (requestParser->webSocketConn())
            {
                requestParser->webSocketConn()->onClose();
            }
            else if (requestParser->requestImpl()->streamStatus() ==
                     ReqStreamStatus::Open)
            {
                requestParser->requestImpl()->streamError(
                    std::make_exception_ptr(
                        StreamError(StreamErrorCode::kConnectionBroken,
                                    "Connection closed")));
                requestParser->setPendingStream(nullptr);
            }
            conn->clearContext();
        }
        else
        {
            const bool consumed =
                hasRejectedPeers() &&
                consumeRejectedPeer(rejectedPeerKey(conn->localAddr(),
                                                    conn->peerAddr()));
            if (!consumed)
            {
                HttpConnectionLimit::instance().releaseAcceptedConnection(
                    conn->peerAddr().toIp());
            }
        }
    }
}

void HttpServer::onMessage(const TcpConnectionPtr &conn, MsgBuffer *buf)
{
    if (!conn->hasContext())
        return;
    auto context = conn->getContext<HttpConnectionContext>();
    if (!context)
        return;
    if (context->http2Session)
    {
        context->http2Session->onMessage(buf);
        return;
    }
    auto requestParser = context->parser;
    if (!requestParser)
        return;
    if (requestParser->webSocketConn())
    {
        requestParser->webSocketConn()->onNewMessage(conn, buf);
        return;
    }

    if (!context->http2Decided &&
        HttpAppFrameworkImpl::instance().isHttp2Enabled())
    {
        const bool alpnHttp2 = conn->applicationProtocol() == "h2";
        const auto probe =
            alpnHttp2
                ? Http2ProbeResult::kHttp2
                : probeClientPreface(buf->peek(), buf->readableBytes());
        if (probe == Http2ProbeResult::kNeedMoreData)
        {
            return;
        }
        if (probe == Http2ProbeResult::kHttp2)
        {
            auto http2Session = Http2Session::create(conn);
            if (http2Session)
            {
                context->http2Session = http2Session;
                context->http2Decided = true;
                disarmProbeTimer(context, conn->getLoop());
                http2Session->onMessage(buf);
                return;
            }
            if (alpnHttp2)
            {
                LOG_ERROR << "ALPN negotiated h2 but HTTP/2 session "
                             "creation failed, closing connection";
                disarmProbeTimer(context, conn->getLoop());
                buf->retrieveAll();
                conn->shutdown();
                return;
            }
            context->http2Decided = true;
            disarmProbeTimer(context, conn->getLoop());
        }
        else
        {
            context->http2Decided = true;
            disarmProbeTimer(context, conn->getLoop());
        }
    }

    auto &requests = requestParser->getRequestBuffer();
    bool pipeliningOverLimit = false;
    while (buf->readableBytes() > 0)
    {
        if (requestParser->isStop())
        {
            buf->retrieveAll();
            return;
        }

        if (requestParser->numberOfRequestsInPipelining() +
                requests.size() >=
            effectivePipeliningLimit())
        {
            pipeliningOverLimit = true;
            buf->retrieveAll();
            requestParser->stop();
            break;
        }

        auto &req = requestParser->requestImpl();
        if (!app().isRunning() && !req->isProcessingStarted())
        {
            buf->retrieveAll();
            break;
        }
        int parseRes = requestParser->parseRequest(buf);
        if (parseRes < 0)
        {
            if (req->isStreamMode() && req->isProcessingStarted())
            {
                req->streamError(std::make_exception_ptr(
                    StreamError(StreamErrorCode::kBadRequest, "Bad request")));
                requestParser->setPendingStream(nullptr);
            }
            else if (parseRes != -1)
            {
                auto code = static_cast<HttpStatusCode>(-parseRes);
                conn->send(utils::formattedString(
                    "HTTP/1.1 %d %s\r\nConnection: close\r\n\r\n",
                    code,
                    statusCodeToString(code).data()));
            }
            buf->retrieveAll();
            requestParser->stop();
            conn->shutdown();
            return;
        }
        if (parseRes == 0)
        {
            break;
        }
        if (parseRes >= 2 || (parseRes == 1 && !req->isStreamMode()))
        {
            req->setPeerAddr(conn->peerAddr());
            req->setLocalAddr(conn->localAddr());
            req->setCreationDate(ultrantor::Date::date());
            req->setSecure(conn->isSSLConnection());
            req->setPeerCertificate(conn->peerCertificate());
            req->setConnectionPtr(conn);
            requests.push_back(req);
        }
        if (parseRes == 1 || parseRes == 2)
        {
            assert(requestParser->gotAll());
            if (req->isStreamMode())
            {
                req->streamFinish();
            }
            requestParser->reset();
        }
    }
    if (!requests.empty())
    {
        onRequests(conn, requests, requestParser);
        requests.clear();
    }
    else if (pipeliningOverLimit)
    {
        conn->shutdown();
    }
}
template <typename T>
struct ThreadLocalPoolAllocator
{
    using value_type = T;
    ThreadLocalPoolAllocator() = default;
    template <typename U>
    ThreadLocalPoolAllocator(const ThreadLocalPoolAllocator<U> &) noexcept
    {
    }
    // Objects above this size never enter the pool (bounds the
    // per-thread pooled footprint regardless of T).
    static constexpr std::size_t kMaxPooledObjectBytes = 4096;
    static constexpr std::size_t kMaxPooledObjects = 8;
    struct PoolSlots
    {
        void *slots[kMaxPooledObjects];
        uint32_t count{0};
    };
    static PoolSlots &pool()
    {
        // Trivially-destructible POD storage: no thread-exit
        // destructor is registered, so a block deallocated after (or
        // on a foreign thread relative to) the allocating thread's
        // exit sequence can never touch a destroyed thread_local
        // (the old std::vector pool made that UB). Blocks freed on a
        // foreign thread migrate into that thread's pool; each
        // thread's pool is bounded by the count/size caps above, so
        // the migration is benign.
        thread_local PoolSlots slots{};
        return slots;
    }
    T *allocate(std::size_t n)
    {
        auto &p = pool();
        if (p.count > 0)
        {
            void *mem = p.slots[--p.count];
            return static_cast<T *>(mem);
        }
        return static_cast<T *>(::operator new(n * sizeof(T)));
    }
    void deallocate(T *ptr, std::size_t)
    {
        if constexpr (sizeof(T) <= kMaxPooledObjectBytes)
        {
            auto &p = pool();
            if (p.count < kMaxPooledObjects)
            {
                p.slots[p.count++] = ptr;
                return;
            }
        }
        ::operator delete(ptr);
    }
    template <typename U>
    struct rebind
    {
        using other = ThreadLocalPoolAllocator<U>;
    };
    template <typename U>
    bool operator==(const ThreadLocalPoolAllocator<U> &) const noexcept
    {
        return true;
    }
    template <typename U>
    bool operator!=(const ThreadLocalPoolAllocator<U> &) const noexcept
    {
        return false;
    }
};

struct CallbackParamPack
{
    CallbackParamPack(ultrantor::TcpConnectionPtr conn,
                      HttpRequestImplPtr req,
                      std::shared_ptr<bool> loopFlag,
                      std::shared_ptr<HttpRequestParser> requestParser,
                      bool isHeadMethod)
        : conn_(std::move(conn)),
          req_(std::move(req)),
          loopFlag_(std::move(loopFlag)),
          requestParser_(std::move(requestParser)),
          isHeadMethod_(isHeadMethod)
    {
    }

    ultrantor::TcpConnectionPtr conn_;
    HttpRequestImplPtr req_;
    std::shared_ptr<bool> loopFlag_;
    std::shared_ptr<HttpRequestParser> requestParser_;
    bool isHeadMethod_;
    PendingResponse response_;
    bool respondedSync_{false};
    uint64_t pipeliningSeq_{0};
    bool hasPipeliningSeq_{false};
};

void HttpServer::onRequests(
    const TcpConnectionPtr &conn,
    const std::vector<HttpRequestImplPtr> &requests,
    const std::shared_ptr<HttpRequestParser> &requestParser)
{
    assert(!requests.empty());
    if (!app().isRunning())
    {
        return;
    }
    if (requests.size() == 1 && requestParser->emptyPipelining() &&
        isWebSocket(requests[0]))
    {
        auto &req = requests[0];
        req->startProcessing();
        if (passSyncAdvices(req, requestParser, false, false))
        {
            auto wsConn = std::make_shared<WebSocketConnectionImpl>(conn);
            wsConn->setPingMessage("", std::chrono::seconds{30});
            auto pending = std::make_shared<PendingResponse>();
            onWebsocketRequest(
                req,
                [conn, wsConn, requestParser, req, pending](
                    const HttpResponsePtr &resp0) mutable {
                    if (pending->started.exchange(true))
                        return;
                    auto request = std::move(pending->request);
                    if (conn->connected())
                    {
                        HttpResponsePtr resp = resp0;
                        if (!resp)
                        {
                            // A handler answered with null: complete the
                            // upgrade request with 500 instead of
                            // dereferencing it below.
                            LOG_ERROR << "Null response for websocket "
                                         "upgrade request; answering 500";
                            resp = HttpResponse::newHttpResponse(
                                k500InternalServerError, CT_NONE);
                        }
                        resp = HttpAppFrameworkImpl::instance()
                                   .handleSessionForResponse(req, resp);
                        AopAdvice::instance().passPreSendingAdvices(req, resp);
                        // The upgrade path bypasses sendResponse(): apply
                        // the same version/close-connection adaptation the
                        // normal path performs (an HTTP/1.0 client must
                        // not see an HTTP/1.1 status line, and rejected
                        // upgrades must actually close the connection).
                        applyConnectionDecision(req, resp);
                        const bool switching =
                            resp->statusCode() == k101SwitchingProtocols;
                        if (switching)
                        {
                            requestParser->setWebsockConnection(wsConn);
                        }
                        auto httpString =
                            ((HttpResponseImpl *)resp.get())->renderToBuffer();
                        conn->send(httpString);
                        if (!switching && resp->ifCloseConnection())
                        {
                            conn->shutdown();
                        }
                        COZ_PROGRESS
                    }
                },
                std::move(wsConn));
            return;
        }
        if (conn->connected() && !requestParser->getResponseBuffer().empty())
        {
            sendResponses(conn,
                          requestParser->getResponseBuffer(),
                          requestParser->getBuffer());
            requestParser->getResponseBuffer().clear();
        }
        return;
    }

    if (HttpAppFrameworkImpl::instance().keepaliveRequestsNumber() > 0 &&
        requestParser->numberOfRequestsParsed() >=
            HttpAppFrameworkImpl::instance().keepaliveRequestsNumber())
    {
        requestParser->stop();
        conn->shutdown();
        return;
    }
    if (requestParser->numberOfRequestsInPipelining() + requests.size() >=
        effectivePipeliningLimit())
    {
        requestParser->stop();
        conn->shutdown();
        return;
    }
    if (!conn->connected())
    {
        return;
    }
    auto loopFlagPtr = std::allocate_shared<bool>(
        ThreadLocalPoolAllocator<bool>{}, true);

    for (auto &req : requests)
    {
        if (!app().isRunning())
        {
            break;
        }
        req->startProcessing();
        bool isHeadMethod = (req->method() == Head);
        if (isHeadMethod)
        {
            req->setMethod(Get);
        }
        bool reqPipelined = false;
        uint64_t pipeliningSeq = 0;
        bool hasPipeliningSeq = false;
        if (!requestParser->emptyPipelining())
        {
            pipeliningSeq =
                requestParser->pushRequestToPipelining(req, isHeadMethod);
            hasPipeliningSeq = true;
            reqPipelined = true;
        }
        if (!passSyncAdvices(req,
                             requestParser,
                             reqPipelined,
                             isHeadMethod,
                             pipeliningSeq,
                             hasPipeliningSeq))
        {
            continue;
        }
        auto paramPack = std::allocate_shared<CallbackParamPack>(
            ThreadLocalPoolAllocator<CallbackParamPack>{},
            conn,
            req,
            loopFlagPtr,
            requestParser,
            isHeadMethod);
        paramPack->pipeliningSeq_ = pipeliningSeq;
        paramPack->hasPipeliningSeq_ = hasPipeliningSeq;
        auto packKeepAlive = paramPack;

        if (req == requestParser->requestImpl() &&
            req->streamStatus() == ReqStreamStatus::Open)
        {
            requestParser->setPendingStream(
                std::make_shared<PendingHttpRequest>());
        }

        if (tryDecompressRequestOffloop(paramPack))
        {
        }
        else
        {
            auto errResp = tryDecompressRequest(req);
            if (errResp)
            {
                handleResponse(errResp, paramPack);
            }
            else
            {
                onHttpRequest(
                    req,
                    [paramPack = std::move(paramPack)](
                        const HttpResponsePtr &response) {
                        handleResponse(response, paramPack);
                    });
            }
        }
        if (!reqPipelined && !packKeepAlive->respondedSync_)
        {
            packKeepAlive->pipeliningSeq_ =
                requestParser->pushRequestToPipelining(req, isHeadMethod);
            packKeepAlive->hasPipeliningSeq_ = true;
        }
    }
    *loopFlagPtr = false;
    if (conn->connected() && !requestParser->getResponseBuffer().empty())
    {
        sendResponses(conn,
                      requestParser->getResponseBuffer(),
                      requestParser->getBuffer());
        requestParser->getResponseBuffer().clear();
    }
}

void HttpServer::onHttpRequest(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    LOG_TRACE << "new request:" << req->peerAddr().toIpPort() << "->"
              << req->localAddr().toIpPort();
    LOG_TRACE << "Headers " << req->methodString() << " " << req->path();
    LOG_TRACE << "http path=" << req->path();
    if (req->method() == Options && (req->path() == "*" || req->path() == "/*"))
    {
        auto resp = HttpResponse::newHttpResponse();
        resp->setContentTypeCode(ContentType::CT_TEXT_PLAIN);
        resp->addHeader("Allow", "GET,HEAD,POST,PUT,DELETE,OPTIONS,PATCH");
        resp->setExpiredTime(0);
        callback(resp);
        return;
    }
    HttpAppFrameworkImpl::instance().findSessionForRequest(req);
    auto &aop = AopAdvice::instance();
    aop.passPreRoutingObservers(req);
    if (!aop.hasPreRoutingAdvices())
    {
        httpRequestRouting(req, std::move(callback));
        return;
    }
    aop.passPreRoutingAdvices(req,
                              [req, callback = std::move(callback)](
                                  const HttpResponsePtr &resp) mutable {
                                  if (resp)
                                  {
                                      callback(resp);
                                  }
                                  else
                                  {
                                      httpRequestRouting(req,
                                                         std::move(callback));
                                  }
                              });
}

void HttpServer::httpRequestRouting(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    RouteResult result = HttpControllersRouter::instance().route(req);
    if (result.result == RouteResult::Success)
    {
        HttpRequestParamPack pack{std::move(result.binderPtr),
                                  std::move(callback)};
        requestPostRouting(req, std::move(pack));
        return;
    }
    if (result.result == RouteResult::MethodNotAllowed)
    {
        handleInvalidHttpMethod(req, std::move(callback));
        return;
    }
    if (req->path() == "/" &&
        !HttpAppFrameworkImpl::instance().getHomePage().empty())
    {
        req->setPath("/" + HttpAppFrameworkImpl::instance().getHomePage());
    }
    StaticFileRouter::instance().route(req, std::move(callback));
}

template <typename Pack>
void HttpServer::requestPostRouting(const HttpRequestImplPtr &req, Pack &&pack)
{
    if (req->streamStatus() >= ReqStreamStatus::Open &&
        !pack.binderPtr->isStreamHandler())
    {
        LOG_TRACE << "Wait for request stream finish";
        if (req->streamStatus() == ReqStreamStatus::Finish)
        {
            req->quitStreamMode();
        }
        else
        {
            auto contentLength = req->getContentLengthHeaderValue();
            bool reserveFailed = false;
            if (contentLength.has_value())
            {
                if (!req->reserveBodySize(contentLength.value()))
                {
                    LOG_ERROR << "Failed to reserve body storage for "
                                 "stream-to-non-stream request; body "
                                 "spill file unavailable";
                    reserveFailed = true;
                }
            }
            req->waitForStreamFinish(
                [weakReq = std::weak_ptr(req),
                 pack = std::forward<Pack>(pack),
                 reserveFailed]() mutable {
                    auto req = weakReq.lock();
                    if (!req)
                        return;
                    if (req->streamStatus() == ReqStreamStatus::Finish)
                    {
                        req->quitStreamMode();
                        if (reserveFailed)
                        {
                            pack.callback(app().getCustomErrorHandler()(
                                k500InternalServerError, req));
                            return;
                        }
                        requestPostRouting(req, std::forward<Pack>(pack));
                        return;
                    }
                    else
                    {
                        req->quitStreamMode();
                        LOG_ERROR
                            << "Stop processing request due to stream error";
                        pack.callback(app().getCustomErrorHandler()(
                            reserveFailed ? k500InternalServerError
                                          : k400BadRequest,
                            req));
                    }
                });
            return;
        }
    }
    auto &aop = AopAdvice::instance();
    aop.passPostRoutingObservers(req);
    if (!aop.hasPostRoutingAdvices())
    {
        requestPassMiddlewares(req, std::forward<Pack>(pack));
        return;
    }
    aop.passPostRoutingAdvices(req,
                               [req, pack = std::forward<Pack>(pack)](
                                   const HttpResponsePtr &resp) mutable {
                                   if (resp)
                                   {
                                       pack.callback(resp);
                                   }
                                   else
                                   {
                                       requestPassMiddlewares(req,
                                                              std::move(pack));
                                   }
                               });
}

template <typename Pack>
void HttpServer::requestPassMiddlewares(const HttpRequestImplPtr &req,
                                        Pack &&pack)
{
    auto &middlewares = pack.binderPtr->middlewares_;
    if (middlewares.empty())
    {
        requestPreHandling(req, std::forward<Pack>(pack));
        return;
    }

    auto callback = std::move(pack.callback);
    pack.callback = nullptr;
    middlewares_function::passMiddlewares(
        middlewares,
        req,
        std::move(callback),
        [req, pack = std::forward<Pack>(pack)](
            std::function<void(const HttpResponsePtr &)>
                &&middlewarePostCb) mutable {
            pack.callback = std::move(middlewarePostCb);
            requestPreHandling(req, std::forward<Pack>(pack));
        });
}

template <typename Pack>
void HttpServer::requestPreHandling(const HttpRequestImplPtr &req, Pack &&pack)
{
    if (req->method() == Options)
    {
        if (!req->attributes()->get<bool>("drogon.customCORShandling"))
        {
            handleHttpOptions(req,
                              *pack.binderPtr->corsMethods_,
                              std::move(pack.callback));
            return;
        }
        req->attributes()->insert("drogon.corsMethods",
                                  *pack.binderPtr->corsMethods_);
    }
    auto &aop = AopAdvice::instance();
    aop.passPreHandlingObservers(req);
    if (!aop.hasPreHandlingAdvices())
    {
        if constexpr (std::is_same_v<std::decay_t<Pack>, HttpRequestParamPack>)
        {
            httpRequestHandling(req,
                                std::move(pack.binderPtr),
                                std::move(pack.callback));
        }
        else
        {
            websocketRequestHandling(req,
                                     std::move(pack.binderPtr),
                                     std::move(pack.callback),
                                     std::move(pack.wsConnPtr));
        }
        return;
    }
    aop.passPreHandlingAdvices(
        req,
        [req,
         pack = std::forward<Pack>(pack)](const HttpResponsePtr &resp) mutable {
            if (resp)
            {
                pack.callback(resp);
                return;
            }
            if constexpr (std::is_same_v<std::decay_t<Pack>,
                                         HttpRequestParamPack>)
            {
                httpRequestHandling(req,
                                    std::move(pack.binderPtr),
                                    std::move(pack.callback));
            }
            else
            {
                websocketRequestHandling(req,
                                         std::move(pack.binderPtr),
                                         std::move(pack.callback),
                                         std::move(pack.wsConnPtr));
            }
        });
}

void HttpServer::httpRequestHandling(
    const HttpRequestImplPtr &req,
    std::shared_ptr<ControllerBinderBase> &&binderPtr,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    auto &cachedResp = *(binderPtr->responseCache_);
    if (cachedResp)
    {
        if (cachedResp->expiredTime() == 0 ||
            (ultrantor::Date::now() <
             cachedResp->creationDate().after(
                 static_cast<double>(cachedResp->expiredTime()))))
        {
            LOG_TRACE << "Use cached response";
            AopAdvice::instance().passPostHandlingAdvices(req, cachedResp);
            callback(cachedResp);
            return;
        }
        else
        {
            cachedResp.reset();
        }
    }
    struct CacheInterceptState
    {
        HttpRequestImplPtr req;
        std::shared_ptr<ControllerBinderBase> binderPtr;
        std::function<void(const HttpResponsePtr &)> callback;
    };
    auto state = std::allocate_shared<CacheInterceptState>(
        ThreadLocalPoolAllocator<CacheInterceptState>{});
    state->req = req;
    state->binderPtr = binderPtr;
    state->callback = std::move(callback);

    auto &binderRef = *binderPtr;
    binderRef.handleRequest(
        req,
        [state](const HttpResponsePtr &resp) {
            // A handler that calls back with a null response must not
            // crash here: pass it through to the callback (handleResponse
            // turns it into a synthesized 500 so the request's
            // pipelining slot completes instead of stalling the
            // connection).
            if (resp && resp->expiredTime() >= 0 &&
                resp->statusCode() != k404NotFound)
            {
                static_cast<HttpResponseImpl *>(resp.get())->makeHeaderString();
                auto loop = state->req->getLoop();
                if (loop->isInLoopThread())
                {
                    state->binderPtr->responseCache_.setThreadData(resp);
                }
                else
                {
                    loop->queueInLoop(
                        [binderPtr = state->binderPtr, resp]() {
                            binderPtr->responseCache_.setThreadData(resp);
                        });
                }
            }
            AopAdvice::instance().passPostHandlingAdvices(state->req, resp);
            state->callback(resp);
        });
}

void HttpServer::onWebsocketRequest(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback,
    WebSocketConnectionImplPtr &&wsConnPtr)
{
    HttpAppFrameworkImpl::instance().findSessionForRequest(req);
    auto &aop = AopAdvice::instance();
    aop.passPreRoutingObservers(req);
    if (!aop.hasPreRoutingAdvices())
    {
        websocketRequestRouting(req, std::move(callback), std::move(wsConnPtr));
        return;
    }
    aop.passPreRoutingAdvices(
        req,
        [req, wsConnPtr = std::move(wsConnPtr), callback = std::move(callback)](
            const HttpResponsePtr &resp) mutable {
            if (resp)
            {
                callback(resp);
            }
            else
            {
                websocketRequestRouting(req,
                                        std::move(callback),
                                        std::move(wsConnPtr));
            }
        });
}

void HttpServer::websocketRequestRouting(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback,
    WebSocketConnectionImplPtr &&wsConnPtr)
{
    if (!isValidWebSocketKey(req->getHeaderBy("sec-websocket-key")))
    {
        auto resp = HttpResponse::newHttpResponse(k400BadRequest, CT_NONE);
        resp->setCloseConnection(true);
        callback(resp);
        return;
    }
    // RFC 6455: clients must announce Sec-WebSocket-Version: 13. A
    // missing or wrong version is rejected before any routing happens.
    const auto wsVersion = req->findHeaderView("sec-websocket-version");
    if (wsVersion.empty() || !drogon::utils::ci_equals(wsVersion, "13"))
    {
        LOG_WARN << "Rejecting websocket upgrade: bad Sec-WebSocket-Version";
        auto resp = HttpResponse::newHttpResponse(k400BadRequest, CT_NONE);
        resp->setCloseConnection(true);
        callback(resp);
        return;
    }
    // CSWSH hardening: browsers always send Origin on upgrade requests.
    // When present it must match the configured allowlist (an empty
    // allowlist disables origin enforcement, preserving the legacy
    // behavior); when absent it is accepted unless
    // rejectMissingWebSocketOrigin is set, because non-browser clients
    // typically send no Origin and must keep working.
    const auto origin = req->findHeaderView("origin");
    if (origin.empty())
    {
        if (HttpAppFrameworkImpl::instance()
                .isRejectMissingWebSocketOrigin())
        {
            LOG_WARN << "Rejecting websocket upgrade: missing Origin";
            auto resp = HttpResponse::newHttpResponse(k403Forbidden, CT_NONE);
            resp->setCloseConnection(true);
            callback(resp);
            return;
        }
    }
    else
    {
        const auto &allowedOrigins =
            HttpAppFrameworkImpl::instance().getWebSocketAllowedOrigins();
        bool originAllowed = allowedOrigins.empty();
        for (const auto &allowed : allowedOrigins)
        {
            if (drogon::utils::ci_equals(origin, allowed))
            {
                originAllowed = true;
                break;
            }
        }
        if (!originAllowed)
        {
            LOG_WARN << "Rejecting websocket upgrade: Origin not allowed";
            auto resp = HttpResponse::newHttpResponse(k403Forbidden, CT_NONE);
            resp->setCloseConnection(true);
            callback(resp);
            return;
        }
    }

    RouteResult result = HttpControllersRouter::instance().routeWs(req);

    if (result.result == RouteResult::Success)
    {
        WsRequestParamPack pack{std::move(result.binderPtr),
                                std::move(callback),
                                std::move(wsConnPtr)};
        requestPostRouting(req, std::move(pack));
        return;
    }
    if (result.result == RouteResult::MethodNotAllowed)
    {
        handleInvalidHttpMethod(req, std::move(callback));
        return;
    }
    auto resp = drogon::HttpResponse::newNotFoundResponse(req);
    if (resp.use_count() == 1)
    {
        auto respImpl = static_cast<HttpResponseImpl *>(resp.get());
        respImpl->setExpiredTime(-1);
        respImpl->setCloseConnection(true);
        callback(resp);
        return;
    }
    auto respImpl = std::make_shared<HttpResponseImpl>(
        *static_cast<HttpResponseImpl *>(resp.get()));
    respImpl->setExpiredTime(-1);
    respImpl->setCloseConnection(true);
    callback(respImpl);
}

void HttpServer::websocketRequestHandling(
    const HttpRequestImplPtr &req,
    std::shared_ptr<ControllerBinderBase> &&binderPtr,
    std::function<void(const HttpResponsePtr &)> &&callback,
    WebSocketConnectionImplPtr &&wsConnPtr)
{
    auto request = req;
    auto binder = std::move(binderPtr);
    auto wsConn = std::move(wsConnPtr);

    binder->handleRequest(
        request,
        [request, callback = std::move(callback)](const HttpResponsePtr &resp) {
            AopAdvice::instance().passPostHandlingAdvices(request, resp);
            callback(resp);
        });
    static_cast<WebsocketControllerBinder *>(binder.get())
        ->handleNewConnection(request, wsConn);
}

static bool compressionOffloopApplicable(const HttpRequestImplPtr &req,
                                         const HttpResponsePtr &response,
                                         bool isHeadMethod)
{
    if (isHeadMethod ||
        !static_cast<HttpResponseImpl *>(response.get())
             ->shouldBeCompressed())
        return false;
    if (response->getBody().length() < kOffloopCompressMinBytes)
        return false;
    const auto acceptEncoding = req->findHeaderView("accept-encoding");
    if (acceptEncoding.empty())
        return false;
#ifdef USE_BROTLI
    if (app().isBrotliEnabled() &&
        acceptEncoding.find("br") != std::string_view::npos)
        return true;
#endif
#ifdef USE_ZSTD
    if (app().isZstdEnabled() &&
        acceptEncoding.find("zstd") != std::string_view::npos)
        return true;
#endif
    if (app().isGzipEnabled() &&
        acceptEncoding.find("gzip") != std::string_view::npos)
        return true;
    return false;
}

void HttpServer::finishResponseOnLoop(
    const std::shared_ptr<CallbackParamPack> &paramPack,
    HttpResponsePtr &&newResp)
{
    auto pending = std::move(paramPack->response_.request);
    auto &conn = paramPack->conn_;
    if (!conn->connected())
        return;
    auto &requestParser = paramPack->requestParser_;
    const bool pushed =
        paramPack->hasPipeliningSeq_
            ? requestParser->pushResponseToPipeliningAt(
                  paramPack->pipeliningSeq_,
                  paramPack->req_,
                  std::move(newResp))
            : requestParser->pushResponseToPipelining(paramPack->req_,
                                                      std::move(newResp));
    if (pushed)
    {
        auto &responseBuffer = requestParser->getResponseBuffer();
        requestParser->popReadyResponses(responseBuffer);
        sendResponses(conn, responseBuffer, requestParser->getBuffer());
        responseBuffer.clear();
    }
    else
    {
        sendPipeliningMismatchError(conn);
    }
}

void HttpServer::sendPipeliningMismatchError(
    const TcpConnectionPtr &conn)
{
    // A response could not be matched to a pipelining slot (stale or
    // foreign sequence): the slot would otherwise never complete and
    // head-of-line block every later response on this keep-alive
    // connection. Answer with 500 and close: the pipelining state is
    // corrupted, so keep-alive is no longer safe.
    LOG_ERROR << "Response matched no pipelining slot; sending 500 and "
              << "closing the connection";
    auto resp = HttpResponse::newHttpResponse(k500InternalServerError,
                                              CT_NONE);
    resp->setCloseConnection(true);
    sendResponse(conn, resp, false);
}

void HttpServer::handleResponse(
    const HttpResponsePtr &response,
    const std::shared_ptr<CallbackParamPack> &paramPack)
{
    auto &conn = paramPack->conn_;
    auto &req = paramPack->req_;
    auto &requestParser = paramPack->requestParser_;
    auto &loopFlagPtr = paramPack->loopFlag_;
    const bool isHeadMethod = paramPack->isHeadMethod_;

    if (paramPack->response_.started.exchange(true, std::memory_order_acq_rel))
    {
        LOG_ERROR << "Sending more than 1 response for request. "
                     "Ignoring later response";
        return;
    }
    HttpResponsePtr finalResponse = response;
    if (!finalResponse)
    {
        // A handler (or custom error handler) invoked the callback with
        // a null response. Complete the slot with a synthesized 500
        // instead of returning early: the request may already be queued
        // into the pipelining deque, and an unresolved slot head-of-line
        // blocks every later response on this keep-alive connection
        // until the idle timeout.
        LOG_ERROR << "Null response for request " << req->methodString()
                  << " " << req->path() << "; answering 500";
        finalResponse =
            HttpResponse::newHttpResponse(k500InternalServerError, CT_NONE);
    }
    if (!conn->connected())
    {
        auto pending = std::move(paramPack->response_.request);
        // Terminal: the connection is gone. Mark the pack so onRequests
        // does not queue this request into the pipelining deque (its
        // slot could never complete).
        paramPack->respondedSync_ = true;
        return;
    }

    auto resp =
        HttpAppFrameworkImpl::instance().handleSessionForResponse(req,
                                                                  finalResponse);
    applyConnectionDecision(req, resp);
    AopAdvice::instance().passPreSendingAdvices(req, resp);

    HttpResponsePtr newResp = resp;
    auto *loop = conn->getLoop();
    if (loop->isInLoopThread() &&
        compressionOffloopApplicable(req, resp, isHeadMethod))
    {
        const bool submitted = drogon::nosql::sharedBoundedExecutor()
                                   .trySubmit([paramPack, resp, isHeadMethod, loop]() mutable {
                                       auto compressed = getCompressedResponse(
                                           paramPack->req_, resp, isHeadMethod);
                                       loop->queueInLoop(
                                           [paramPack,
                                            compressed = std::move(compressed)]() mutable {
                                               finishResponseOnLoop(
                                                   paramPack,
                                                   std::move(compressed));
                                           });
                                   });
        if (submitted)
            return;
    }
    else
    {
        newResp = getCompressedResponse(req, resp, isHeadMethod);
    }
    if (loop->isInLoopThread())
    {
        auto pending = std::move(paramPack->response_.request);
        if (requestParser->emptyPipelining())
        {
            assert(*loopFlagPtr);
            paramPack->respondedSync_ = true;
            requestParser->getResponseBuffer().emplace_back(std::move(newResp),
                                                            isHeadMethod);
            return;
        }
        const bool pushed =
            paramPack->hasPipeliningSeq_
                ? requestParser->pushResponseToPipeliningAt(
                      paramPack->pipeliningSeq_, req, std::move(newResp))
                : requestParser->pushResponseToPipelining(req,
                                                          std::move(newResp));
        if (pushed)
        {
            auto &responseBuffer = requestParser->getResponseBuffer();
            requestParser->popReadyResponses(responseBuffer);
            if (!*loopFlagPtr)
            {
                sendResponses(conn, responseBuffer, requestParser->getBuffer());
                responseBuffer.clear();
            }
        }
        else
        {
            // The response matched no pipelining slot: completing it
            // with a 500 + close beats dropping it and stalling the
            // connection behind a slot that can never resolve.
            sendPipeliningMismatchError(conn);
        }
    }
    else
    {
        loop->queueInLoop(
            [paramPack, newResp = std::move(newResp)]() mutable {
                finishResponseOnLoop(paramPack, std::move(newResp));
            });
    }
}

struct ChunkingParams
{
    using DataCallback = std::function<std::size_t(char *, std::size_t)>;

    explicit ChunkingParams(DataCallback cb) : dataCallback(std::move(cb))
    {
    }

    DataCallback dataCallback;
    bool bFinished{false};
#ifndef NDEBUG
    std::size_t nDataReturned{0};
#endif
};

static std::size_t chunkingCallback(
    const std::shared_ptr<ChunkingParams> &cbParams,
    char *pBuffer,
    std::size_t nSize)
{
    if (!cbParams)
        return 0;
    if (pBuffer == nullptr)
    {
        LOG_TRACE << "Chunking callback cleanup";
        if (cbParams && cbParams->dataCallback)
        {
            cbParams->dataCallback(pBuffer, nSize);
            cbParams->dataCallback = {};
        }
        return 0;
    }
    if (cbParams->bFinished)
    {
        LOG_TRACE << "Chunking callback has no more data";
#ifndef NDEBUG
        LOG_TRACE << "Chunking callback: total data returned: "
                  << cbParams->nDataReturned << " bytes";
#endif
        return 0;
    }
    struct
    {
        std::size_t operator()(std::size_t n)
        {
            return n == 0 ? 0 : 1 + (*this)(n >> 4);
        }
    } neededDigits;

    auto nHeaderSize = neededDigits(nSize) + 2;
    auto nDataSize =
        cbParams->dataCallback(pBuffer + nHeaderSize, nSize - nHeaderSize - 2);
    if (nDataSize == 0)
    {
        cbParams->bFinished = true;
#ifdef _WIN32
        memcpy_s(pBuffer, nSize, "0\r\n\r\n", 5);
#else
        memcpy(pBuffer, "0\r\n\r\n", 5);
#endif
        LOG_TRACE << "Chunking callback: no more data, return last chunk of "
                     "size 0 & end of message";
        return 5;
    }
    pBuffer[nHeaderSize + nDataSize] = '\r';
    pBuffer[nHeaderSize + nDataSize + 1] = '\n';
    static constexpr char hexDigits[] = "0123456789abcdef";
    size_t hexValue = nDataSize;
    for (size_t i = nHeaderSize - 2; i-- > 0;)
    {
        pBuffer[i] = hexDigits[hexValue & 0xF];
        hexValue >>= 4;
    }
    pBuffer[nHeaderSize - 2] = '\r';
    pBuffer[nHeaderSize - 1] = '\n';
    LOG_TRACE << "Chunking callback: return chunk of size " << nDataSize;
#ifndef NDEBUG
    cbParams->nDataReturned += nDataSize;
#endif
    return nHeaderSize + nDataSize + 2;
}

static bool trySendResponseSlices(const TcpConnectionPtr &conn,
                                  HttpResponseImpl *respImplPtr)
{
    ultrantor::IoSlice slices[4];
    const size_t sliceCount = respImplPtr->appendToIovecs(slices, 4);
    if (sliceCount == 0)
        return false;
    conn->sendv(slices, sliceCount);
    return true;
}

void HttpServer::sendResponse(const TcpConnectionPtr &conn,
                              const HttpResponsePtr &response,
                              bool isHeadMethod)
{
    conn->getLoop()->assertInLoopThread();
    auto respImplPtr = static_cast<HttpResponseImpl *>(response.get());
    if (!isHeadMethod)
    {
        bool sentViaSendv = false;
        if (respImplPtr->expiredTime() < 0 &&
            !respImplPtr->asyncStreamCallback() &&
            !respImplPtr->streamCallback() &&
            respImplPtr->sendfileName().empty())
        {
            sentViaSendv = trySendResponseSlices(conn, respImplPtr);
        }
        if (!sentViaSendv)
        {
            auto httpString = respImplPtr->renderToBuffer();
            conn->send(httpString);
        }
        if (!respImplPtr->contentLengthIsAllowed())
        {
            // 1xx/204: nothing streams after the head. Still honor the
            // close-connection decision: the shutdown at the end of this
            // function would otherwise be skipped, holding the fd until
            // the idle timeout for a 204/304-style answer to a
            // Connection: close request.
            if (response->ifCloseConnection())
            {
                conn->shutdown();
                COZ_PROGRESS
            }
            return;
        }
        auto &asyncStreamCallback = respImplPtr->asyncStreamCallback();
        if (asyncStreamCallback)
        {
            if (respImplPtr->version() != Version::kHttp10)
            {
                asyncStreamCallback(
                    std::make_unique<ResponseStream>(conn->sendAsyncStream(
                        respImplPtr->asyncStreamKickoffDisabled())));
            }
            else
            {
                LOG_INFO << "Async stream not supported for HTTP/1.0";
            }
        }
        auto &streamCallback = respImplPtr->streamCallback();
        const std::string &sendfileName = respImplPtr->sendfileName();
        if (streamCallback || !sendfileName.empty())
        {
            if (streamCallback)
            {
                auto &headers = respImplPtr->headers();
                auto bChunked =
                    !respImplPtr->ifCloseConnection() &&
                    (headers.find("transfer-encoding") != headers.end()) &&
                    (headers.at("transfer-encoding") == "chunked");
                if (bChunked)
                {
                    conn->sendStream(
                        [ctx = std::make_shared<ChunkingParams>(
                             streamCallback)](char *buffer, size_t len) {
                            return chunkingCallback(ctx, buffer, len);
                        });
                }
                else
                    conn->sendStream(streamCallback);
            }
            else
            {
                const auto &range = respImplPtr->sendfileRange();
                conn->sendFile(sendfileName.c_str(), range.first, range.second);
            }
        }
        COZ_PROGRESS
    }
    else
    {
        auto httpString = respImplPtr->renderHeaderForHeadMethod();
        conn->send(std::move(*httpString));
        COZ_PROGRESS
    }

    if (response->ifCloseConnection())
    {
        conn->shutdown();
        COZ_PROGRESS
    }
}

void HttpServer::sendResponses(
    const TcpConnectionPtr &conn,
    const std::vector<std::pair<HttpResponsePtr, bool>> &responses,
    ultrantor::MsgBuffer &buffer)
{
    conn->getLoop()->assertInLoopThread();
    if (responses.empty())
        return;
    if (responses.size() == 1)
    {
        auto respImplPtr =
            static_cast<HttpResponseImpl *>(responses[0].first.get());
        if (!responses[0].second && respImplPtr->expiredTime() < 0 &&
            respImplPtr->contentLengthIsAllowed() &&
            !respImplPtr->asyncStreamCallback() &&
            !respImplPtr->streamCallback() &&
            respImplPtr->sendfileName().empty())
        {
            if (trySendResponseSlices(conn, respImplPtr))
            {
                if (responses[0].first->ifCloseConnection())
                    conn->shutdown();
                return;
            }
            respImplPtr->renderToBuffer(buffer);
            conn->send(buffer);
            buffer.retrieveAll();
            if (responses[0].first->ifCloseConnection())
                conn->shutdown();
            return;
        }
        sendResponse(conn, responses[0].first, responses[0].second);
        return;
    }
    for (auto const &resp : responses)
    {
        auto respImplPtr = static_cast<HttpResponseImpl *>(resp.first.get());
        if (!resp.second)
        {
            respImplPtr->renderToBuffer(buffer);
            if (!respImplPtr->contentLengthIsAllowed())
            {
                // Same close-connection hazard as sendResponse(): the
                // ifCloseConnection() check below would be skipped by a
                // bare continue, leaving the fd open after a
                // Connection: close answer.
                if (respImplPtr->ifCloseConnection())
                {
                    if (buffer.readableBytes() > 0)
                    {
                        conn->send(buffer);
                        buffer.retrieveAll();
                        COZ_PROGRESS
                    }
                    conn->shutdown();
                    return;
                }
                continue;
            }
            auto &asyncStreamCallback = respImplPtr->asyncStreamCallback();
            if (asyncStreamCallback)
            {
                conn->send(buffer);
                buffer.retrieveAll();
                if (respImplPtr->version() != Version::kHttp10)
                {
                    asyncStreamCallback(
                        std::make_unique<ResponseStream>(conn->sendAsyncStream(
                            respImplPtr->asyncStreamKickoffDisabled())));
                }
                else
                {
                    LOG_INFO << "Async stream not supported for HTTP/1.0";
                }
            }
            auto &streamCallback = respImplPtr->streamCallback();
            const std::string &sendfileName = respImplPtr->sendfileName();
            if (streamCallback || !sendfileName.empty())
            {
                conn->send(buffer);
                buffer.retrieveAll();
                if (streamCallback)
                {
                    auto &headers = respImplPtr->headers();
                    auto bChunked =
                        !respImplPtr->ifCloseConnection() &&
                        (headers.find("transfer-encoding") != headers.end()) &&
                        (headers.at("transfer-encoding") == "chunked");
                    if (bChunked)
                    {
                        conn->sendStream(
                            [ctx = std::make_shared<ChunkingParams>(
                                 streamCallback)](char *buffer, size_t len) {
                                return chunkingCallback(ctx, buffer, len);
                            });
                    }
                    else
                        conn->sendStream(streamCallback);
                }
                else
                {
                    const auto &range = respImplPtr->sendfileRange();
                    conn->sendFile(sendfileName.c_str(),
                                   range.first,
                                   range.second);
                }
                COZ_PROGRESS
            }
        }
        else
        {
            respImplPtr->renderHeaderForHeadMethod(buffer);
        }
        if (respImplPtr->ifCloseConnection())
        {
            if (buffer.readableBytes() > 0)
            {
                conn->send(buffer);
                buffer.retrieveAll();
                COZ_PROGRESS
            }
            conn->shutdown();
            return;
        }
    }
    if (conn->connected() && buffer.readableBytes() > 0)
    {
        conn->send(buffer);
        COZ_PROGRESS
    }
    buffer.retrieveAll();
}

static bool isValidWebSocketKey(std::string_view key)
{
    if (key.size() != 24 || !drogon::utils::isBase64(key))
        return false;

    const auto decoded = drogon::utils::base64Decode(key);
    return decoded.size() == 16 && drogon::utils::base64Encode(decoded) == key;
}

static inline bool isWebSocket(const HttpRequestImplPtr &req)
{
    if (req->method() != Get)
        return false;

    const auto connection = req->findHeaderView("connection");
    if (connection.empty())
        return false;
    const auto upgrade = req->findHeaderView("upgrade");
    if (upgrade.empty())
        return false;

    if (containsHttpToken(connection, "upgrade") &&
        drogon::utils::ci_equals(upgrade, "websocket"))
    {
        LOG_TRACE << "new websocket request";
        return true;
    }
    return false;
}
static inline HttpResponsePtr makeDecompressErrorResponse(
    StreamDecompressStatus status)
{
    auto resp = HttpResponse::newHttpResponse();
    switch (status)
    {
        case StreamDecompressStatus::TooLarge:
            resp->setStatusCode(k413RequestEntityTooLarge);
            break;
        case StreamDecompressStatus::DecompressError:
            resp->setStatusCode(k422UnprocessableEntity);
            break;
        case StreamDecompressStatus::NotSupported:
            resp->setStatusCode(k415UnsupportedMediaType);
            break;
        case StreamDecompressStatus::Ok:
            return nullptr;
    }
    return resp;
}

static inline HttpResponsePtr tryDecompressRequest(
    const HttpRequestImplPtr &req)
{
    static const bool enableDecompression = app().isCompressedRequestEnabled();
    if (!enableDecompression)
    {
        return nullptr;
    }
    auto status = req->decompressBody();
    if (status == StreamDecompressStatus::Ok)
    {
        return nullptr;
    }
    return makeDecompressErrorResponse(status);
}

bool HttpServer::tryDecompressRequestOffloop(
    const std::shared_ptr<CallbackParamPack> &paramPack)
{
    static const bool enableDecompression =
        app().isCompressedRequestEnabled();
    if (!enableDecompression)
        return false;
    auto &req = paramPack->req_;
    if (req->isStreamMode() ||
        req->bodyLength() < kOffloopCompressMinBytes)
        return false;
    const auto encoding = req->findHeaderView("content-encoding");
    if (encoding.empty() || encoding == "identity")
        return false;
    auto *loop = paramPack->conn_->getLoop();
    const bool submitted = drogon::nosql::sharedBoundedExecutor().trySubmit(
        [paramPack, loop]() mutable {
            const auto status = paramPack->req_->decompressBody();
            loop->queueInLoop([paramPack, status]() mutable {
                if (status == StreamDecompressStatus::Ok)
                {
                    onHttpRequest(
                        paramPack->req_,
                        [paramPack](const HttpResponsePtr &response) {
                            handleResponse(response, paramPack);
                        });
                }
                else
                {
                    handleResponse(makeDecompressErrorResponse(status),
                                   paramPack);
                }
            });
        });
    return submitted;
}
static inline bool isCanonicalPath(std::string_view path)
{
    if (path.empty() || path[0] != '/')
        return false;
    size_t segmentStart = 1;
    for (size_t i = 1; i <= path.size(); ++i)
    {
        const char c = i < path.size() ? path[i] : '/';
        if (c == '\0')
            return false;
        if (c != '/')
            continue;
        const auto segment = path.substr(segmentStart, i - segmentStart);
        if ((segment.empty() && i != path.size()) || segment == "." ||
            segment == "..")
            return false;
        segmentStart = i + 1;
    }
    return true;
}

static inline HttpResponsePtr canonicalizeRequestPath(
    const HttpRequestImplPtr &req)
{
    if (isCanonicalPath(req->path()))
        return nullptr;
    auto canonical = canonicalizePath(req->path());
    if (!canonical)
        return app().getCustomErrorHandler()(k403Forbidden, req);
    req->setPath(std::move(*canonical));
    return nullptr;
}
static inline bool passSyncAdvices(
    const HttpRequestImplPtr &req,
    const std::shared_ptr<HttpRequestParser> &requestParser,
    bool shouldBePipelined,
    bool isHeadMethod,
    uint64_t pipeliningSeq,
    bool hasPipeliningSeq)
{
    auto resp = canonicalizeRequestPath(req);
    if (!resp)
        resp = AopAdvice::instance().passSyncAdvices(req);
    if (resp)
    {
        applyConnectionDecision(req, resp);
        if (!shouldBePipelined)
        {
            requestParser->getResponseBuffer().emplace_back(
                getCompressedResponse(req, resp, isHeadMethod), isHeadMethod);
        }
        else
        {
            auto syncResp = getCompressedResponse(req, resp, isHeadMethod);
            if (hasPipeliningSeq)
            {
                requestParser->pushResponseToPipeliningAt(
                    pipeliningSeq, req, std::move(syncResp));
            }
            else
            {
                requestParser->pushResponseToPipelining(req,
                                                        std::move(syncResp));
            }
        }
        return false;
    }
    return true;
}
static inline void applyConnectionDecision(const HttpRequestImplPtr &req,
                                           HttpResponsePtr &resp)
{
    auto implPtr = static_cast<HttpResponseImpl *>(resp.get());
    const bool closeConnection = implPtr->closeConnectionSetByUser()
                                     ? implPtr->ifCloseConnection()
                                     : !req->keepAlive();
    if (implPtr->expiredTime() >= 0 &&
        (implPtr->version() != req->getVersion() ||
         implPtr->ifCloseConnection() != closeConnection))
    {
        if (resp.use_count() == 1)
        {
            implPtr->setExpiredTime(-1);
        }
        else
        {
            auto newResp = std::make_shared<HttpResponseImpl>(*implPtr);
            newResp->setExpiredTime(-1);
            resp = newResp;
            implPtr = newResp.get();
        }
    }
    implPtr->setVersion(req->getVersion());
    if (!implPtr->closeConnectionSetByUser())
        implPtr->setCloseConnectionInternal(!req->keepAlive());
}

static inline HttpResponsePtr getCompressedResponse(
    const HttpRequestImplPtr &req,
    const HttpResponsePtr &response,
    bool isHeadMethod)
{
    if (isHeadMethod ||
        !static_cast<HttpResponseImpl *>(response.get())->shouldBeCompressed())
    {
        return response;
    }
    const auto acceptEncoding = req->findHeaderView("accept-encoding");
#ifdef USE_BROTLI
    if (app().isBrotliEnabled() &&
        acceptEncoding.find("br") != std::string::npos)
    {
        const bool uniquelyOwned = response.use_count() == 1;
        auto newResp = response;
        auto strCompress =
            drogon::utils::brotliCompress(response->getBody().data(),
                                          response->getBody().length());
        if (!strCompress.empty())
        {
            if (response->expiredTime() >= 0 && !uniquelyOwned)
            {
                newResp = std::make_shared<HttpResponseImpl>(
                    *static_cast<HttpResponseImpl *>(response.get()));
                newResp->setExpiredTime(-1);
            }
            newResp->setBody(std::move(strCompress));
            newResp->addHeader("Content-Encoding", "br");
            if (uniquelyOwned && response->expiredTime() >= 0)
                newResp->setExpiredTime(-1);
        }
        else
        {
            LOG_ERROR << "brotli got 0 length result";
        }
        return newResp;
    }
#endif
#ifdef USE_ZSTD
    if (app().isZstdEnabled() &&
        acceptEncoding.find("zstd") != std::string::npos)
    {
        const bool uniquelyOwned = response.use_count() == 1;
        auto newResp = response;
        auto strCompress =
            drogon::utils::zstdCompress(response->getBody().data(),
                                        response->getBody().length());
        if (!strCompress.empty())
        {
            if (response->expiredTime() >= 0 && !uniquelyOwned)
            {
                newResp = std::make_shared<HttpResponseImpl>(
                    *static_cast<HttpResponseImpl *>(response.get()));
                newResp->setExpiredTime(-1);
            }
            newResp->setBody(std::move(strCompress));
            newResp->addHeader("Content-Encoding", "zstd");
            if (uniquelyOwned && response->expiredTime() >= 0)
                newResp->setExpiredTime(-1);
        }
        else
        {
            LOG_ERROR << "zstd got 0 length result";
        }
        return newResp;
    }
#endif
    if (app().isGzipEnabled() &&
        acceptEncoding.find("gzip") != std::string::npos)
    {
        const bool uniquelyOwned = response.use_count() == 1;
        auto newResp = response;
        auto strCompress =
            response->getBody().length() >= kLargeBodyForStreamingCompress
                ? drogon::utils::gzipCompressStreaming(
                      response->getBody().data(),
                      response->getBody().length())
                : drogon::utils::gzipCompress(response->getBody().data(),
                                              response->getBody().length());
        if (!strCompress.empty())
        {
            if (response->expiredTime() >= 0 && !uniquelyOwned)
            {
                newResp = std::make_shared<HttpResponseImpl>(
                    *static_cast<HttpResponseImpl *>(response.get()));
                newResp->setExpiredTime(-1);
            }
            newResp->setBody(std::move(strCompress));
            newResp->addHeader("Content-Encoding", "gzip");
            if (uniquelyOwned && response->expiredTime() >= 0)
                newResp->setExpiredTime(-1);
        }
        else
        {
            LOG_ERROR << "gzip got 0 length result";
        }
        return newResp;
    }
    return response;
}
void HttpServer::onHttp2Request(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    if (!app().isRunning())
    {
        return;
    }
    req->startProcessing();
    const bool isHeadMethod = (req->method() == Head);
    if (isHeadMethod)
    {
        req->setMethod(Get);
    }
    auto pending = std::make_shared<PendingHttpRequest>();
    auto wrappedCallback =
        [pending, callback = std::move(callback), req, isHeadMethod](
            const HttpResponsePtr &response) mutable {
            HttpResponsePtr finalResponse = response;
            if (!finalResponse)
            {
                // Never leave the stream unresolved: a null response
                // would hang the HTTP/2 stream until client timeout.
                LOG_ERROR << "Null response for HTTP/2 request; "
                          << "answering 500";
                finalResponse = HttpResponse::newHttpResponse(
                    k500InternalServerError, CT_NONE);
            }
            const int status = static_cast<int>(finalResponse->statusCode());
            if (status >= 100 && status < 200)
            {
                callback(finalResponse);
                return;
            }
            auto resp = HttpAppFrameworkImpl::instance()
                            .handleSessionForResponse(req, finalResponse);
            AopAdvice::instance().passPreSendingAdvices(req, resp);
            auto finalResp = getCompressedResponse(req, resp, isHeadMethod);
            callback(finalResp);
            pending.reset();
        };

    auto resp = canonicalizeRequestPath(req);
    if (!resp)
    {
        resp = AopAdvice::instance().passSyncAdvices(req);
    }
    if (resp)
    {
        wrappedCallback(resp);
        return;
    }
    auto errResp = tryDecompressRequest(req);
    if (errResp)
    {
        wrappedCallback(errResp);
        return;
    }
    onHttpRequest(req, std::move(wrappedCallback));
}

static void handleInvalidHttpMethod(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    if (req->method() != Options)
    {
        callback(app().getCustomErrorHandler()(k405MethodNotAllowed, req));
    }
    else
    {
        callback(app().getCustomErrorHandler()(k403Forbidden, req));
    }
}

static void handleHttpOptions(
    const HttpRequestImplPtr &req,
    const std::string &allowMethods,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    auto resp = HttpResponse::newHttpResponse();
    resp->setContentTypeCode(ContentType::CT_TEXT_PLAIN);
    resp->addHeader("Allow", allowMethods);

    auto &orig = req->getHeaderBy("origin");
    resp->addHeader("Access-Control-Allow-Origin", orig.empty() ? "*" : orig);
    resp->addHeader("Access-Control-Allow-Methods", allowMethods);
    auto &headers = req->getHeaderBy("access-control-request-headers");
    if (!headers.empty())
    {
        resp->addHeader("Access-Control-Allow-Headers", headers);
    }
    callback(resp);
}
