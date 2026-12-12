#pragma once

#include <drogon/exports.h>
#include <drogon/DrTemplate.h>

namespace drogon
{
class DROGON_EXPORT NotFound final : public drogon::DrTemplate<NotFound>
{
  public:
    NotFound()
    {
    }

    std::string genText(const drogon::HttpViewData &) override;
};
}
