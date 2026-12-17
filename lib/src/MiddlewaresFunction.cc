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
// Shared per-request state for the filter chain: the continuation
// callback plus its exactly-once flag in ONE allocation (previously
// the callback shared_ptr plus a make_shared<atomic<bool>> per filter
// per request). The flag preserves the old guard semantics: a filter
// that answers (or chains) and then throws must not deliver a second
// response from the catch path.
struct FilterChainContext
{
    std::atomic<bool> answered{false};
    std::function<void(const HttpResponsePtr &)> callback;
};

// Shared per-middleware state: the outer callback plus its
// exactly-once flag in ONE allocation (previously the callback copy
// plus a make_shared<atomic<bool>> per middleware per request). The
// gate keeps the outer callback alive for the exception path (the
// original is moved into invoke(), so a throwing middleware would
// otherwise leave nothing callable).
struct MiddlewareGate
{
    std::atomic<bool> answered{false};
    std::function<void(const HttpResponsePtr &)> outer;
};

// Exception path of passMiddlewareChains: exactly-once guarded by the
// gate, then the outer callback is invoked unconditionally (the guard
// was just flipped here, mirroring the previous failWithException
// lambda).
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

static void doFilterChains(
    const std::vector<std::shared_ptr<HttpFilterBase>> &filters,
    size_t index,
    const HttpRequestImplPtr &req,
    std::shared_ptr<FilterChainContext> &&context)
{
    if (index < filters.size())
    {
        auto &filter = filters[index];
        // Per-filter hand-off flag: set when THIS filter invokes the
        // chain callback (fccb). The catch paths below must not deliver
        // an exception response after the chain already moved on (the
        // downstream filters / exhaustion own delivery from that
        // point). Critically, the hand-off must NOT flip the shared
        // `answered` flag: doing so made a pass-filter followed by an
        // answering filter deliver nothing (the answer was swallowed
        // by the hand-off's exchange). handedOff lives on this stack
        // frame and is only touched synchronously (fccb is invoked
        // inside doFilter, mirroring the &filters capture below).
        bool handedOff = false;
        try
        {
            filter->doFilter(
                req,
                [context](const HttpResponsePtr &resp) {
                    if (!context->answered.exchange(true))
                        context->callback(resp);
                },
                [index, req, context, &filters, &handedOff]() mutable {
                    if (context->answered.load())
                        return;
                    handedOff = true;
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
                             context = std::move(context)]() mutable {
                                doFilterChains(*filtersCopy,
                                               index + 1,
                                               req,
                                               std::move(context));
                            });
                    }
                    else
                    {
                        doFilterChains(filters,
                                       index + 1,
                                       req,
                                       std::move(context));
                    }
                });
        }
        catch (const std::exception &e)
        {
            if (!context->answered.exchange(true) && !handedOff)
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
            if (!context->answered.exchange(true) && !handedOff)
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
    doFilterChains(filters, 0, req, std::move(context));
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
