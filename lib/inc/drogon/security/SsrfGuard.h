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
    std::vector<std::string> allowHostsTrustRebinding;
};

class DROGON_EXPORT SsrfGuard
{
  public:
    /// Currently returns the single default policy (all block flags enabled
    /// except CGNAT). Per-route tiering is not implemented; the name is
    /// kept for API compatibility.
    static SsrfPolicy tieredDefaultPolicy();

    static bool isBlocked(const ultrantor::InetAddress &address,
                          const SsrfPolicy &policy,
                          std::string_view configuredHost = {});
    /// Checks an IP-literal or hostname string. Fails closed: inputs that
    /// contain IP syntax characters (':', '[', '%') but cannot be parsed
    /// (e.g. bracketed IPv6 such as "[::1]" or zone-suffixed "fe80::1%eth0")
    /// are reported as blocked. Plain hostnames are not blocked here; they
    /// must be checked after resolution via isBlocked(InetAddress, ...).
    static bool isBlockedIpString(std::string_view ip,
                                  const SsrfPolicy &policy,
                                  std::string_view configuredHost = {});
    static std::string blockReason(std::string_view ip,
                                   const SsrfPolicy &policy);
};

}
}
