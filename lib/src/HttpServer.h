#pragma once

#include <trantor/net/TcpServer.h>
#include <trantor/utils/NonCopyable.h>
#include <functional>
#include <string>
#include <vector>
#include "impl_forwards.h"

struct CallbackParamPack;

namespace drogon
{
struct ControllerBinderBase;
class Http2Session;

// Per-connection context stored in the TcpConnection. Holds the HTTP/1.1
// parser (created for every connection, as before) plus, once the
// connection is classified as HTTP/2, the nghttp2-backed session.
// http2Decided becomes true as soon as the classification is made either
// way, so the preface probe runs only on the first bytes of a connection.
struct HttpConnectionContext
{
    std::shared_ptr<HttpRequestParser> parser;
    std::shared_ptr<Http2Session> http2Session;
    bool http2Decided{false};
};

class HttpServer : trantor::NonCopyable
{
  public:
    HttpServer(trantor::EventLoop *loop,
               const trantor::InetAddress &listenAddr,
               std::string name);

    ~HttpServer();

    void setIoLoops(const std::vector<trantor::EventLoop *> &ioLoops)
    {
        server_.setIoLoops(ioLoops);
    }

    void start();
    void stop();
    static void drainRequests(trantor::EventLoop *loop,
                              std::function<void()> drained);

    void enableSSL(trantor::TLSPolicyPtr policy);

    void reloadSSL()
    {
        server_.reloadSSL();
    }

    const trantor::InetAddress &address() const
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
        std::function<void(const trantor::TcpConnectionPtr &)> cb)
    {
        connectionCallback_ = std::move(cb);
    }

  private:
    friend class HttpInternalForwardHelper;

    static void onConnection(const trantor::TcpConnectionPtr &conn);
    static void onMessage(const trantor::TcpConnectionPtr &,
                          trantor::MsgBuffer *);
    static void onRequests(const trantor::TcpConnectionPtr &,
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
    // HTTP/2 entry point: same per-request pipeline as onRequests (sync
    // advices, decompression, session handling, compression) minus the
    // HTTP/1.1 parser/pipelining machinery, then onHttpRequest routing.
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
        const std::shared_ptr<CallbackParamPack> &paramPack,
        bool *respReadyPtr);
    static void sendResponse(const trantor::TcpConnectionPtr &,
                             const HttpResponsePtr &,
                             bool isHeadMethod);
    static void sendResponses(
        const trantor::TcpConnectionPtr &conn,
        const std::vector<std::pair<HttpResponsePtr, bool>> &responses,
        trantor::MsgBuffer &buffer);

    trantor::TcpServer server_;

    std::function<void(int)> beforeListenSetSockOptCallback_;
    std::function<void(int)> afterAcceptSetSockOptCallback_;
    std::function<void(const trantor::TcpConnectionPtr &)> connectionCallback_;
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
