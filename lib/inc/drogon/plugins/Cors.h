#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/drogon_callbacks.h>
#include <drogon/plugins/Plugin.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
namespace plugin
{
class DROGON_EXPORT Cors : public drogon::Plugin<Cors>,
                           public std::enable_shared_from_this<Cors>
{
  public:
    Cors()
    {
    }

    ~Cors() override = default;

    void initAndStart(const JsonValue &config) override;
    void shutdown() override;
    bool enabled() const
    {
        return enabled_;
    }

    bool allowCredentials() const
    {
        return allowCredentials_;
    }
    int maxAgeSeconds() const
    {
        return maxAgeSeconds_;
    }
    std::size_t allowOriginCount() const;

  private:
    enum class OriginPatternKind
    {
        Exact,
        WildcardSubdomain,
        AnyOrigin,
        NullOrigin,
    };

    struct OriginPattern
    {
        OriginPatternKind kind{OriginPatternKind::Exact};
        std::string scheme;
        std::string host;
        int port{-1};
    };

    void onPreRouting(const HttpRequestPtr &req,
                      AdviceCallback &&callback,
                      AdviceChainCallback &&chain);
    void onPreSending(const HttpRequestPtr &req,
                      const HttpResponsePtr &resp);

    enum class OriginMatch
    {
        NoMatch,
        AnyOrigin,
        SpecificOrigin,
    };
    OriginMatch matchOrigin(std::string_view origin) const;

    bool methodAllowed(const std::string &requestedMethod) const;
    bool headersAllowed(const std::vector<std::string> &requested,
                        std::string &rejectedHeader) const;

    std::string allowMethodsHeaderValue(
        const std::string &requestedMethod) const;
    std::string allowHeadersHeaderValue(
        const std::vector<std::string> &requested) const;

    HttpResponsePtr makePreflightRejection(
        HttpStatusCode code,
        const std::string &diagnostic) const;

    bool enabled_{true};
    bool allowCredentials_{false};
    bool allowPrivateNetwork_{false};
    int maxAgeSeconds_{3600};
    std::vector<OriginPattern> allowOrigins_;
    std::vector<std::string> allowMethods_;
    bool allowMethodsWildcard_{false};
    std::vector<std::string> allowHeaders_;
    bool allowHeadersConfigured_{false};
    bool allowHeadersWildcard_{false};
    std::vector<std::string> exposeHeaders_;
    // Precomputed joined header values (built once at init instead
    // of per request).
    std::string allowMethodsJoined_;
    std::string allowHeadersJoined_;
    std::string exposeHeadersJoined_;
};
}
}
