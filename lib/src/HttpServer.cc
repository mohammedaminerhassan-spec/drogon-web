#include "HttpServer.h"
#include <drogon/HttpResponse.h>
#include <drogon/utils/Utilities.h>
#include <trantor/utils/Logger.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <utility>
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
using namespace trantor;

static const std::shared_ptr<std::atomic<size_t>> &requestsInFlight()
{
    thread_local const auto count = std::make_shared<std::atomic<size_t>>(0);
    return count;
}
static constexpr size_t kDefaultPipeliningLimit = 100;
static constexpr size_t kHttpHighWaterMarkBytes = 1024 * 1024;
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
    bool isHeadMethod);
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
        [this](const trantor::TcpConnectionPtr &conn) {
            onConnection(conn);
            if (connectionCallback_)
                connectionCallback_(conn);
        });
    server_.setRecvMessageCallback(onMessage);
    server_.kickoffIdleConnections(
        HttpAppFrameworkImpl::instance().getIdleConnectionTimeout());
}

HttpServer::~HttpServer() = default;

void HttpServer::enableSSL(trantor::TLSPolicyPtr policy)
{
    if (policy && HttpAppFrameworkImpl::instance().isHttp2Enabled())
    {
        // Offer HTTP/2 via ALPN. Trantor contract (verified in
        // OpenSSLProvider.cc): a non-empty server ALPN list installs
        // SSL_CTX_set_alpn_select_cb, and the negotiated protocol is
        // exposed per connection via TcpConnection::applicationProtocol().
        // No trantor provider change is needed for this hook.
        // getAlpnProtocols() only hands out a const ref (TLSPolicy.h), so
        // copy, amend and set back.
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

void HttpServer::onConnection(const TcpConnectionPtr &conn)
{
    if (conn->connected())
    {
        auto context = std::make_shared<HttpConnectionContext>();
        auto parser = std::make_shared<HttpRequestParser>(conn);
        parser->reset();
        context->parser = parser;
        conn->setContext(context);
        if (!HttpConnectionLimit::instance().tryAddConnection(conn))
        {
            LOG_ERROR << "too much connections!force close!";
            conn->forceClose();
            return;
        }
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
        if (context && context->http2Session)
        {
            context->http2Session->onDisconnect();
            HttpConnectionLimit::instance().releaseConnection(conn);
            context->http2Session.reset();
            conn->clearContext();
            return;
        }
        auto requestParser = context ? context->parser : nullptr;
        if (requestParser)
        {
            HttpConnectionLimit::instance().releaseConnection(conn);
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
        // Classify the connection exactly once, on its first bytes. An ALPN
        // result of "h2" (TLS) decides immediately; otherwise the cleartext
        // client preface decides. A strict prefix of the preface waits for
        // more bytes (Trantor retains the unread MsgBuffer contents, and a
        // stalled peer stays subject to the idle-connection kickoff). Any
        // divergence decides HTTP/1.1 permanently for this connection.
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
                http2Session->onMessage(buf);
                return;
            }
            if (alpnHttp2)
            {
                LOG_ERROR << "ALPN negotiated h2 but HTTP/2 session "
                             "creation failed, closing connection";
                buf->retrieveAll();
                conn->shutdown();
                return;
            }
            // libnghttp2 not compiled in: the stub already logged once, and
            // the preface bytes now take the HTTP/1.1 path (and fail there).
            context->http2Decided = true;
        }
        else
        {
            context->http2Decided = true;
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
        if (parseRes >= 2 || parseRes == 1 && !req->isStreamMode())
        {
            req->setPeerAddr(conn->peerAddr());
            req->setLocalAddr(conn->localAddr());
            req->setCreationDate(trantor::Date::date());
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

struct CallbackParamPack
{
    CallbackParamPack(trantor::TcpConnectionPtr conn,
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

    trantor::TcpConnectionPtr conn_;
    HttpRequestImplPtr req_;
    std::shared_ptr<bool> loopFlag_;
    std::shared_ptr<HttpRequestParser> requestParser_;
    bool isHeadMethod_;
    PendingResponse response_;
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
        if (passSyncAdvices(req,
                            requestParser,
                            false ,
                            false ))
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
                        auto resp = HttpAppFrameworkImpl::instance()
                                        .handleSessionForResponse(req, resp0);
                        AopAdvice::instance().passPreSendingAdvices(req, resp);
                        if (resp->statusCode() == k101SwitchingProtocols)
                        {
                            requestParser->setWebsockConnection(wsConn);
                        }
                        auto httpString =
                            ((HttpResponseImpl *)resp.get())->renderToBuffer();
                        conn->send(httpString);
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
    auto loopFlagPtr = std::make_shared<bool>(true);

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
        if (!requestParser->emptyPipelining())
        {
            requestParser->pushRequestToPipelining(req, isHeadMethod);
            reqPipelined = true;
        }
        if (!passSyncAdvices(req, requestParser, reqPipelined, isHeadMethod))
        {
            continue;
        }
        bool respReady{false};
        auto paramPack = std::make_shared<CallbackParamPack>(
            conn, req, loopFlagPtr, requestParser, isHeadMethod);

        if (req == requestParser->requestImpl() &&
            req->streamStatus() == ReqStreamStatus::Open)
        {
            requestParser->setPendingStream(
                std::make_shared<PendingHttpRequest>());
        }

        auto errResp = tryDecompressRequest(req);
        if (errResp)
        {
            handleResponse(errResp, paramPack, &respReady);
        }
        else
        {
            onHttpRequest(req,
                          [respReadyPtr = &respReady,
                           paramPack = std::move(paramPack)](
                              const HttpResponsePtr &response) {
                              handleResponse(response, paramPack, respReadyPtr);
                          });
        }
        if (!reqPipelined && !respReady)
        {
            requestParser->pushRequestToPipelining(req, isHeadMethod);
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
            (trantor::Date::now() <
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

    auto &binderRef = *binderPtr;
    binderRef.handleRequest(
        req,
        [req, binderPtr = std::move(binderPtr), callback = std::move(callback)](
            const HttpResponsePtr &resp) mutable {
            if (resp->expiredTime() >= 0 && resp->statusCode() != k404NotFound)
            {
                static_cast<HttpResponseImpl *>(resp.get())->makeHeaderString();
                auto loop = req->getLoop();
                if (loop->isInLoopThread())
                {
                    binderPtr->responseCache_.setThreadData(resp);
                }
                else
                {
                    loop->queueInLoop(
                        [binderPtr = std::move(binderPtr), resp]() {
                            binderPtr->responseCache_.setThreadData(resp);
                        });
                }
            }
            AopAdvice::instance().passPostHandlingAdvices(req, resp);
            callback(resp);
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

void HttpServer::handleResponse(
    const HttpResponsePtr &response,
    const std::shared_ptr<CallbackParamPack> &paramPack,
    bool *respReadyPtr)
{
    auto &conn = paramPack->conn_;
    auto &req = paramPack->req_;
    auto &requestParser = paramPack->requestParser_;
    auto &loopFlagPtr = paramPack->loopFlag_;
    const bool isHeadMethod = paramPack->isHeadMethod_;

    if (!response)
        return;

    if (paramPack->response_.started.exchange(true, std::memory_order_acq_rel))
    {
        LOG_ERROR << "Sending more than 1 response for request. "
                     "Ignoring later response";
        return;
    }
    if (!conn->connected())
    {
        auto pending = std::move(paramPack->response_.request);
        return;
    }

    auto resp =
        HttpAppFrameworkImpl::instance().handleSessionForResponse(req,
                                                                  response);
    applyConnectionDecision(req, resp);
    AopAdvice::instance().passPreSendingAdvices(req, resp);

    auto newResp = getCompressedResponse(req, resp, isHeadMethod);
    if (conn->getLoop()->isInLoopThread())
    {
        auto pending = std::move(paramPack->response_.request);
        if (requestParser->emptyPipelining())
        {
            assert(*loopFlagPtr);
            *respReadyPtr = true;
            requestParser->getResponseBuffer().emplace_back(std::move(newResp),
                                                            isHeadMethod);
            return;
        }
        if (requestParser->pushResponseToPipelining(req, std::move(newResp)))
        {
            auto &responseBuffer = requestParser->getResponseBuffer();
            requestParser->popReadyResponses(responseBuffer);
            if (!*loopFlagPtr)
            {
                sendResponses(conn, responseBuffer, requestParser->getBuffer());
                responseBuffer.clear();
            }
        }
    }
    else
    {
        conn->getLoop()->queueInLoop(
            [paramPack, newResp = std::move(newResp)]() mutable {
                auto pending = std::move(paramPack->response_.request);
                auto &conn = paramPack->conn_;
                if (!conn->connected())
                {
                    return;
                }
                auto &requestParser = paramPack->requestParser_;
                if (requestParser->pushResponseToPipelining(paramPack->req_,
                                                            std::move(newResp)))
                {
                    std::vector<std::pair<HttpResponsePtr, bool>> responses;
                    requestParser->popReadyResponses(responses);
                    sendResponses(conn, responses, requestParser->getBuffer());
                }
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
#ifdef _WIN32
    char pszFormat[]{"%04llx\r"};
#else
    char pszFormat[]{"%04lx\r"};
#endif
    pszFormat[2] = '0' + char(nHeaderSize - 2);
    snprintf(pBuffer, nHeaderSize, pszFormat, nDataSize);
    pBuffer[nHeaderSize - 1] = '\n';
    LOG_TRACE << "Chunking callback: return chunk of size " << nDataSize;
#ifndef NDEBUG
    cbParams->nDataReturned += nDataSize;
#endif
    return nHeaderSize + nDataSize + 2;
}

void HttpServer::sendResponse(const TcpConnectionPtr &conn,
                              const HttpResponsePtr &response,
                              bool isHeadMethod)
{
    conn->getLoop()->assertInLoopThread();
    auto respImplPtr = static_cast<HttpResponseImpl *>(response.get());
    if (!isHeadMethod)
    {
        auto httpString = respImplPtr->renderToBuffer();
        conn->send(httpString);
        if (!respImplPtr->contentLengthIsAllowed())
            return;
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
    trantor::MsgBuffer &buffer)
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
            // Plain fresh response: render directly into the reused
            // per-connection buffer instead of allocating a new
            // MsgBuffer per request (sendResponse path). Byte-identical
            // output for this case (see renderToBuffer overloads);
            // all other cases keep delegating to sendResponse.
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
                continue;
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
            auto httpString = respImplPtr->renderHeaderForHeadMethod();
            buffer.append(httpString->peek(), httpString->readableBytes());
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

    auto &headers = req->headers();
    const auto connectionIt = headers.find("connection");
    if (connectionIt == headers.end())
        return false;
    const auto upgradeIt = headers.find("upgrade");
    if (upgradeIt == headers.end())
        return false;

    if (containsHttpToken(connectionIt->second, "upgrade") &&
        drogon::utils::ci_equals(upgradeIt->second, "websocket"))
    {
        LOG_TRACE << "new websocket request";
        return true;
    }
    return false;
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

// Mirrors the isCanonical scan in canonicalizePath (HttpUtils.cc,
// Linux branch): true iff canonicalizePath would return the path
// unchanged. Lets the common case skip its std::string copy entirely.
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
    bool isHeadMethod)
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
            requestParser->pushResponseToPipelining(
                req, getCompressedResponse(req, resp, isHeadMethod));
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
        auto newResp = std::make_shared<HttpResponseImpl>(*implPtr);
        newResp->setExpiredTime(-1);
        resp = newResp;
        implPtr = newResp.get();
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
#ifdef USE_BROTLI
    if (app().isBrotliEnabled() &&
        req->getHeaderBy("accept-encoding").find("br") != std::string::npos)
    {
        auto newResp = response;
        auto strCompress =
            drogon::utils::brotliCompress(response->getBody().data(),
                                          response->getBody().length());
        if (!strCompress.empty())
        {
            if (response->expiredTime() >= 0)
            {
                newResp = std::make_shared<HttpResponseImpl>(
                    *static_cast<HttpResponseImpl *>(response.get()));
                newResp->setExpiredTime(-1);
            }
            newResp->setBody(std::move(strCompress));
            newResp->addHeader("Content-Encoding", "br");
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
        req->getHeaderBy("accept-encoding").find("zstd") != std::string::npos)
    {
        auto newResp = response;
        auto strCompress =
            drogon::utils::zstdCompress(response->getBody().data(),
                                        response->getBody().length());
        if (!strCompress.empty())
        {
            if (response->expiredTime() >= 0)
            {
                newResp = std::make_shared<HttpResponseImpl>(
                    *static_cast<HttpResponseImpl *>(response.get()));
                newResp->setExpiredTime(-1);
            }
            newResp->setBody(std::move(strCompress));
            newResp->addHeader("Content-Encoding", "zstd");
        }
        else
        {
            LOG_ERROR << "zstd got 0 length result";
        }
        return newResp;
    }
#endif
    if (app().isGzipEnabled() &&
        req->getHeaderBy("accept-encoding").find("gzip") != std::string::npos)
    {
        auto newResp = response;
        auto strCompress =
            drogon::utils::gzipCompress(response->getBody().data(),
                                        response->getBody().length());
        if (!strCompress.empty())
        {
            if (response->expiredTime() >= 0)
            {
                newResp = std::make_shared<HttpResponseImpl>(
                    *static_cast<HttpResponseImpl *>(response.get()));
                newResp->setExpiredTime(-1);
            }
            newResp->setBody(std::move(strCompress));
            newResp->addHeader("Content-Encoding", "gzip");
        }
        else
        {
            LOG_ERROR << "gzip got 0 length result";
        }
        return newResp;
    }
    return response;
}

// HTTP/2 counterpart of the per-request part of onRequests(): identical
// sync-advice, decompression, session and compression steps, identical
// onHttpRequest routing below them, but no HttpRequestParser, no pipelining
// queues and no applyConnectionDecision (HTTP/2 connections have no
// per-response close semantics). The PendingHttpRequest guard keeps
// drainRequests() accounting identical to the HTTP/1.1 path; interim 1xx
// responses pass through without consuming it (and without session or
// pre-sending advices, which only make sense for the final response).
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
            if (!response)
            {
                return;
            }
            const int status = static_cast<int>(response->statusCode());
            if (status >= 100 && status < 200)
            {
                callback(response);
                return;
            }
            auto resp = HttpAppFrameworkImpl::instance()
                            .handleSessionForResponse(req, response);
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
