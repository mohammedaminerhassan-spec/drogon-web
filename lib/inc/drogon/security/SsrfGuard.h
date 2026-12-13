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

// SSRF destination policy for outbound HTTP/S3 clients.
//
// The guard is OFF unless a client installs a policy (see
// HttpClient::setSsrfPolicy). When installed, every resolved
// destination address is checked AFTER DNS resolution and BEFORE
// connecting, against the same address that will be connected to —
// that ordering is what prevents DNS-rebinding bypasses (a hostname
// that resolves to a private address at check time but a public one
// at connect time is not possible here because drogon connects to
// the checked address directly).
//
// allowHosts is an exact-match exemption list (host name or IP
// literal as configured by the caller) for intentional local
// endpoints such as a MinIO sidecar in development. Exemptions are
// explicit trust decisions; they are matched against the configured
// host string, never against DNS results.
struct SsrfPolicy
{
    bool blockPrivate{true};         // 10/8, 172.16/12, 192.168/16, fc00::/7
    bool blockLoopback{true};        // 127/8, ::1
    bool blockLinkLocal{true};       // 169.254/16, fe80::/10
    bool blockMetadata{true};        // 169.254.169.254, fd00:ec2::254
    bool blockUnspecified{true};     // 0/8, ::
    bool blockMulticastReserved{true};  // >=224/4, ff00::/8, 240/4
    bool blockCgnat{false};          // 100.64/10 shared address space
    std::vector<std::string> allowHosts;
};

class DROGON_EXPORT SsrfGuard
{
  public:
    // True when `address` (already resolved) must be blocked by
    // `policy`. `configuredHost` is the host string as configured
    // by the caller and is only used for allowHosts exemptions.
    static bool isBlocked(const trantor::InetAddress &address,
                          const SsrfPolicy &policy,
                          std::string_view configuredHost = {});
    // String form for IP literals (v4 dotted quad or v6 text).
    // Returns false for non-IP input (hostnames are resolved first,
    // then checked with the overload above).
    static bool isBlockedIpString(std::string_view ip,
                                  const SsrfPolicy &policy,
                                  std::string_view configuredHost = {});
    // Human-readable reason for a blocked address (for logging);
    // empty when not blocked.
    static std::string blockReason(std::string_view ip,
                                   const SsrfPolicy &policy);
};

}  // namespace security
}  // namespace drogon
