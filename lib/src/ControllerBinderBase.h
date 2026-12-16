#pragma once

#include <string>
#include <vector>
#include <memory>
#include <drogon/IOThreadStorage.h>
#include <drogon/HttpResponse.h>
#include "HttpRequestImpl.h"

namespace drogon
{
class HttpMiddlewareBase;
struct ControllerBinderBase
{
    std::string handlerName_;
    std::vector<std::string> middlewareNames_;
    std::vector<std::shared_ptr<HttpMiddlewareBase>> middlewares_;
    IOThreadStorage<HttpResponsePtr> responseCache_;
    std::shared_ptr<std::string> corsMethods_;
    bool isCORS_{false};

    virtual ~ControllerBinderBase() = default;
    virtual void handleRequest(
        const HttpRequestImplPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback) const = 0;

    virtual bool isStreamHandler() const
    {
        return false;
    }

    // Routing consults this before dispatch. Binders whose backing
    // controller is resolved asynchronously (simple/WS controllers:
    // the registration lambda on the main loop attaches the controller
    // instance) report false until resolved, or when the controller
    // class was not found at all. Routing then treats the entry as
    // absent instead of racing an erase from the main loop against
    // the lock-free IO-loop map reads, and instead of dispatching to a
    // binder with a null controller.
    virtual bool isHandlerReady() const
    {
        return true;
    }
};

struct RouteResult
{
    enum
    {
        Success,
        MethodNotAllowed,
        NotFound
    } result;

    std::shared_ptr<ControllerBinderBase> binderPtr;
};

}
