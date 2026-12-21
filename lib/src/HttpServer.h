#pragma once

// drogon::HttpServer is drogon's framework binding on top of
// ultrantor::http::HttpServer. All HTTP/1.1 wire work (parsing, routing
// table matching, response serialization, pipelining order) lives in
// ultrantor; this class only translates between the wire views/writers and
// drogon's request/response objects, then runs drogon's routing pipeline.

#include <drogon/Transport.h>
#include <ultrantor/http/HttpServer.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/NonCopyable.h>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "impl_forwards.h"

struct CallbackParamPack;

namespace drogon
{
struct ControllerBinderBase;
class Http2Session;

// Per-connection drogon binding state, kept outside the wire connection
// context (which ultrantor owns).
struct HttpConnectionBindingState
{
    WebSocketConnectionImplPtr wsConn;
    bool acceptedPending{false};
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
    // Waits until no request is in flight on `loop`, then invokes `drained`.
    // If `deadline` passes first, remaining connections are force-closed so a
    // stuck handler cannot block shutdown indefinitely.
    static void drainRequests(ultrantor::EventLoop *loop,
                              std::function<void()> drained,
                              std::chrono::steady_clock::time_point deadline);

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

    void onConnection(const ultrantor::TcpConnectionPtr &conn);
    void onConnectionClosed(const ultrantor::TcpConnectionPtr &conn);
    void onUpgrade(const ultrantor::TcpConnectionPtr &conn,
                   ultrantor::MsgBuffer *buf);

    // ultrantor entry point: translate one wire request and run drogon's
    // routing pipeline for it.
    void onUltrantorRequest(const ultrantor::http::HttpRequestView &view,
                            std::shared_ptr<ultrantor::http::HttpResponseWriter> writer,
                            const ultrantor::TcpConnectionPtr &conn);
    void dispatchRequest(const HttpRequestImplPtr &req,
                         const std::shared_ptr<ultrantor::http::HttpResponseWriter> &writer,
                         const ultrantor::TcpConnectionPtr &conn);

    std::shared_ptr<HttpConnectionBindingState> bindingState(
        const ultrantor::TcpConnectionPtr &conn, bool create);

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
    static bool tryDecompressRequestOffloop(
        const std::shared_ptr<CallbackParamPack> &paramPack);
    static void handleResponse(
        const HttpResponsePtr &response,
        const std::shared_ptr<CallbackParamPack> &paramPack);
    static void finishResponseOnLoop(
        const std::shared_ptr<CallbackParamPack> &paramPack,
        HttpResponsePtr &&newResp);
    static void sendResponseToWriter(
        const std::shared_ptr<ultrantor::http::HttpResponseWriter> &writer,
        const HttpResponsePtr &response,
        bool isHeadMethod);

    ultrantor::http::HttpServer server_;

    std::function<void(int)> beforeListenSetSockOptCallback_;
    std::function<void(int)> afterAcceptSetSockOptCallback_;
    std::function<void(const ultrantor::TcpConnectionPtr &)> connectionCallback_;

    std::mutex bindingStatesMutex_;
    std::unordered_map<const ultrantor::TcpConnection *,
                       std::shared_ptr<HttpConnectionBindingState>>
        bindingStates_;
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
