#pragma once
#include <drogon/exports.h>
#include <drogon/drogon_callbacks.h>
#include <drogon/plugins/Plugin.h>
#include <regex>
#include <memory>
#include <string>
#include <vector>

namespace drogon
{
namespace plugin
{
class DROGON_EXPORT SecureSSLRedirector
    : public drogon::Plugin<SecureSSLRedirector>,
      public std::enable_shared_from_this<SecureSSLRedirector>
{
  public:
    SecureSSLRedirector()
    {
    }
    void initAndStart(const JsonValue &config) override;
    void shutdown() override;

  private:
    bool redirectingAdvice(const HttpRequestPtr &,
                           std::string &,
                           std::string &) const;
    bool redirectToSSL(const HttpRequestPtr &,
                       std::string &,
                       std::string &) const;

    // Exempt patterns without regex meta-characters are matched as
    // boundary-aware path prefixes (exact or up to a '/' boundary),
    // avoiding std::regex on the request path. Patterns containing
    // regex meta-characters keep compiled-regex fallback matching
    // (full match, as before). regexFlag_ now means "at least one
    // exempt pattern is configured" (either form).
    std::vector<std::string> exemptPrefixes_;
    std::vector<std::regex> exemptRegexes_;
    bool regexFlag_{false};
    std::string secureHost_;
};

}
}
