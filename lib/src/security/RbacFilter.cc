#include <drogon/plugins/JwtAuth.h>
#include <drogon/plugins/RbacFilter.h>
#include <trantor/utils/Logger.h>
#include <any>
#include <mutex>
#include <utility>

namespace drogon
{
namespace
{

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

HttpResponsePtr makeTextResponse(HttpStatusCode code, const char *body)
{
    auto resp = HttpResponse::newHttpResponse(code, CT_TEXT_PLAIN);
    resp->setBody(body);
    return resp;
}

}
void RbacFilter::setConfig(Config config)
{
    std::lock_guard<std::mutex> lock(rbacConfigMutex());
    rbacConfigSlot() = std::make_shared<const Config>(std::move(config));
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
    std::lock_guard<std::mutex> lock(rbacConfigMutex());
    return rbacConfigSlot();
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
    // Fail closed: an empty role set means the route was never configured
    // with an authorization policy, so authenticated alone is not enough.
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
