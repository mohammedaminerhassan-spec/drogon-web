#include "MiddlewaresFunction.h"
#include "HttpRequestImpl.h"
#include "HttpAppFrameworkImpl.h"
#include <drogon/HttpMiddleware.h>
#include <drogon/HttpResponse.h>

#include <atomic>
#include <queue>
#include <stdexcept>

namespace drogon
{
namespace middlewares_function
{
static void doFilterChains(
    const std::vector<std::shared_ptr<HttpFilterBase>> &filters,
    size_t index,
    const HttpRequestImplPtr &req,
    std::shared_ptr<const std::function<void(const HttpResponsePtr &)>>
        &&callbackPtr)
{
    if (index < filters.size())
    {
        auto &filter = filters[index];
        // Exactly-once guard: a filter that answers (or chains) and then
        // throws must not deliver a second response from the catch path.
        auto answered = std::make_shared<std::atomic<bool>>(false);
        try
        {
            filter->doFilter(
                req,
                [callbackPtr, answered](const HttpResponsePtr &resp) {
                    if (!answered->exchange(true))
                        (*callbackPtr)(resp);
                },
                [index, req, callbackPtr, &filters, answered]() mutable {
                    if (answered->exchange(true))
                        return;
                    auto ioLoop = req->getLoop();
                if (ioLoop && !ioLoop->isInLoopThread())
                {
                    // The queued continuation must own the chain:
                    // copying the vector here allocates only on this
                    // off-loop hop and keeps it alive until it runs.
                    auto filtersCopy =
                        std::make_shared<const std::vector<
                            std::shared_ptr<HttpFilterBase>>>(filters);
                    ioLoop->queueInLoop(
                        [filtersCopy,
                         index,
                         req,
                         callbackPtr = std::move(callbackPtr)]() mutable {
                            doFilterChains(*filtersCopy,
                                           index + 1,
                                           req,
                                           std::move(callbackPtr));
                        });
                }
                else
                {
                    doFilterChains(filters,
                                   index + 1,
                                   req,
                                   std::move(callbackPtr));
                }
                });
        }
        catch (const std::exception &e)
        {
            if (!answered->exchange(true))
            {
                internal::handleException(
                    e,
                    req,
                    [callbackPtr](const HttpResponsePtr &resp) {
                        (*callbackPtr)(resp);
                    });
            }
        }
        catch (...)
        {
            if (!answered->exchange(true))
            {
                internal::handleException(
                    std::runtime_error(
                        "Unknown non-standard exception in filter"),
                    req,
                    [callbackPtr](const HttpResponsePtr &resp) {
                        (*callbackPtr)(resp);
                    });
            }
        }
    }
    else
    {
        (*callbackPtr)(nullptr);
    }
}

void doFilters(const std::vector<std::shared_ptr<HttpFilterBase>> &filters,
               const HttpRequestImplPtr &req,
               std::function<void(const HttpResponsePtr &)> &&callback)
{
    auto callbackPtr =
        std::make_shared<std::decay_t<decltype(callback)>>(std::move(callback));
    doFilterChains(filters, 0, req, std::move(callbackPtr));
}
static void passMiddlewareChains(
    const std::vector<std::shared_ptr<HttpMiddlewareBase>> &middlewares,
    size_t index,
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&outerCallback,
    std::function<void(std::function<void(const HttpResponsePtr &)> &&)>
        &&innermostHandler)
{
    if (index < middlewares.size())
    {
        auto &middleware = middlewares[index];
        // Keep a copy of the outer callback for the exception path: the
        // original is moved into invoke(), so a throwing middleware
        // would otherwise leave nothing callable. The answered flag
        // makes the outer callback exactly-once across both paths.
        auto outerCallbackCopy = outerCallback;
        auto answered = std::make_shared<std::atomic<bool>>(false);
        std::function<void(const HttpResponsePtr &)> guardedOuter =
            [outerCallbackCopy, answered](const HttpResponsePtr &resp) {
                if (!answered->exchange(true))
                    outerCallbackCopy(resp);
            };
        auto failWithException =
            [answered, outerCallbackCopy, req](const std::exception &e) {
                if (answered->exchange(true))
                    return;
                internal::handleException(
                    e,
                    req,
                    [outerCopy = outerCallbackCopy](
                        const HttpResponsePtr &resp) {
                        outerCopy(resp);
                    });
            };
        try
        {
            middleware->invoke(
                req,
            [index,
             req,
             innermostHandler = std::move(innermostHandler),
             &middlewares](std::function<void(const HttpResponsePtr &)>
                               &&userPostCb) mutable {
                auto ioLoop = req->getLoop();
                if (ioLoop && !ioLoop->isInLoopThread())
                {
                    // Own the chain for the queued continuation; the
                    // copy only happens on this off-loop hop.
                    auto middlewaresCopy =
                        std::make_shared<const std::vector<
                            std::shared_ptr<HttpMiddlewareBase>>>(
                            middlewares);
                    ioLoop->queueInLoop(
                        [middlewaresCopy,
                         index,
                         req,
                         innermostHandler = std::move(innermostHandler),
                         userPostCb = std::move(userPostCb)]() mutable {
                            passMiddlewareChains(*middlewaresCopy,
                                                 index + 1,
                                                 req,
                                                 std::move(userPostCb),
                                                 std::move(innermostHandler)

                            );
                        });
                }
                else
                {
                    passMiddlewareChains(middlewares,
                                         index + 1,
                                         req,
                                         std::move(userPostCb),
                                         std::move(innermostHandler));
                }
                },
                std::move(guardedOuter));
        }
        catch (const std::exception &e)
        {
            failWithException(e);
        }
        catch (...)
        {
            failWithException(std::runtime_error(
                "Unknown non-standard exception in middleware"));
        }
    }
    else
    {
        innermostHandler(std::move(outerCallback));
    }
}

std::vector<std::shared_ptr<HttpMiddlewareBase>> createMiddlewares(
    const std::vector<std::string> &middlewareNames)
{
    std::vector<std::shared_ptr<HttpMiddlewareBase>> middlewares;
    for (const auto &name : middlewareNames)
    {
        auto object_ = DrClassMap::getSingleInstance(name);
        if (auto middleware =
                std::dynamic_pointer_cast<HttpMiddlewareBase>(object_))
        {
            middlewares.push_back(middleware);
        }
        else
        {
            LOG_ERROR << "middleware " << name << " not found";
        }
    }
    return middlewares;
}

void passMiddlewares(
    const std::vector<std::shared_ptr<HttpMiddlewareBase>> &middlewares,
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&outermostCallback,
    std::function<void(std::function<void(const HttpResponsePtr &)> &&)>
        &&innermostHandler)
{
    passMiddlewareChains(middlewares,
                         0,
                         req,
                         std::move(outermostCallback),
                         std::move(innermostHandler));
}

}
}
