#pragma once

#include <drogon/HttpFilter.h>
#include <drogon/exports.h>
#include <set>
#include <string>

namespace drogon
{

// Role-based authorization filter. It must run after JwtAuthFilter on
// the same route: it reads the verified claims stored under
// kJwtClaimsAttribute and allows the request only when one of the
// configured roles is present in the roles claim (array of strings or
// a single string). Missing claims yield 401; authenticated callers
// without a required role yield 403. An empty requiredRoles set means
// "any authenticated caller" and allows every request that reaches
// this filter with claims.
//
// Configuration is process-wide (see JwtAuthFilter). Use distinct
// filter subclasses or a handler-level check when different routes
// need different role sets in one process.
class DROGON_EXPORT RbacFilter : public HttpFilter<RbacFilter>
{
  public:
    struct Config
    {
        std::set<std::string> requiredRoles;
        std::string rolesClaim{"roles"};
    };

    RbacFilter() = default;
    void doFilter(const HttpRequestPtr &req,
                  FilterCallback &&fcb,
                  FilterChainCallback &&fccb) override;

    static void setConfig(Config config);
    static Config config();

  private:
    static std::shared_ptr<const Config> configSnapshot();
};

}
