#include <drogon/HttpBinder.h>
#include <drogon/HttpAppFramework.h>

namespace drogon
{
namespace internal
{
void handleException(const std::exception &e,
                     const HttpRequestPtr &req,
                     std::function<void(const HttpResponsePtr &)> &&callback)
{
    app().getExceptionHandler()(e, req, std::move(callback));
}

void handleBadPathParameter(
    const std::exception &e,
    const HttpRequestPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    std::string pathWithQuery = req->path();
    if (!req->query().empty())
        pathWithQuery += "?" + req->query();
    LOG_ERROR << "Invalid path parameter in " << pathWithQuery
              << ", what(): " << e.what();
    callback(app().getCustomErrorHandler()(k400BadRequest, req));
}
}
}
