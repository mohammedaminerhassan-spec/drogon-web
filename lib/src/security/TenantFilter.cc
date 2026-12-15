#include <drogon/HttpAppFramework.h>
#include <drogon/JsonValue.h>
#include <drogon/plugins/JwtAuth.h>
#include <drogon/security/MultiTenancy.h>
#include <drogon/security/TenantFilter.h>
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
std::atomic<std::shared_ptr<const TenantFilter::Config>> &tenantConfigSlot()
{
    static std::atomic<std::shared_ptr<const TenantFilter::Config>> slot;
    return slot;
}
#else
std::mutex &tenantConfigMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::shared_ptr<const TenantFilter::Config> &tenantConfigSlot()
{
    static std::shared_ptr<const TenantFilter::Config> slot;
    return slot;
}
#endif

HttpResponsePtr makeTextResponse(HttpStatusCode code, const char *body)
{
    auto resp = HttpResponse::newHttpResponse(code, CT_TEXT_PLAIN);
    resp->setBody(body);
    return resp;
}

std::string jwtTenantClaimValue(const HttpRequestPtr &req,
                                const TenantFilter::Config &config) noexcept
{
    try
    {
        if (!req || config.jwtTenantClaim.empty())
            return std::string();
        auto attributes = req->attributes();
        if (!attributes ||
            !attributes->find(std::string(kJwtClaimsAttribute)))
            return std::string();
        const JsonValue &claims =
            attributes->get<JsonValue>(std::string(kJwtClaimsAttribute));
        if (!claims.isObject() || !claims.isMember(config.jwtTenantClaim))
            return std::string();
        const JsonValue &value = claims[config.jwtTenantClaim];
        if (!value.isString())
            return std::string();
        return value.asString();
    }
    catch (...)
    {
        return std::string();
    }
}

// Attribute key carrying the tenant that was installed before
// applyTenant ran, so the post-handling advice can restore it
// (stack semantics) instead of blindly clearing.
inline constexpr std::string_view kPreviousTenantAttribute =
    "drogon.tenant.previous";

void restoreTenant(const std::string &previous) noexcept
{
    if (previous.empty())
        security::TenantContext::clear();
    else
        security::TenantContext::set(previous);
}

void applyTenant(const HttpRequestPtr &req,
                 const TenantFilter::Config &config) noexcept
{
    const std::string previous(
        security::TenantContext::currentId());
    security::TenantContext::clear();
    try
    {
        auto attributes = req ? req->attributes() : nullptr;
        if (attributes)
            attributes->insert(std::string(kPreviousTenantAttribute),
                               std::any(previous));
    }
    catch (...)
    {
    }
    bool conflict = false;
    const std::string tenantId =
        TenantFilter::extractTenantId(req, config, conflict);
    if (!conflict && !tenantId.empty() &&
        security::TenantContext::isValidTenantId(tenantId))
    {
        security::TenantContext::set(tenantId);
        try
        {
            auto attributes = req->attributes();
            if (attributes)
                attributes->insert(std::string(kTenantIdAttribute),
                                   std::any(tenantId));
        }
        catch (...)
        {
        }
    }
}

}

void TenantFilter::setConfig(Config config)
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    tenantConfigSlot().store(
        std::make_shared<const Config>(std::move(config)));
#else
    std::lock_guard<std::mutex> lock(tenantConfigMutex());
    tenantConfigSlot() = std::make_shared<const Config>(std::move(config));
#endif
}

TenantFilter::Config TenantFilter::config()
{
    auto snapshot = configSnapshot();
    if (!snapshot)
        return Config{};
    return *snapshot;
}

std::shared_ptr<const TenantFilter::Config> TenantFilter::configSnapshot()
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    return tenantConfigSlot().load();
#else
    std::lock_guard<std::mutex> lock(tenantConfigMutex());
    return tenantConfigSlot();
#endif
}

std::string TenantFilter::extractTenantId(const HttpRequestPtr &req,
                                          const Config &config,
                                          bool &conflict) noexcept
{
    conflict = false;
    try
    {
        std::string fromClaim;
        std::string fromHeader;
        if (config.allowJwtClaim)
            fromClaim = jwtTenantClaimValue(req, config);
        if (config.allowHeader)
            fromHeader = req->getHeader(config.headerName);
        if (!fromClaim.empty() && !fromHeader.empty() &&
            fromClaim != fromHeader)
        {
            conflict = true;
            return std::string();
        }
        if (!fromClaim.empty())
            return fromClaim;
        return fromHeader;
    }
    catch (...)
    {
        conflict = true;
        return std::string();
    }
}

void TenantFilter::invoke(const HttpRequestPtr &req,
                          MiddlewareNextCallback &&nextCb,
                          MiddlewareCallback &&mcb)
{
    auto cfg = configSnapshot();
    static const Config kDefaultConfig;
    const Config &effective = cfg ? *cfg : kDefaultConfig;
    // Stack semantics: save whatever tenant this thread currently
    // carries (e.g. installed by an outer filter) and restore it on
    // the way out, instead of blindly clearing. The defensive clear
    // below still guarantees this request never inherits the saved
    // tenant unless it sets its own.
    const std::string previousTenant(
        security::TenantContext::currentId());
    security::TenantContext::clear();
    bool conflict = false;
    const std::string tenantId = extractTenantId(req, effective, conflict);
    if (conflict)
    {
        restoreTenant(previousTenant);
        mcb(makeTextResponse(k400BadRequest, "Bad Request"));
        return;
    }
    const bool tenantPresent = !tenantId.empty();
    if (tenantPresent &&
        !security::TenantContext::isValidTenantId(tenantId))
    {
        restoreTenant(previousTenant);
        mcb(makeTextResponse(k400BadRequest, "Bad Request"));
        return;
    }
    if (!tenantPresent && effective.requireTenant)
    {
        restoreTenant(previousTenant);
        mcb(makeTextResponse(k403Forbidden, "Forbidden"));
        return;
    }
    if (!tenantPresent && !effective.requireTenant)
    {
        static std::once_flag warnOnce;
        std::call_once(warnOnce, []() {
            LOG_WARN << "TenantFilter: request without a tenant passed "
                        "because requireTenant is false; unscoped keys "
                        "may collide across tenants";
        });
    }
    if (tenantPresent)
    {
        security::TenantContext::set(tenantId);
        auto attributes = req->attributes();
        if (attributes)
        {
            attributes->insert(std::string(kTenantIdAttribute),
                               std::any(tenantId));
        }
        if (effective.requireTenant &&
            !security::TenantContext::scopedKeyRequired(
                 kTenantIdAttribute)
                 .has_value())
        {
            // Fail closed: with requireTenant enabled this filter
            // must never proceed under an unscoped (empty) tenant.
            // scopedKey fallback semantics are unchanged; this
            // filter simply refuses to run unscoped when tenant
            // presence was required. Unreachable when set() above
            // succeeded, kept as a defensive invariant check.
            restoreTenant(previousTenant);
            mcb(makeTextResponse(k403Forbidden, "Forbidden"));
            return;
        }
    }
    const uint64_t generationAtSet =
        security::TenantContext::currentGeneration();
    auto mcbPtr = std::make_shared<MiddlewareCallback>(std::move(mcb));
    nextCb([mcbPtr, previousTenant, generationAtSet](
               const HttpResponsePtr &resp) {
        // Normally the generation is unchanged since set() and the
        // saved previous tenant is restored. A changed generation
        // means tenant state was mutated underneath us; restoring a
        // non-empty previous tenant is still correct stack
        // unwinding (nested filters), otherwise clear.
        if (security::TenantContext::currentGeneration() ==
                generationAtSet ||
            !previousTenant.empty())
            restoreTenant(previousTenant);
        else
            security::TenantContext::clear();
        (*mcbPtr)(resp);
    });
}

void TenantFilter::installAopAdvices()
{
    app().registerPreRoutingAdvice(
        [](const HttpRequestPtr &req) {
            auto cfg = configSnapshot();
            static const Config kDefaultConfig;
            applyTenant(req, cfg ? *cfg : kDefaultConfig);
        });
    app().registerPostHandlingAdvice(
        [](const HttpRequestPtr &req, const HttpResponsePtr &) {
            std::string previous;
            try
            {
                auto attributes = req ? req->attributes() : nullptr;
                if (attributes &&
                    attributes->find(
                        std::string(kPreviousTenantAttribute)))
                    previous = attributes->get<std::string>(
                        std::string(kPreviousTenantAttribute));
            }
            catch (...)
            {
            }
            restoreTenant(previous);
        });
}

}
