#include <drogon/plugins/JwtAuth.h>
#include <drogon/plugins/RbacFilter.h>
#include <ultrantor/utils/Logger.h>
#include <any>
#include <atomic>
#include <mutex>
#include <utility>

namespace drogon
{
namespace
{

#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
std::atomic<std::shared_ptr<const RbacFilter::Config>> &rbacConfigSlot()
{
    static std::atomic<std::shared_ptr<const RbacFilter::Config>> slot;
    return slot;
}
#else
std::mutex &rbacConfigMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::shared_ptr<const RbacFilter::Config> &rbacConfigSlot()
{
    static std::shared_ptr<const RbacFilter::Config> slot;
    return slot;
}
#endif

HttpResponsePtr makeTextResponse(HttpStatusCode code, const char *body)
{
    auto resp = HttpResponse::newHttpResponse(code, CT_TEXT_PLAIN);
    resp->setBody(body);
    return resp;
}

}
void RbacFilter::setConfig(Config config)
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    rbacConfigSlot().store(
        std::make_shared<const Config>(std::move(config)));
#else
    std::lock_guard<std::mutex> lock(rbacConfigMutex());
    rbacConfigSlot() = std::make_shared<const Config>(std::move(config));
#endif
}

RbacFilter::Config RbacFilter::config()
{
    auto snapshot = configSnapshot();
    if (!snapshot)
        return Config{};
    return *snapshot;
}

std::shared_ptr<const RbacFilter::Config> RbacFilter::configSnapshot()
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    return rbacConfigSlot().load();
#else
    std::lock_guard<std::mutex> lock(rbacConfigMutex());
    return rbacConfigSlot();
#endif
}

void RbacFilter::doFilter(const HttpRequestPtr &req,
                          FilterCallback &&fcb,
                          FilterChainCallback &&fccb)
{
    auto attributes = req->attributes();
    if (!attributes ||
        !attributes->find(std::string(kJwtClaimsAttribute)))
    {
        fcb(makeTextResponse(k401Unauthorized, "Unauthorized"));
        return;
    }
    const JsonValue &claims =
        attributes->get<JsonValue>(std::string(kJwtClaimsAttribute));
    if (claims.isNull() || !claims.isObject())
    {
        fcb(makeTextResponse(k401Unauthorized, "Unauthorized"));
        return;
    }
    auto cfg = configSnapshot();
    static const Config kDefaultConfig;
    const Config &effective = cfg ? *cfg : kDefaultConfig;
    if (effective.requiredRoles.empty())
    {
        LOG_ERROR << "RbacFilter: no required roles configured, rejecting "
                     "request (fail-closed)";
        fcb(makeTextResponse(k403Forbidden, "Forbidden"));
        return;
    }
    if (security::hasAnyRole(claims,
                             effective.requiredRoles,
                             effective.rolesClaim))
    {
        fccb();
        return;
    }
    fcb(makeTextResponse(k403Forbidden, "Forbidden"));
}

}
