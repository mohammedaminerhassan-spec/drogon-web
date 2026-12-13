#pragma once

#include <drogon/HttpFilter.h>
#include <drogon/plugins/Plugin.h>
#include <drogon/security/Jwt.h>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{

// Request attribute keys populated by JwtAuthFilter. Downstream
// filters and handlers retrieve the verified claims, stored as
// JsonValue, with
// req->attributes()->get<JsonValue>(kJwtClaimsAttribute).
inline constexpr std::string_view kJwtClaimsAttribute = "drogon.jwt.claims";
inline constexpr std::string_view kJwtHeaderAttribute = "drogon.jwt.header";
inline constexpr std::string_view kJwtSubjectAttribute = "drogon.jwt.subject";

// Bearer-token authentication filter. Attach per route by filter name,
// for example PATH_ADD("/admin", "JwtAuthFilter", ...). Configuration
// is process-wide because drogon creates filter instances through
// DrObject without a per-instance configuration hook; call
// setConfig() from application startup (the JwtAuth plugin below does
// this from a config file) before the first request is served. When no
// usable configuration is present the filter fails closed with 401.
class DROGON_EXPORT JwtAuthFilter : public HttpFilter<JwtAuthFilter>
{
  public:
    struct Config
    {
        security::JwtKeyResolver keyResolver;
        security::JwtExpected expected;
        // Requests whose path starts with one of these prefixes skip
        // authentication. Keep this list limited to genuinely public
        // endpoints such as health checks.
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

// Configuration plugin for JwtAuthFilter, following the SecurityHeaders
// plugin pattern. It registers no advice of its own; it translates the
// plugin config into JwtAuthFilter::Config at startup.
//
// Recognized config members:
//   issuer, audience        strings checked against iss and aud
//   clock_skew_seconds      integer, default 60
//   require_expiration      boolean, default true
//   algorithms              array of HS256, ES256, RS256, EdDSA
//   exempt_path_prefixes    array of strings
//   keys                    array of key objects, each with optional
//                           kid and alg plus exactly one material
//                           source: secret_env (environment variable
//                           name, for HS256), secret (literal, logs a
//                           warning), public_key_pem or
//                           public_key_path (asymmetric algorithms)
//   hs256_secret_env        shortcut for one HS256 key without kid
//   public_key_pem, public_key_path, algorithm, kid
//                           shortcut for one asymmetric public key
class DROGON_EXPORT JwtAuth : public drogon::Plugin<JwtAuth>
{
  public:
    JwtAuth() = default;
    void initAndStart(const JsonValue &config) override;
    void shutdown() override;
};

}
}
