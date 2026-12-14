#pragma once

#include <drogon/exports.h>

#include <string>
#include <string_view>
#include <vector>

namespace trantor
{
class InetAddress;
}

namespace drogon
{
namespace security
{
struct SsrfPolicy
{
    bool blockPrivate{true};
    bool blockLoopback{true};
    bool blockLinkLocal{true};
    bool blockMetadata{true};
    bool blockUnspecified{true};
    bool blockMulticastReserved{true};
    bool blockCgnat{false};
    std::vector<std::string> allowHosts;
};

class DROGON_EXPORT SsrfGuard
{
  public:
    // Baseline policy applied by HttpClient when the application has not
    // configured one: blocks the credential-theft vectors (cloud
    // metadata, link-local, unspecified, multicast/reserved) while still
    // allowing loopback and private destinations, so local and internal
    // clients keep working. Opt into the strict SsrfPolicy{} defaults to
    // block private ranges too, or call HttpClient::disableSsrfGuard()
    // to turn protection off entirely.
    static SsrfPolicy tieredDefaultPolicy();

    static bool isBlocked(const trantor::InetAddress &address,
                          const SsrfPolicy &policy,
                          std::string_view configuredHost = {});
    static bool isBlockedIpString(std::string_view ip,
                                  const SsrfPolicy &policy,
                                  std::string_view configuredHost = {});
    static std::string blockReason(std::string_view ip,
                                   const SsrfPolicy &policy);
};

}
}
