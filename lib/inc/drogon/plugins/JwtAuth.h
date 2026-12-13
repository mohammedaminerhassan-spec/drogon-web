#pragma once

#include <drogon/HttpFilter.h>
#include <drogon/plugins/Plugin.h>
#include <drogon/security/Jwt.h>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
inline constexpr std::string_view kJwtClaimsAttribute = "drogon.jwt.claims";
inline constexpr std::string_view kJwtHeaderAttribute = "drogon.jwt.header";
inline constexpr std::string_view kJwtSubjectAttribute = "drogon.jwt.subject";
class DROGON_EXPORT JwtAuthFilter : public HttpFilter<JwtAuthFilter>
{
  public:
    struct Config
    {
        security::JwtKeyResolver keyResolver;
        security::JwtExpected expected;
        std::vector<std::string> exemptPathPrefixes;
    };

    JwtAuthFilter() = default;
    void doFilter(const HttpRequestPtr &req,
                  FilterCallback &&fcb,
                  FilterChainCallback &&fccb) override;

    static void setConfig(Config config);
    static Config config();

  private:
    static std::shared_ptr<const Config> configSnapshot();
};

namespace plugin
{
class DROGON_EXPORT JwtAuth : public drogon::Plugin<JwtAuth>
{
  public:
    JwtAuth() = default;
    void initAndStart(const JsonValue &config) override;
    void shutdown() override;
};

}
}
