#pragma once

#include <drogon/exports.h>
#include <drogon/HttpFilter.h>

namespace drogon
{
class DROGON_EXPORT LocalHostFilter : public HttpFilter<LocalHostFilter>
{
  public:
    LocalHostFilter()
    {
    }

    void doFilter(const HttpRequestPtr &req,
                  FilterCallback &&fcb,
                  FilterChainCallback &&fccb) override;
};
}
