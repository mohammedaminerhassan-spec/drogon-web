#pragma once

#include <drogon/exports.h>

#include <string>
#include <string_view>
#include <vector>

namespace ultrantor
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
    // configured one. FAIL-CLOSED DEFAULT (Phase-1 behavior change):
    // this returns the strict SsrfPolicy{} defaults, blocking private,
    // loopback, link-local, cloud-metadata, unspecified and
    // multicast/reserved destinations. The previous tiered behavior
    // (allow loopback/private, block only metadata/link-local/
    // unspecified/multicast) now requires explicitly constructing an
    // SsrfPolicy with blockPrivate/blockLoopback set to false and
    // passing it to the client. Call HttpClient::disableSsrfGuard()
    // only to turn protection off entirely.
    static SsrfPolicy tieredDefaultPolicy();

    static bool isBlocked(const ultrantor::InetAddress &address,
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
