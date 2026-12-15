#include "HttpControllerBinder.h"
#include "HttpResponseImpl.h"
#include <drogon/HttpAppFramework.h>
#include <drogon/HttpSimpleController.h>
#include <drogon/WebSocketController.h>
#include <stdexcept>

namespace drogon
{

void HttpSimpleControllerBinder::handleRequest(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback) const
{
    assert(controller_);

    try
    {
        auto cb = callback;
        controller_->asyncHandleHttpRequest(req, std::move(cb));
    }
    catch (const std::exception &e)
    {
        app().getExceptionHandler()(e, req, std::move(callback));
        return;
    }
    catch (...)
    {
        app().getExceptionHandler()(
            std::runtime_error(
                "Unknown non-standard exception in simple controller"),
            req,
            std::move(callback));
        return;
    }
}

void HttpControllerBinder::handleRequest(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback) const
{
    if (!req->routingParameterViews().empty())
    {
        binderPtr_->handleHttpRequestCursorView(req->routingParameterViews(),
                                                req,
                                                std::move(callback));
    }
    else
    {
        binderPtr_->handleHttpRequestCursor(req->getRoutingParameters(),
                                            req,
                                            std::move(callback));
    }
}

void WebsocketControllerBinder::handleRequest(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback) const
{
    std::string wsKey = req->getHeaderBy("sec-websocket-key");
    wsKey.append("258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    unsigned char accKey[20];
    auto sha1 = ultrantor::utils::sha1(wsKey.c_str(), wsKey.length());
    memcpy(accKey, &sha1, sizeof(sha1));
    auto base64Key = utils::base64Encode(accKey, sizeof(accKey));
    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(k101SwitchingProtocols);
    resp->addHeader("Upgrade", "websocket");
    resp->addHeader("Connection", "Upgrade");
    resp->addHeader("Sec-WebSocket-Accept", base64Key);
    if (app().isWebSocketPermessageDeflateEnabled() &&
        req->getHeaderBy("sec-websocket-extensions").find(
            "permessage-deflate") != std::string::npos)
    {
        resp->addHeader("Sec-WebSocket-Extensions", "permessage-deflate");
    }
    callback(resp);
}

void WebsocketControllerBinder::handleNewConnection(
    const HttpRequestImplPtr &req,
    const WebSocketConnectionImplPtr &wsConnPtr) const
{
    auto ctrlPtr = controller_;
    assert(ctrlPtr);
    wsConnPtr->setMessageCallback(
        [ctrlPtr](std::string &&message,
                  const WebSocketConnectionImplPtr &connPtr,
                  const WebSocketMessageType &type) {
            try
            {
                ctrlPtr->handleNewMessage(connPtr,
                                          std::move(message),
                                          type);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "Exception in WebSocket handleNewMessage: "
                          << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "Unknown exception in WebSocket "
                             "handleNewMessage";
            }
        });
    wsConnPtr->setCloseCallback(
        [ctrlPtr](const WebSocketConnectionImplPtr &connPtr) {
            try
            {
                ctrlPtr->handleConnectionClosed(connPtr);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "Exception in WebSocket "
                             "handleConnectionClosed: "
                          << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "Unknown exception in WebSocket "
                             "handleConnectionClosed";
            }
        });
    if (app().isWebSocketPermessageDeflateEnabled() &&
        req->getHeaderBy("sec-websocket-extensions").find(
            "permessage-deflate") != std::string::npos)
    {
        wsConnPtr->setPermessageDeflateEnabled(true);
    }
    try
    {
        ctrlPtr->handleNewConnection(req, wsConnPtr);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "Exception in WebSocket handleNewConnection: "
                  << e.what();
        wsConnPtr->shutdown();
    }
    catch (...)
    {
        LOG_ERROR << "Unknown exception in WebSocket handleNewConnection";
        wsConnPtr->shutdown();
    }
}

}
