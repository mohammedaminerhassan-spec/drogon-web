#include "AOPAdvice.h"
#include "HttpRequestImpl.h"
#include "HttpResponseImpl.h"
#include <ultrantor/net/TcpConnection.h>

#include <atomic>
#include <stdexcept>

namespace drogon
{

static HttpResponsePtr makeAdviceErrorResponse()
{
    return HttpResponse::newHttpResponse(k500InternalServerError,
                                         CT_TEXT_HTML);
}

// Observer-style advices must never break request processing: log the
// failure and continue with the remaining advices.
template <typename Fn>
static void runObserver(Fn &&fn, const char *adviceName)
{
    try
    {
        fn();
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "Exception in " << adviceName << " advice: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "Unknown exception in " << adviceName << " advice";
    }
}

static void doAdviceChain(
    const std::vector<std::function<void(const HttpRequestPtr &,
                                         AdviceCallback &&,
                                         AdviceChainCallback &&)>> &adviceChain,
    size_t index,
    const HttpRequestImplPtr &req,
    std::shared_ptr<const std::function<void(const HttpResponsePtr &)>>
        &&callbackPtr);

bool AopAdvice::passNewConnectionAdvices(
    const ultrantor::TcpConnectionPtr &conn) const
{
    for (auto &advice : newConnectionAdvices_)
    {
        bool accepted = false;
        try
        {
            accepted = advice(conn->localAddr(), conn->peerAddr());
        }
        catch (const std::exception &e)
        {
            // Fail closed: a throwing gate advice must not admit peers.
            LOG_ERROR << "Exception in new-connection advice: " << e.what();
            return false;
        }
        catch (...)
        {
            LOG_ERROR << "Unknown exception in new-connection advice";
            return false;
        }
        if (!accepted)
        {
            return false;
        }
    }
    return true;
}

void AopAdvice::passResponseCreationAdvices(const HttpResponsePtr &resp) const
{
    if (!responseCreationAdvices_.empty())
    {
        for (auto &advice : responseCreationAdvices_)
        {
            runObserver([&advice, &resp]() { advice(resp); },
                        "response-creation");
        }
    }
}

HttpResponsePtr AopAdvice::passSyncAdvices(const HttpRequestPtr &req) const
{
    for (auto &advice : syncAdvices_)
    {
        try
        {
            if (auto resp = advice(req))
            {
                return resp;
            }
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "Exception in sync advice: " << e.what();
            return makeAdviceErrorResponse();
        }
        catch (...)
        {
            LOG_ERROR << "Unknown exception in sync advice";
            return makeAdviceErrorResponse();
        }
    }
    return nullptr;
}

void AopAdvice::passPreRoutingObservers(const HttpRequestImplPtr &req) const
{
    if (!preRoutingObservers_.empty())
    {
        for (auto &observer : preRoutingObservers_)
        {
            runObserver([&observer, &req]() { observer(req); },
                        "pre-routing observer");
        }
    }
}

void AopAdvice::passPreRoutingAdvices(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback) const
{
    if (preRoutingAdvices_.empty())
    {
        callback(nullptr);
        return;
    }

    auto callbackPtr =
        std::make_shared<std::decay_t<decltype(callback)>>(std::move(callback));
    doAdviceChain(preRoutingAdvices_, 0, req, std::move(callbackPtr));
}

void AopAdvice::passPostRoutingObservers(const HttpRequestImplPtr &req) const
{
    if (!postRoutingObservers_.empty())
    {
        for (auto &observer : postRoutingObservers_)
        {
            runObserver([&observer, &req]() { observer(req); },
                        "post-routing observer");
        }
    }
}

void AopAdvice::passPostRoutingAdvices(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback) const
{
    if (postRoutingAdvices_.empty())
    {
        callback(nullptr);
        return;
    }

    auto callbackPtr =
        std::make_shared<std::decay_t<decltype(callback)>>(std::move(callback));
    doAdviceChain(postRoutingAdvices_, 0, req, std::move(callbackPtr));
}

void AopAdvice::passPreHandlingObservers(const HttpRequestImplPtr &req) const
{
    if (!preHandlingObservers_.empty())
    {
        for (auto &observer : preHandlingObservers_)
        {
            runObserver([&observer, &req]() { observer(req); },
                        "pre-handling observer");
        }
    }
}

void AopAdvice::passPreHandlingAdvices(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback) const
{
    if (preHandlingAdvices_.empty())
    {
        callback(nullptr);
        return;
    }

    auto callbackPtr =
        std::make_shared<std::decay_t<decltype(callback)>>(std::move(callback));
    doAdviceChain(preHandlingAdvices_, 0, req, std::move(callbackPtr));
}

void AopAdvice::passPostHandlingAdvices(const HttpRequestImplPtr &req,
                                        const HttpResponsePtr &resp) const
{
    for (auto &advice : postHandlingAdvices_)
    {
        runObserver([&advice, &req, &resp]() { advice(req, resp); },
                    "post-handling");
    }
}

void AopAdvice::passPreSendingAdvices(const HttpRequestImplPtr &req,
                                      const HttpResponsePtr &resp) const
{
    for (auto &advice : preSendingAdvices_)
    {
        runObserver([&advice, &req, &resp]() { advice(req, resp); },
                    "pre-sending");
    }
}

static void doAdviceChain(
    const std::vector<std::function<void(const HttpRequestPtr &,
                                         AdviceCallback &&,
                                         AdviceChainCallback &&)>> &adviceChain,
    size_t index,
    const HttpRequestImplPtr &req,
    std::shared_ptr<const std::function<void(const HttpResponsePtr &)>>
        &&callbackPtr)
{
    if (index < adviceChain.size())
    {
        auto &advice = adviceChain[index];
        auto answered = std::make_shared<std::atomic<bool>>(false);
        try
        {
            advice(
                req,
                [callbackPtr, answered](const HttpResponsePtr &resp) {
                    if (!answered->exchange(true))
                        (*callbackPtr)(resp);
                },
                [index, req, callbackPtr, &adviceChain, answered]() mutable {
                    if (answered->exchange(true))
                        return;
                    auto ioLoop = req->getLoop();
                    if (ioLoop && !ioLoop->isInLoopThread())
                    {
                        // Own the chain for the queued continuation;
                        // the copy only happens on this off-loop hop.
                        auto adviceChainCopy = std::make_shared<
                            const std::vector<std::function<void(
                                const HttpRequestPtr &,
                                AdviceCallback &&,
                                AdviceChainCallback &&)>>>(adviceChain);
                        ioLoop->queueInLoop(
                            [index,
                             req,
                             callbackPtr = std::move(callbackPtr),
                             adviceChainCopy]() mutable {
                                doAdviceChain(*adviceChainCopy,
                                              index + 1,
                                              req,
                                              std::move(callbackPtr));
                            });
                    }
                    else
                    {
                        doAdviceChain(adviceChain,
                                      index + 1,
                                      req,
                                      std::move(callbackPtr));
                    }
                });
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "Exception in pre-routing chain advice: "
                      << e.what();
            if (!answered->exchange(true))
                (*callbackPtr)(makeAdviceErrorResponse());
        }
        catch (...)
        {
            LOG_ERROR << "Unknown exception in pre-routing chain advice";
            if (!answered->exchange(true))
                (*callbackPtr)(makeAdviceErrorResponse());
        }
    }
    else
    {
        (*callbackPtr)(nullptr);
    }
}

}
