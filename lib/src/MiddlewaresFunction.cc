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
namespace
{
struct FilterChainContext
{
    std::atomic<bool> answered{false};
    std::function<void(const HttpResponsePtr &)> callback;
    // Heap-owned chain state: a filter (notably HttpCoroFilter) may invoke
    // the chain callback long after doFilterChains() has returned, so no
    // stack-local or by-reference state may be captured by the continuation.
    std::shared_ptr<const std::vector<std::shared_ptr<HttpFilterBase>>> filters;
    std::shared_ptr<std::atomic<bool>> handedOff{
        std::make_shared<std::atomic<bool>>(false)};
};

struct MiddlewareGate
{
    std::atomic<bool> answered{false};
    std::function<void(const HttpResponsePtr &)> outer;
};

void failMiddlewareWithException(const std::shared_ptr<MiddlewareGate> &gate,
                                 const HttpRequestImplPtr &req,
                                 const std::exception &e)
{
    if (gate->answered.exchange(true))
        return;
    internal::handleException(
        e,
        req,
        [gate](const HttpResponsePtr &resp) {
            gate->outer(resp);
        });
}
}

static void doFilterChains(size_t index,
                           const HttpRequestImplPtr &req,
                           std::shared_ptr<FilterChainContext> context)
{
    const auto &filters = *context->filters;
    if (index < filters.size())
    {
        auto &filter = filters[index];
        try
        {
            filter->doFilter(
                req,
                [context](const HttpResponsePtr &resp) {
                    if (!context->answered.exchange(true))
                        context->callback(resp);
                },
                // The continuation captures only heap-owned state: filters
                // using coroutines or async I/O may call it after this stack
                // frame is gone.
                [index, req, context]() mutable {
                    if (context->answered.load())
                        return;
                    context->handedOff->store(true, std::memory_order_relaxed);
                    auto ioLoop = req->getLoop();
                    if (ioLoop && !ioLoop->isInLoopThread())
                    {
                        ioLoop->queueInLoop(
                            [index, req, context = std::move(context)]()
                            mutable {
                                doFilterChains(index + 1,
                                               req,
                                               std::move(context));
                            });
                    }
                    else
                    {
                        doFilterChains(index + 1, req, std::move(context));
                    }
                });
        }
        catch (const std::exception &e)
        {
            if (!context->answered.exchange(true) &&
                !context->handedOff->load(std::memory_order_relaxed))
            {
                internal::handleException(
                    e,
                    req,
                    [context](const HttpResponsePtr &resp) {
                        context->callback(resp);
                    });
            }
        }
        catch (...)
        {
            if (!context->answered.exchange(true) &&
                !context->handedOff->load(std::memory_order_relaxed))
            {
                internal::handleException(
                    std::runtime_error(
                        "Unknown non-standard exception in filter"),
                    req,
                    [context](const HttpResponsePtr &resp) {
                        context->callback(resp);
                    });
            }
        }
    }
    else
    {
        context->callback(nullptr);
    }
}

void doFilters(const std::vector<std::shared_ptr<HttpFilterBase>> &filters,
               const HttpRequestImplPtr &req,
               std::function<void(const HttpResponsePtr &)> &&callback)
{
    auto context = std::make_shared<FilterChainContext>();
    context->callback = std::move(callback);
    context->filters = std::make_shared<const std::vector<
        std::shared_ptr<HttpFilterBase>>>(filters);
    doFilterChains(0, req, std::move(context));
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
        auto gate = std::make_shared<MiddlewareGate>();
        gate->outer = std::move(outerCallback);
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
                                                     std::move(
                                                         innermostHandler));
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
                [gate](const HttpResponsePtr &resp) {
                    if (!gate->answered.exchange(true))
                        gate->outer(resp);
                });
        }
        catch (const std::exception &e)
        {
            failMiddlewareWithException(gate, req, e);
        }
        catch (...)
        {
            failMiddlewareWithException(gate,
                                        req,
                                        std::runtime_error(
                                            "Unknown non-standard exception "
                                            "in middleware"));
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
