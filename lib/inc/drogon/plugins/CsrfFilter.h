#pragma once

#include <drogon/Cookie.h>
#include <drogon/HttpFilter.h>
#include <drogon/exports.h>
#include <string>
#include <vector>

namespace drogon
{
class DROGON_EXPORT CsrfFilter : public HttpFilter<CsrfFilter>
{
  public:
    struct Config
    {
        std::string cookieName{"drogon_csrf"};
        std::string headerName{"X-CSRF-Token"};
        /// Skip the CSRF check for requests carrying a well-formed
        /// "Authorization: Bearer ..." header. Browsers cannot forge this
        /// header cross-origin, but deployments behind a proxy that
        /// injects or forwards Authorization must ensure untrusted clients
        /// cannot set it (otherwise this exemption becomes a CSRF bypass).
        bool exemptBearerAuthorization{true};
        bool requireCookiePresent{true};
        /// Optional Origin allowlist (defense in depth on top of the
        /// double-submit cookie check). When non-empty, requests that carry
        /// an Origin header must present one of these origins (compared
        /// case-insensitively); requests without an Origin header pass so
        /// non-browser clients keep working. Empty (default) disables the
        /// check.
        std::vector<std::string> allowedOrigins;
    };

    CsrfFilter() = default;
    void doFilter(const HttpRequestPtr &req,
                  FilterCallback &&fcb,
                  FilterChainCallback &&fccb) override;

    static void setConfig(Config config);
    static Config config();
    static std::string generateToken();
    static Cookie makeTokenCookie(const std::string &token,
                                  const std::string &cookieName =
                                      "drogon_csrf");

  private:
    static std::shared_ptr<const Config> configSnapshot();
};

}
