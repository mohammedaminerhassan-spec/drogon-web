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
#include "HttpResponseImpl.h"
#include "HttpControllersRouter.h"
#include "StaticFileRouter.h"
#include "WebSocketConnectionImpl.h"
#include "impl_forwards.h"
#include "../orm_lib/nosql_lib/BoundedExecutor.h"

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
static constexpr size_t kLargeBodyForStreamingCompress = 64 * 1024;
static constexpr size_t kOffloopCompressMinBytes = 16 * 1024;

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
static inline HttpResponsePtr canonicalizeRequestPath(
    const HttpRequestImplPtr &req);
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
    : server_(loop, listenAddr, std::move(name), true, true)
{
    server_.setConnectionEstablishedCallback(
        [this](const ultrantor::TcpConnectionPtr &conn) {
            onConnection(conn);
            if (connectionCallback_)
                connectionCallback_(conn);
        });
    server_.setConnectionClosedCallback(
        [this](const ultrantor::TcpConnectionPtr &conn) {
            onConnectionClosed(conn);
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
    server_.setIdleTimeout(
        HttpAppFrameworkImpl::instance().getIdleConnectionTimeout());
    server_.setUpgradeCallback(
        [this](const ultrantor::TcpConnectionPtr &conn, MsgBuffer *buf) {
            onUpgrade(conn, buf);
        });
    server_.setAsyncHandler(
        [this](const ultrantor::http::HttpRequestView &view,
               std::shared_ptr<ultrantor::http::HttpResponseWriter> writer,
               const ultrantor::TcpConnectionPtr &conn) {
            onUltrantorRequest(view, std::move(writer), conn);
        });
}

HttpServer::~HttpServer() = default;

void HttpServer::enableSSL(ultrantor::TLSPolicyPtr policy)
{
    if (policy && HttpAppFrameworkImpl::instance().isHttp2Enabled())
    {
        // HTTP/2 is served by ultrantor's http2 engine (preface sniffing
        // in cleartext, ALPN "h2" over TLS). Preference order: h2 first.
        auto protocols = policy->getAlpnProtocols();
        protocols.erase(
            std::remove(protocols.begin(), protocols.end(), "h2"),
            protocols.end());
        protocols.insert(protocols.begin(), "h2");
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
    LOG_TRACE << "HttpServer starts listening on "
              << server_.address().toIpPort();
    server_.start();
}

void HttpServer::stop()
{
    server_.stop();
}

void HttpServer::drainRequests(EventLoop *loop,
                               std::function<void()> drained,
                               std::chrono::steady_clock::time_point deadline)
{
    loop->assertInLoopThread();
    if (requestsInFlight()->load(std::memory_order_acquire) == 0)
    {
        drained();
        return;
    }
    if (std::chrono::steady_clock::now() >= deadline)
    {
        // Bounded-drain escalation: a handler that never responds would
        // otherwise keep requestsInFlight() > 0 forever and hang quit().
        LOG_WARN << "Request drain deadline exceeded; force-closing remaining "
                    "connections to unblock shutdown";
        HttpConnectionLimit::instance().forceCloseAllConnections();
        drained();
        return;
    }
    loop->runAfter(std::chrono::milliseconds(10),
                   [loop,
                     drained = std::move(drained),
                     deadline]() mutable {
                       drainRequests(loop, std::move(drained), deadline);
                   });
}


void HttpServer::onConnection(const TcpConnectionPtr &conn)
{
    if (hasRejectedPeers() &&
        isRejectedPeer(rejectedPeerKey(conn->localAddr(), conn->peerAddr())))
    {
        conn->forceClose();
        return;
    }
    auto state = bindingState(conn, true);
    state->acceptedPending = true;
    bool transferredFromAccept = false;
    if (!HttpConnectionLimit::instance().tryAddConnection(
            conn, &transferredFromAccept))
    {
        LOG_ERROR << "too much connections!force close!";
        conn->forceClose();
        return;
    }
    if (transferredFromAccept)
        state->acceptedPending = false;
    if (!AopAdvice::instance().passNewConnectionAdvices(conn))
    {
        conn->forceClose();
    }
}

void HttpServer::onConnectionClosed(const TcpConnectionPtr &conn)
{
    std::shared_ptr<HttpConnectionBindingState> state;
    {
        std::lock_guard<std::mutex> lock(bindingStatesMutex_);
        auto it = bindingStates_.find(conn.get());
        if (it != bindingStates_.end())
        {
            state = std::move(it->second);
            bindingStates_.erase(it);
        }
    }
    if (state)
    {
        HttpConnectionLimit::instance().releaseConnection(conn);
        if (state->acceptedPending)
        {
            HttpConnectionLimit::instance().releaseAcceptedConnection(
                conn->peerAddr().toIp());
            state->acceptedPending = false;
        }
        if (state->wsConn)
        {
            state->wsConn->onClose();
        }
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

void HttpServer::onUpgrade(const TcpConnectionPtr &conn, MsgBuffer *buf)
{
    auto state = bindingState(conn, false);
    if (state && state->wsConn)
    {
        state->wsConn->onNewMessage(conn, buf);
    }
    else
    {
        buf->retrieveAll();
    }
}

std::shared_ptr<HttpConnectionBindingState> HttpServer::bindingState(
    const TcpConnectionPtr &conn, bool create)
{
    std::lock_guard<std::mutex> lock(bindingStatesMutex_);
    auto it = bindingStates_.find(conn.get());
    if (it != bindingStates_.end())
        return it->second;
    if (!create)
        return nullptr;
    auto state = std::make_shared<HttpConnectionBindingState>();
    bindingStates_.emplace(conn.get(), state);
    return state;
}

struct CallbackParamPack
{
    CallbackParamPack(TcpConnectionPtr conn,
                      HttpRequestImplPtr req,
                      std::shared_ptr<ultrantor::http::HttpResponseWriter> writer,
                      bool isHeadMethod)
        : conn_(std::move(conn)),
          req_(std::move(req)),
          writer_(std::move(writer)),
          isHeadMethod_(isHeadMethod)
    {
    }

    TcpConnectionPtr conn_;
    HttpRequestImplPtr req_;
    std::shared_ptr<ultrantor::http::HttpResponseWriter> writer_;
    bool isHeadMethod_;
    PendingResponse response_;
};

namespace
{
// Per-loop-thread pool of binding request objects. Recycling is done from
// the shared_ptr deleter, which runs when the last reference drops; the
// object is reset() first and only reused on its original loop thread.
std::vector<HttpRequestImpl *> &requestPool()
{
    thread_local std::vector<HttpRequestImpl *> pool;
    return pool;
}

void recycleRequest(HttpRequestImpl *req)
{
    req->reset();
    auto &pool = requestPool();
    if (pool.size() < 32)
        pool.push_back(req);
    else
        delete req;
}

HttpRequestImplPtr acquirePooledRequest(ultrantor::EventLoop *loop)
{
    auto &pool = requestPool();
    while (!pool.empty())
    {
        HttpRequestImpl *raw = pool.back();
        pool.pop_back();
        if (raw->getLoop() == loop)
            return HttpRequestImplPtr(raw, &recycleRequest);
        delete raw;  // pooled on the wrong loop thread: drop it
    }
    return HttpRequestImplPtr(new HttpRequestImpl(loop), &recycleRequest);
}
}  // namespace

void HttpServer::onUltrantorRequest(
    const ultrantor::http::HttpRequestView &view,
    std::shared_ptr<ultrantor::http::HttpResponseWriter> writer,
    const TcpConnectionPtr &conn)
{
    if (!conn->connected())
        return;
    auto req = acquirePooledRequest(conn->getLoop());
    switch (view.method)
    {
        case ultrantor::http::HttpMethod::kGet:
            req->setMethod(Get);
            break;
        case ultrantor::http::HttpMethod::kPost:
            req->setMethod(Post);
            break;
        case ultrantor::http::HttpMethod::kPut:
            req->setMethod(Put);
            break;
        case ultrantor::http::HttpMethod::kDelete:
            req->setMethod(Delete);
            break;
        case ultrantor::http::HttpMethod::kHead:
            req->setMethod(Head);
            break;
        case ultrantor::http::HttpMethod::kOptions:
            req->setMethod(Options);
            break;
        case ultrantor::http::HttpMethod::kPatch:
            req->setMethod(Patch);
            break;
        case ultrantor::http::HttpMethod::kConnect:
            req->setMethod(Invalid);
            break;
        case ultrantor::http::HttpMethod::kTrace:
            req->setMethod(Invalid);
            break;
        default:
            req->setMethod(Invalid);
            break;
    }
    req->setVersion(view.version == "HTTP/1.0" ? Version::kHttp10
                : view.version == "HTTP/1.1" ? Version::kHttp11
                                             : Version::kUnknown);
    if (!view.path.empty())
    {
        req->setPath(std::string(view.path));
    }
    else if (view.rawTarget == "*")
    {
        req->setPath("*");
    }
    req->setQuery(std::string(view.query));
    auto feedHeader = [&req](std::string_view name, std::string_view value) {
        // Headers with parsing side effects in HttpRequestImpl (keep-alive,
        // content length/type, cookies, expect, host validation) go through
        // the combined-line path; everything else is stored as a view in
        // the request arena without allocating a line or re-parsing it.
        if (ultrantor::http::iequalsAscii(name, "connection") ||
            ultrantor::http::iequalsAscii(name, "content-length") ||
            ultrantor::http::iequalsAscii(name, "content-type") ||
            ultrantor::http::iequalsAscii(name, "transfer-encoding") ||
            ultrantor::http::iequalsAscii(name, "expect") ||
            ultrantor::http::iequalsAscii(name, "cookie") ||
            ultrantor::http::iequalsAscii(name, "host"))
        {
            std::string line;
            line.reserve(name.size() + value.size() + 2);
            line.append(name);
            line.append(": ");
            line.append(value);
            req->addHeader(line);
        }
        else
        {
            req->addHeaderView(name, value);
        }
    };
    for (std::size_t i = 0; i < view.inlineHeaderCount; ++i)
    {
        feedHeader(view.inlineHeaders[i].name, view.inlineHeaders[i].value);
    }
    for (const auto &header : view.extraHeaders)
    {
        feedHeader(header.name, header.value);
    }
    req->setBody(std::string(view.body));
    req->setPeerAddr(conn->peerAddr());
    req->setLocalAddr(conn->localAddr());
    req->setCreationDate(ultrantor::Date::date());
    req->setSecure(conn->isSSLConnection());
    req->setPeerCertificate(conn->peerCertificate());
    req->setConnectionPtr(conn);
    dispatchRequest(req, writer, conn);
}

void HttpServer::dispatchRequest(
    const HttpRequestImplPtr &req,
    const std::shared_ptr<ultrantor::http::HttpResponseWriter> &writer,
    const TcpConnectionPtr &conn)
{
    if (!app().isRunning())
    {
        writer->sendText("Service Unavailable", 503);
        return;
    }
    req->startProcessing();
    bool isHeadMethod = (req->method() == Head);
    if (isHeadMethod)
    {
        req->setMethod(Get);
    }

    // Synchronous advices (canonicalization + AOP) may answer directly.
    auto sendSyncAdviceResponse = [&]() -> bool {
        auto resp = canonicalizeRequestPath(req);
        if (!resp)
            resp = AopAdvice::instance().passSyncAdvices(req);
        if (!resp)
            return false;
        applyConnectionDecision(req, resp);
        sendResponseToWriter(writer,
                             getCompressedResponse(req, resp, isHeadMethod),
                             isHeadMethod);
        return true;
    };

    if (isWebSocket(req))
    {
        if (sendSyncAdviceResponse())
            return;
        auto wsConn = std::make_shared<WebSocketConnectionImpl>(conn);
        wsConn->setPingMessage("", std::chrono::seconds{30});
        auto pending = std::make_shared<PendingResponse>();
        onWebsocketRequest(
            req,
            [conn, wsConn, req, writer, pending, this](
                const HttpResponsePtr &resp0) mutable {
                if (pending->started.exchange(true))
                    return;
                auto request = std::move(pending->request);
                if (!conn->connected())
                    return;
                HttpResponsePtr resp = resp0;
                if (!resp)
                {
                    LOG_ERROR << "Null response for websocket upgrade "
                                 "request; answering 500";
                    resp = HttpResponse::newHttpResponse(
                        k500InternalServerError, CT_NONE);
                }
                resp = HttpAppFrameworkImpl::instance()
                           .handleSessionForResponse(req, resp);
                AopAdvice::instance().passPreSendingAdvices(req, resp);
                applyConnectionDecision(req, resp);
                const bool switching =
                    resp->statusCode() == k101SwitchingProtocols;
                if (switching)
                {
                    writer->markUpgraded();
                    auto state = bindingState(conn, true);
                    state->wsConn = wsConn;
                }
                sendResponseToWriter(writer, resp, false);
            },
            std::move(wsConn));
        return;
    }

    if (sendSyncAdviceResponse())
        return;

    auto paramPack = std::make_shared<CallbackParamPack>(conn,
                                                         req,
                                                         writer,
                                                         isHeadMethod);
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
            onHttpRequest(req,
                          [paramPack](const HttpResponsePtr &response) {
                              handleResponse(response, paramPack);
                          });
        }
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

template <typename T>
struct ThreadLocalPoolAllocator
{
    using value_type = T;
    ThreadLocalPoolAllocator() = default;
    template <typename U>
    ThreadLocalPoolAllocator(const ThreadLocalPoolAllocator<U> &) noexcept
    {
    }
    static constexpr std::size_t kMaxPooledObjectBytes = 4096;
    static constexpr std::size_t kMaxPooledObjects = 8;
    struct PoolSlots
    {
        void *slots[kMaxPooledObjects];
        uint32_t count{0};
    };
    static PoolSlots &pool()
    {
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

void HttpServer::httpRequestHandling(
    const HttpRequestImplPtr &req,
    std::shared_ptr<ControllerBinderBase> &&binderPtr,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    // NOTE: The former per-binder responseCache_ replay was removed: it was
    // keyed only on (binder, method, IO thread) and ignored the query string,
    // headers, session and body, so one request's response (e.g. a
    // user-specific page produced with setExpiredTime() >= 0) could be
    // replayed to a different user's request on the same route. Handlers that
    // need caching must implement it with a request-aware key.
    struct HandlerDispatchState
    {
        HttpRequestImplPtr req;
        std::shared_ptr<ControllerBinderBase> binderPtr;
        std::function<void(const HttpResponsePtr &)> callback;
    };
    auto state = std::allocate_shared<HandlerDispatchState>(
        ThreadLocalPoolAllocator<HandlerDispatchState>{});
    state->req = req;
    state->binderPtr = binderPtr;
    state->callback = std::move(callback);

    auto dispatch = [state]() {
        auto &binderRef = *state->binderPtr;
        binderRef.handleRequest(
            state->req,
            [state](const HttpResponsePtr &resp) {
                AopAdvice::instance().passPostHandlingAdvices(state->req, resp);
                state->callback(resp);
            });
    };

    if (auto *pool = HttpAppFrameworkImpl::instance().asyncHandlerPool();
        pool != nullptr)
    {
        if (!pool->trySubmit(dispatch))
        {
            auto resp = HttpResponse::newHttpResponse(
                k503ServiceUnavailable, CT_TEXT_PLAIN);
            resp->addHeader("Retry-After", "1");
            resp->setBody("Service Unavailable");
            AopAdvice::instance().passPostHandlingAdvices(state->req, resp);
            state->callback(resp);
        }
        return;
    }
    dispatch();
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
    const auto wsVersion = req->findHeaderView("sec-websocket-version");
    if (wsVersion.empty() || !drogon::utils::ci_equals(wsVersion, "13"))
    {
        LOG_WARN << "Rejecting websocket upgrade: bad Sec-WebSocket-Version";
        auto resp = HttpResponse::newHttpResponse(k400BadRequest, CT_NONE);
        resp->setCloseConnection(true);
        callback(resp);
        return;
    }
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
    if (!paramPack->conn_->connected())
        return;
    sendResponseToWriter(paramPack->writer_,
                         newResp,
                         paramPack->isHeadMethod_);
}

void HttpServer::handleResponse(
    const HttpResponsePtr &response,
    const std::shared_ptr<CallbackParamPack> &paramPack)
{
    auto &conn = paramPack->conn_;
    auto &req = paramPack->req_;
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
        LOG_ERROR << "Null response for request " << req->methodString()
                  << " " << req->path() << "; answering 500";
        finalResponse =
            HttpResponse::newHttpResponse(k500InternalServerError, CT_NONE);
    }
    if (!conn->connected())
    {
        auto pending = std::move(paramPack->response_.request);
        return;
    }

    auto resp =
        HttpAppFrameworkImpl::instance().handleSessionForResponse(req,
                                                                   finalResponse);
    applyConnectionDecision(req, resp);
    AopAdvice::instance().passPreSendingAdvices(req, resp);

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
    auto newResp = getCompressedResponse(req, resp, isHeadMethod);
    if (loop->isInLoopThread())
    {
        finishResponseOnLoop(paramPack, std::move(newResp));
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

void HttpServer::sendResponseToWriter(
    const std::shared_ptr<ultrantor::http::HttpResponseWriter> &writer,
    const HttpResponsePtr &response,
    bool isHeadMethod)
{
    (void)isHeadMethod;  // the writer already carries the HEAD flag.
    auto *impl = static_cast<HttpResponseImpl *>(response.get());
    writer->setCloseAfterConnection(response->ifCloseConnection());
    if (impl->version() == Version::kHttp10)
    {
        writer->setHttp10(true);
    }
    const bool passThrough = impl->passThrough();

    auto writeStatusAndHeaders = [&](bool includeContentType) {
        writer->writeStatus(static_cast<int>(response->statusCode()),
                            impl->statusMessage());
        if (!passThrough && includeContentType &&
            !impl->contentTypeString().empty())
        {
            writer->addHeader("content-type", impl->contentTypeString());
        }
        if (!passThrough &&
            HttpAppFrameworkImpl::instance().sendServerHeader())
        {
            writer->appendRaw(
                HttpAppFrameworkImpl::instance().getServerHeaderString());
        }
        for (auto &kv : impl->headers())
        {
            // The writer owns Content-Length/Connection framing (except in
            // pass-through mode, where the response provides them itself).
            if (!passThrough &&
                (kv.first == "content-length" || kv.first == "connection" ||
                 kv.first == "transfer-encoding"))
            {
                continue;
            }
            writer->addHeader(kv.first, kv.second);
        }
        for (auto &kv : impl->cookies())
        {
            writer->appendRaw(kv.second.cookieString());
        }
        if (!passThrough &&
            HttpAppFrameworkImpl::instance().sendDateHeader())
        {
            writer->addHeader(
                "date", utils::getHttpFullDateStr(ultrantor::Date::date()));
        }
    };

    if (impl->asyncStreamCallback())
    {
        if (impl->version() == Version::kHttp10)
        {
            LOG_INFO << "Async stream not supported for HTTP/1.0";
            writer->sendText("Async stream not supported for HTTP/1.0", 500);
            return;
        }
        writeStatusAndHeaders(false);
        writer->enableChunkedEncoding();

        // ResponseStream frames chunks itself; the adapter just appends the
        // framed bytes into the writer slot, thread-safely.
        struct WriterStream final : public ultrantor::AsyncStream
        {
            explicit WriterStream(
                std::shared_ptr<ultrantor::http::HttpResponseWriter> writer)
                : writer_(std::move(writer))
            {
            }
            bool send(const char *data, size_t len) override
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (closed_)
                    return false;
                return writer_->appendRaw({data, len});
            }
            void close() override
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (closed_)
                    return;
                closed_ = true;
                writer_->finishRaw();
            }
            bool alive() const override
            {
                std::lock_guard<std::mutex> lock(mutex_);
                return !closed_;
            }

          private:
            std::shared_ptr<ultrantor::http::HttpResponseWriter> writer_;
            mutable std::mutex mutex_;
            bool closed_{false};
        };

        auto callback = impl->asyncStreamCallback();
        callback(std::make_unique<ResponseStream>(
            std::make_unique<WriterStream>(writer)));
        return;
    }

    if (impl->streamCallback())
    {
        writeStatusAndHeaders(false);
        writer->enableChunkedEncoding();
        // NOTE: the pull loop runs to completion on this (loop) thread;
        // unbounded producers must use the async-stream API instead.
        auto ctx = std::make_shared<ChunkingParams>(impl->streamCallback());
        std::vector<char> buffer(64 * 1024);
        while (true)
        {
            const auto n = chunkingCallback(ctx, buffer.data(), buffer.size());
            if (n == 0)
                break;
            writer->appendRaw({buffer.data(), n});
        }
        writer->finishRaw();
        return;
    }

    if (!impl->sendfileName().empty())
    {
        writeStatusAndHeaders(false);
        const auto range = impl->sendfileRange();
        if (!passThrough)
        {
            writer->addHeader("content-length",
                              std::to_string(range.second));
        }
        writer->markSendFile(impl->sendfileName(),
                             static_cast<std::size_t>(range.first),
                             static_cast<std::size_t>(range.second));
        writer->finishRaw();
        return;
    }

    writeStatusAndHeaders(true);
    if (passThrough)
    {
        writer->appendRaw(response->getBody());
        writer->finishRaw();
    }
    else
    {
        writer->send(std::string_view(response->getBody()));
    }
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
    // The response reflects request-controlled values (Origin and the
    // requested headers); declare them in Vary so shared caches key on them
    // instead of serving one client's preflight response to another.
    resp->addHeader("Vary", "Origin, Access-Control-Request-Headers");
    callback(resp);
}
