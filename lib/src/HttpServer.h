#pragma once

#include <drogon/Transport.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/TcpServer.h>
#include <ultrantor/utils/NonCopyable.h>
#include <chrono>
#include <functional>
#include <string>
#include <vector>
#include "impl_forwards.h"

struct CallbackParamPack;

namespace drogon
{
struct ControllerBinderBase;
class Http2Session;
struct HttpConnectionContext
{
    std::shared_ptr<HttpRequestParser> parser;
    std::shared_ptr<Http2Session> http2Session;
    bool http2Decided{false};
    bool acceptedPending{false};
    std::chrono::steady_clock::time_point acceptedAt{};
    ultrantor::TimerId probeTimerId{ultrantor::InvalidTimerId};
    bool probeTimerArmed{false};
};
class HttpServer : ultrantor::NonCopyable
{
  public:
    HttpServer(ultrantor::EventLoop *loop,
               const ultrantor::InetAddress &listenAddr,
               std::string name);

    ~HttpServer();

    void setIoLoops(const std::vector<ultrantor::EventLoop *> &ioLoops)
    {
        server_.setIoLoops(ioLoops);
    }

    void start();
    void stop();
    static void drainRequests(ultrantor::EventLoop *loop,
                              std::function<void()> drained);

    void enableSSL(ultrantor::TLSPolicyPtr policy);

    void reloadSSL()
    {
        server_.reloadSSL();
    }

    const ultrantor::InetAddress &address() const
    {
        return server_.address();
    }

    void setBeforeListenSockOptCallback(std::function<void(int)> cb)
    {
        beforeListenSetSockOptCallback_ = std::move(cb);
    }

    void setAfterAcceptSockOptCallback(std::function<void(int)> cb)
    {
        afterAcceptSetSockOptCallback_ = std::move(cb);
    }

    void setConnectionCallback(
        std::function<void(const ultrantor::TcpConnectionPtr &)> cb)
    {
        connectionCallback_ = std::move(cb);
    }

  private:
    friend class HttpInternalForwardHelper;

    static void onConnection(const ultrantor::TcpConnectionPtr &conn);
    static void onMessage(const ultrantor::TcpConnectionPtr &,
                          ultrantor::MsgBuffer *);
    static void onRequests(const ultrantor::TcpConnectionPtr &,
                           const std::vector<HttpRequestImplPtr> &,
                           const std::shared_ptr<HttpRequestParser> &);

    struct HttpRequestParamPack
    {
        std::shared_ptr<ControllerBinderBase> binderPtr;
        std::function<void(const HttpResponsePtr &)> callback;
    };

    struct WsRequestParamPack
    {
        std::shared_ptr<ControllerBinderBase> binderPtr;
        std::function<void(const HttpResponsePtr &)> callback;
        WebSocketConnectionImplPtr wsConnPtr;
    };
    static void onHttpRequest(const HttpRequestImplPtr &,
                              std::function<void(const HttpResponsePtr &)> &&);
    static void onHttp2Request(
        const HttpRequestImplPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback);
    static void httpRequestRouting(
        const HttpRequestImplPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback);
    static void httpRequestHandling(
        const HttpRequestImplPtr &req,
        std::shared_ptr<ControllerBinderBase> &&binderPtr,
        std::function<void(const HttpResponsePtr &)> &&callback);
    static void onWebsocketRequest(
        const HttpRequestImplPtr &,
        std::function<void(const HttpResponsePtr &)> &&,
        WebSocketConnectionImplPtr &&);
    static void websocketRequestRouting(
        const HttpRequestImplPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback,
        WebSocketConnectionImplPtr &&wsConnPtr);
    static void websocketRequestHandling(
        const HttpRequestImplPtr &req,
        std::shared_ptr<ControllerBinderBase> &&binderPtr,
        std::function<void(const HttpResponsePtr &)> &&callback,
        WebSocketConnectionImplPtr &&wsConnPtr);
    template <typename Pack>
    static void requestPostRouting(const HttpRequestImplPtr &req, Pack &&pack);
    template <typename Pack>
    static void requestPassMiddlewares(const HttpRequestImplPtr &req,
                                       Pack &&pack);
    template <typename Pack>
    static void requestPreHandling(const HttpRequestImplPtr &req, Pack &&pack);
    static void handleResponse(
        const HttpResponsePtr &response,
        const std::shared_ptr<CallbackParamPack> &paramPack);
    // Loop-thread tail for responses completed off the loop (async
    // handlers, off-loop compression): releases the in-flight slot
    // and pushes the response through the pipelining queue.
    static void finishResponseOnLoop(
        const std::shared_ptr<CallbackParamPack> &paramPack,
        HttpResponsePtr &&newResp);
    // Attempts request-body decompression on the shared bounded
    // executor for large compressed bodies; returns false when the
    // request is not a candidate (caller then decompresses inline).
    static bool tryDecompressRequestOffloop(
        const std::shared_ptr<CallbackParamPack> &paramPack);
    static void sendResponse(const ultrantor::TcpConnectionPtr &,
                             const HttpResponsePtr &,
                             bool isHeadMethod);
    static void sendResponses(
        const ultrantor::TcpConnectionPtr &conn,
        const std::vector<std::pair<HttpResponsePtr, bool>> &responses,
        ultrantor::MsgBuffer &buffer);

    ultrantor::TcpServer server_;

    std::function<void(int)> beforeListenSetSockOptCallback_;
    std::function<void(int)> afterAcceptSetSockOptCallback_;
    std::function<void(const ultrantor::TcpConnectionPtr &)> connectionCallback_;
};

class HttpInternalForwardHelper
{
  public:
    static void forward(const HttpRequestImplPtr &req,
                        std::function<void(const HttpResponsePtr &)> &&callback)
    {
        return HttpServer::onHttpRequest(req, std::move(callback));
    }
    static void forwardHttp2(
        const HttpRequestImplPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback)
    {
        return HttpServer::onHttp2Request(req, std::move(callback));
    }
};

}
