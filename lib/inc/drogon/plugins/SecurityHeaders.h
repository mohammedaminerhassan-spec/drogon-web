#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/plugins/Plugin.h>
#include <cstdint>
#include <memory>
#include <string>

namespace drogon
{
namespace plugin
{
class DROGON_EXPORT SecurityHeaders
    : public drogon::Plugin<SecurityHeaders>,
      public std::enable_shared_from_this<SecurityHeaders>
{
  public:
    SecurityHeaders()
    {
    }

    ~SecurityHeaders() override = default;

    void initAndStart(const Json::Value &config) override;
    void shutdown() override;
    bool enabled() const
    {
        return enabled_;
    }
    const std::string &xFrameOptions() const
    {
        return xFrameOptions_;
    }
    const std::string &referrerPolicy() const
    {
        return referrerPolicy_;
    }

    const std::string &contentSecurityPolicy() const
    {
        return contentSecurityPolicy_;
    }

    const std::string &permissionsPolicy() const
    {
        return permissionsPolicy_;
    }
    const std::string &strictTransportSecurity() const
    {
        return strictTransportSecurityValue_;
    }

  private:
    void onPreSending(const HttpRequestPtr &req,
                      const HttpResponsePtr &resp);

    static void addIfAbsent(const HttpResponsePtr &resp,
                            const char *field,
                            const std::string &value);

    bool enabled_{true};
    bool contentTypeOptions_{true};
    std::string xFrameOptions_{"SAMEORIGIN"};
    std::string referrerPolicy_{"strict-origin-when-cross-origin"};
    bool hstsEnabled_{true};
    std::string strictTransportSecurityValue_;
    std::string contentSecurityPolicy_;
    std::string permissionsPolicy_;
};
}
}
