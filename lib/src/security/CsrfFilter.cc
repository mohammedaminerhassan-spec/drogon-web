#include <drogon/plugins/CsrfFilter.h>
#include <drogon/security/Crypto.h>
#include <drogon/security/Jwt.h>
#include <drogon/utils/Utilities.h>
#include <atomic>
#include <mutex>
#include <string_view>
#include <utility>

namespace drogon
{
namespace
{

#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
std::atomic<std::shared_ptr<const CsrfFilter::Config>> &csrfConfigSlot()
{
    static std::atomic<std::shared_ptr<const CsrfFilter::Config>> slot;
    return slot;
}
#else
std::mutex &csrfConfigMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::shared_ptr<const CsrfFilter::Config> &csrfConfigSlot()
{
    static std::shared_ptr<const CsrfFilter::Config> slot;
    return slot;
}
#endif

bool isBearerHeader(std::string_view header)
{
    const std::size_t sep = header.find_first_of(" \t");
    if (sep == std::string_view::npos)
        return false;
    if (!drogon::utils::ci_equals(header.substr(0, sep), "Bearer"))
        return false;
    std::string_view token = header.substr(sep + 1);
    drogon::utils::trim_inplace(token);
    return !token.empty() &&
           token.find_first_of(" \t") == std::string_view::npos;
}

}
void CsrfFilter::setConfig(Config config)
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    csrfConfigSlot().store(
        std::make_shared<const Config>(std::move(config)));
#else
    std::lock_guard<std::mutex> lock(csrfConfigMutex());
    csrfConfigSlot() = std::make_shared<const Config>(std::move(config));
#endif
}

CsrfFilter::Config CsrfFilter::config()
{
    auto snapshot = configSnapshot();
    if (!snapshot)
        return Config{};
    return *snapshot;
}

std::shared_ptr<const CsrfFilter::Config> CsrfFilter::configSnapshot()
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    return csrfConfigSlot().load();
#else
    std::lock_guard<std::mutex> lock(csrfConfigMutex());
    return csrfConfigSlot();
#endif
}

std::string CsrfFilter::generateToken()
{
    return security::base64UrlEncode(security::secureRandomBytesString(32));
}

Cookie CsrfFilter::makeTokenCookie(const std::string &token,
                                   const std::string &cookieName)
{
    Cookie cookie(cookieName, token);
    cookie.setSecure(true);
    cookie.setHttpOnly(false);
    cookie.setSameSite(Cookie::SameSite::kLax);
    cookie.setPath("/");
    return cookie;
}

void CsrfFilter::doFilter(const HttpRequestPtr &req,
                          FilterCallback &&fcb,
                          FilterChainCallback &&fccb)
{
    const HttpMethod method = req->method();
    if (method == HttpMethod::Get || method == HttpMethod::Head ||
        method == HttpMethod::Options)
    {
        fccb();
        return;
    }
    auto cfg = configSnapshot();
    static const Config kDefaultConfig;
    const Config &effective = cfg ? *cfg : kDefaultConfig;
    // Optional Origin allowlist (defense in depth). Checked before the
    // Bearer exemption so a mismatched Origin is rejected regardless.
    // Requests without an Origin header pass: non-browser clients do not
    // send one and remain protected by the double-submit check below.
    if (!effective.allowedOrigins.empty())
    {
        const std::string_view origin = drogon::utils::trim(
            std::string_view(req->getHeader("Origin")));
        if (!origin.empty())
        {
            bool originOk = false;
            for (const auto &allowed : effective.allowedOrigins)
            {
                if (drogon::utils::ci_equals(allowed, origin))
                {
                    originOk = true;
                    break;
                }
            }
            if (!originOk)
            {
                auto resp = HttpResponse::newHttpResponse(k403Forbidden,
                                                          CT_TEXT_PLAIN);
                resp->setBody("Forbidden");
                fcb(std::move(resp));
                return;
            }
        }
    }
    if (effective.exemptBearerAuthorization &&
        isBearerHeader(req->getHeader("Authorization")))
    {
        fccb();
        return;
    }
    const std::string &cookieToken = req->getCookie(effective.cookieName);
    const std::string &headerToken = req->getHeader(effective.headerName);
    bool ok = false;
    if (!cookieToken.empty())
    {
        ok = !headerToken.empty() &&
             security::constantTimeEqual(cookieToken, headerToken);
    }
    else
    {
        ok = !effective.requireCookiePresent;
    }
    if (!ok)
    {
        auto resp = HttpResponse::newHttpResponse(k403Forbidden,
                                                  CT_TEXT_PLAIN);
        resp->setBody("Forbidden");
        fcb(std::move(resp));
        return;
    }
    fccb();
}

}
