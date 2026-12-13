#pragma once

#include <drogon/HttpFilter.h>
#include <drogon/exports.h>
#include <set>
#include <string>

namespace drogon
{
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
