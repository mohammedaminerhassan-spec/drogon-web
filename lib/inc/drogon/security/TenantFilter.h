#pragma once

#include <drogon/HttpMiddleware.h>
#include <drogon/exports.h>
#include <memory>
#include <string>
#include <string_view>

namespace drogon
{

inline constexpr std::string_view kTenantIdAttribute = "drogon.tenant.id";
class DROGON_EXPORT TenantFilter : public HttpMiddleware<TenantFilter>
{
  public:
    struct Config
    {
        std::string headerName{"X-Tenant-Id"};
        std::string jwtTenantClaim{"tenant_id"};
        // Secure by default: a plain request header is unauthenticated, so
        // it must never select a tenant unless the application explicitly
        // opts in with allowHeader=true (e.g. behind a trusted gateway that
        // strips and sets the header). The verified JWT claim remains the
        // default tenant source.
        bool allowHeader{false};
        bool allowJwtClaim{true};
        bool requireTenant{false};
    };

    TenantFilter() = default;

    void invoke(const HttpRequestPtr &req,
                MiddlewareNextCallback &&nextCb,
                MiddlewareCallback &&mcb) override;

    static void setConfig(Config config);
    static Config config();
    static void installAopAdvices();
    static std::string extractTenantId(const HttpRequestPtr &req,
                                       const Config &config,
                                       bool &conflict) noexcept;

  private:
    static std::shared_ptr<const Config> configSnapshot();
};

}
