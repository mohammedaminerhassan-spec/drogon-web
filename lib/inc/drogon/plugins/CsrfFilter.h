#pragma once

#include <drogon/Cookie.h>
#include <drogon/HttpFilter.h>
#include <drogon/exports.h>
#include <string>

namespace drogon
{
class DROGON_EXPORT CsrfFilter : public HttpFilter<CsrfFilter>
{
  public:
    struct Config
    {
        std::string cookieName{"drogon_csrf"};
        std::string headerName{"X-CSRF-Token"};
        bool exemptBearerAuthorization{false};
        bool requireCookiePresent{true};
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
