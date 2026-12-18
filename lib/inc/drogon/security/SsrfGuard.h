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
