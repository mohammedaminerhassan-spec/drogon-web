#include <drogon/plugins/CsrfFilter.h>
#include <drogon/security/Crypto.h>
#include <drogon/security/Jwt.h>
#include <drogon/utils/Utilities.h>
#include <mutex>
#include <utility>

namespace drogon
{
namespace
{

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

bool isBearerHeader(std::string_view header)
{
    const std::size_t sep = header.find_first_of(" \t");
    if (sep == std::string_view::npos)
        return false;
    if (!drogon::utils::ci_equals(header.substr(0, sep), "Bearer"))
        return false;
    // The exemption exists for browser requests that cannot attach an
    // Authorization header without a CORS preflight, so the token itself
    // must be present and well-formed (mirrors JwtAuthFilter parsing).
    // A bare "Bearer" scheme word grants nothing.
    std::string_view token = header.substr(sep + 1);
    drogon::utils::trim_inplace(token);
    return !token.empty() &&
           token.find_first_of(" \t") == std::string_view::npos;
}

}
void CsrfFilter::setConfig(Config config)
{
    std::lock_guard<std::mutex> lock(csrfConfigMutex());
    csrfConfigSlot() = std::make_shared<const Config>(std::move(config));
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
    std::lock_guard<std::mutex> lock(csrfConfigMutex());
    return csrfConfigSlot();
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
