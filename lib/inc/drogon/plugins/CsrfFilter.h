#pragma once

#include <drogon/Cookie.h>
#include <drogon/HttpFilter.h>
#include <drogon/exports.h>
#include <string>

namespace drogon
{

// Double-submit CSRF filter. For unsafe methods the token in the
// configured request header must exist and match the token cookie
// under a constant-time comparison. Safe methods (GET, HEAD, OPTIONS)
// are exempt. When exemptBearerAuthorization is true, requests that
// carry an Authorization Bearer header are also exempt: a cross-site
// form cannot set that header, so cookie-based CSRF does not apply to
// header-authenticated APIs. The cookie itself is not read or rotated
// by this filter; issue tokens with generateToken() and
// makeTokenCookie(), and rotate them at login and privilege changes.
//
// Configuration is process-wide for the same DrObject reason documented
// on JwtAuthFilter; call setConfig() at startup. Defaults fail closed
// for unsafe methods.
class DROGON_EXPORT CsrfFilter : public HttpFilter<CsrfFilter>
{
  public:
    struct Config
    {
        std::string cookieName{"drogon_csrf"};
        std::string headerName{"X-CSRF-Token"};
        bool exemptBearerAuthorization{true};
        // When true (default), an unsafe method without the cookie is
        // rejected. Set false only for APIs that never use cookies.
        bool requireCookiePresent{true};
    };

    CsrfFilter() = default;
    void doFilter(const HttpRequestPtr &req,
                  FilterCallback &&fcb,
                  FilterChainCallback &&fccb) override;

    static void setConfig(Config config);
    static Config config();

    // 32 bytes of CSPRNG output, base64url encoded. Throws
    // std::runtime_error if the CSPRNG fails.
    static std::string generateToken();

    // Cookie carrying a token for client-side scripts to echo back in
    // the header. HttpOnly is deliberately false for the double-submit
    // pattern, Secure is true and SameSite is Lax. Path defaults to
    // the application root; callers serving sub-applications should
    // set the path on the returned cookie.
    static Cookie makeTokenCookie(const std::string &token,
                                  const std::string &cookieName =
                                      "drogon_csrf");

  private:
    static std::shared_ptr<const Config> configSnapshot();
};

}
