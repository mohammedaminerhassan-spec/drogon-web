#pragma once

#include "ControllerBinderBase.h"
#include "HttpRequestImpl.h"
#include "WebSocketConnectionImpl.h"
#include <drogon/HttpBinder.h>
#include <atomic>

namespace drogon
{

class HttpSimpleControllerBinder : public ControllerBinderBase
{
  public:
    void handleRequest(
        const HttpRequestImplPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback) const override;

    bool isHandlerReady() const override
    {
        return handlerReady_.load(std::memory_order_acquire);
    }

    std::shared_ptr<HttpSimpleControllerBase> controller_;
    // Set (release) by the registration lambda on the main loop once
    // the controller instance is attached; read (acquire) by the IO
    // loops in routing. False means "controller class not found or not
    // resolved yet": routing treats the entry as absent.
    std::atomic<bool> handlerReady_{false};
};

class HttpControllerBinder : public ControllerBinderBase
{
  public:
    void handleRequest(
        const HttpRequestImplPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback) const override;

    bool isStreamHandler() const override
    {
        assert(binderPtr_);
        return binderPtr_->isStreamHandler();
    }

    internal::HttpBinderBasePtr binderPtr_;
    std::vector<size_t> parameterPlaces_;
    std::vector<std::pair<std::string, size_t>> queryParametersPlaces_;
};

struct WebsocketControllerBinder : public ControllerBinderBase
{
    std::shared_ptr<WebSocketControllerBase> controller_;

    void handleRequest(
        const HttpRequestImplPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback) const override;

    bool isHandlerReady() const override
    {
        return handlerReady_.load(std::memory_order_acquire);
    }

    void handleNewConnection(const HttpRequestImplPtr &req,
                             const WebSocketConnectionImplPtr &wsConnPtr) const;

    // See HttpSimpleControllerBinder::handlerReady_.
    std::atomic<bool> handlerReady_{false};
};

}
