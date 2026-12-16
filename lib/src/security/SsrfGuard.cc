#include <drogon/security/SsrfGuard.h>

#include <ultrantor/net/InetAddress.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>

#ifndef _WIN32
#include <arpa/inet.h>
#else
#include <ws2tcpip.h>
#endif

namespace drogon
{
namespace security
{
namespace
{

// Canonical block-reason strings. The allowlist rebinding floor in
// allowListBypasses() matches on these, so they are named here to keep
// the producer (v4/v6BlockReason) and the consumer in sync.
constexpr const char kMetadataReason[] = "cloud metadata address";
constexpr const char kLinkLocalReason[] = "link-local address";

// True when the hostname explicitly opted in to trusting DNS
// rebinding (see SsrfPolicy::allowHostsTrustRebinding). Such hosts are
// allowed to resolve to any address, including metadata/link-local.
bool trustsRebinding(std::string_view configuredHost,
                     const SsrfPolicy &policy)
{
    if (configuredHost.empty())
        return false;
    for (const auto &allowed : policy.allowHostsTrustRebinding)
    {
        if (allowed == configuredHost)
            return true;
    }
    return false;
}

bool isAllowListed(std::string_view configuredHost,
                   const SsrfPolicy &policy)
{
    if (configuredHost.empty())
        return false;
    for (const auto &allowed : policy.allowHosts)
    {
        if (allowed == configuredHost)
            return true;
    }
    for (const auto &allowed : policy.allowHostsTrustRebinding)
    {
        if (allowed == configuredHost)
            return true;
    }
    return false;
}

std::optional<std::array<std::uint8_t, 4>> parseV4(std::string_view ip)
{
    std::array<std::uint8_t, 4> bytes{};
    size_t partStart = 0;
    for (int part = 0; part < 4; ++part)
    {
        const size_t dot = (part < 3) ? ip.find('.', partStart)
                                      : std::string_view::npos;
        if (part < 3 && dot == std::string_view::npos)
            return std::nullopt;
        const std::string_view token =
            (part < 3) ? ip.substr(partStart, dot - partStart)
                       : ip.substr(partStart);
        if (token.empty() || token.size() > 3)
            return std::nullopt;
        unsigned value = 0;
        for (const char c : token)
        {
            if (c < '0' || c > '9')
                return std::nullopt;
            value = value * 10 + static_cast<unsigned>(c - '0');
        }
        if (value > 255)
            return std::nullopt;
        bytes[static_cast<size_t>(part)] = static_cast<std::uint8_t>(value);
        partStart = dot + 1;
    }
    return bytes;
}

std::optional<std::array<std::uint8_t, 16>> parseV6(std::string_view ip)
{
    std::array<std::uint8_t, 16> bytes{};
#if defined(_WIN32) || defined(__linux__)
    if (ip.size() >= 48)
        return std::nullopt;
    char text[48]{};
    std::memcpy(text, ip.data(), ip.size());
    struct in6_addr addr6 {};
    if (::inet_pton(AF_INET6, text, &addr6) == 1)
    {
        std::memcpy(bytes.data(), &addr6, bytes.size());
        return bytes;
    }
#endif
    return std::nullopt;
}

const char *v4BlockReason(const std::array<std::uint8_t, 4> &b,
                          const SsrfPolicy &policy)
{
    const auto b0 = b[0];
    const auto b1 = b[1];
    if (b0 == 169 && b1 == 254 && b[2] == 169 && b[3] == 254 &&
        policy.blockMetadata)
        return kMetadataReason;
    if (b0 == 127 && policy.blockLoopback)
        return "loopback address";
    if (b0 == 10 && policy.blockPrivate)
        return "private address";
    if (b0 == 172 && b1 >= 16 && b1 <= 31 && policy.blockPrivate)
        return "private address";
    if (b0 == 192 && b1 == 168 && policy.blockPrivate)
        return "private address";
    if (b0 == 169 && b1 == 254 && policy.blockLinkLocal)
        return kLinkLocalReason;
    if (b0 == 100 && b1 >= 64 && b1 <= 127 && policy.blockCgnat)
        return "CGNAT shared address space";
    if (b0 == 0 && policy.blockUnspecified)
        return "unspecified address";
    // 192.88.99.0/24 is the deprecated 6to4 relay anycast prefix;
    // reaching it hands traffic to a translation relay that can pivot
    // toward otherwise-unreachable networks, so treat it as
    // reserved/special-use.
    if (b0 == 192 && b1 == 88 && b[2] == 99 &&
        policy.blockMulticastReserved)
        return "6to4 relay anycast address";
    if (b0 >= 224 && policy.blockMulticastReserved)
        return "multicast/reserved address";
    return "";
}

const char *v6BlockReason(const std::array<std::uint8_t, 16> &b,
                          const SsrfPolicy &policy)
{
    bool mapped = b[10] == 0xff && b[11] == 0xff;
    if (mapped)
    {
        for (int i = 0; i < 10; ++i)
        {
            if (b[i] != 0)
            {
                mapped = false;
                break;
            }
        }
    }
    if (mapped)
    {
        return v4BlockReason({b[12], b[13], b[14], b[15]}, policy);
    }
    // Translation prefixes embed an IPv4 address that a gateway
    // resolves on our behalf. Without decoding them, an attacker can
    // reach a blocked v4 destination (cloud metadata, loopback,
    // private) through an IPv6 literal that falls through to "allow"
    // below:
    //   - NAT64 well-known prefix 64:ff9b::/96 embeds the v4 address
    //     in the low 32 bits (64:ff9b::a9fe:a9fe -> 169.254.169.254).
    //   - 6to4 / Teredo 2002::/16 embeds the v4 address in bytes 2..5
    //     (2002:7f00:0001:: -> 127.0.0.1).
    // Decode and apply the v4 rules so the embedded destination is
    // judged exactly like a direct v4 address.
    if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b &&
        b[4] == 0x00 && b[5] == 0x00 && b[6] == 0x00 && b[7] == 0x00 &&
        b[8] == 0x00 && b[9] == 0x00 && b[10] == 0x00 && b[11] == 0x00)
    {
        return v4BlockReason({b[12], b[13], b[14], b[15]}, policy);
    }
    if (b[0] == 0x20 && b[1] == 0x02)
    {
        return v4BlockReason({b[2], b[3], b[4], b[5]}, policy);
    }
    bool loopback = b[15] == 1;
    bool unspecified = true;
    for (int i = 0; i < 15; ++i)
    {
        if (b[i] != 0)
        {
            loopback = false;
            unspecified = false;
            break;
        }
    }
    if (loopback && policy.blockLoopback)
        return "loopback address";
    if (unspecified && policy.blockUnspecified)
        return "unspecified address";
    if ((b[0] & 0xfe) == 0xfc && policy.blockPrivate)
        return "unique-local (private) address";
    if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80 && policy.blockLinkLocal)
        return kLinkLocalReason;
    if (b[0] == 0xff && policy.blockMulticastReserved)
        return "multicast address";
    return "";
}

bool isAllDigits(std::string_view token)
{
    if (token.empty())
        return false;
    for (const char c : token)
    {
        if (c < '0' || c > '9')
            return false;
    }
    return true;
}

bool isHexToken(std::string_view token)
{
    if (token.size() <= 2 || token[0] != '0' ||
        (token[1] != 'x' && token[1] != 'X'))
        return false;
    for (const char c : token.substr(2))
    {
        const bool digit = c >= '0' && c <= '9';
        const bool lower = c >= 'a' && c <= 'f';
        const bool upper = c >= 'A' && c <= 'F';
        if (!digit && !lower && !upper)
            return false;
    }
    return true;
}

bool looksLikeEncodedIp(std::string_view ip)
{
    if (ip.empty())
        return false;
    size_t partStart = 0;
    while (true)
    {
        const size_t dot = ip.find('.', partStart);
        const std::string_view token =
            (dot == std::string_view::npos)
                ? ip.substr(partStart)
                : ip.substr(partStart, dot - partStart);
        if (!isAllDigits(token) && !isHexToken(token))
            return false;
        if (dot == std::string_view::npos)
            return true;
        partStart = dot + 1;
    }
}

const char *reasonForIpString(std::string_view ip, const SsrfPolicy &policy)
{
    if (auto v4 = parseV4(ip))
        return v4BlockReason(*v4, policy);
    if (auto v6 = parseV6(ip))
        return v6BlockReason(*v6, policy);
    if (looksLikeEncodedIp(ip))
        return "encoded IP address";
    return "";
}

bool allowListBypasses(std::string_view ipToCheck,
                       std::string_view configuredHost,
                       const SsrfPolicy &policy)
{
    if (!isAllowListed(configuredHost, policy))
        return false;
    if (auto hostV4 = parseV4(configuredHost))
    {
        auto ipV4 = parseV4(ipToCheck);
        return ipV4 && *ipV4 == *hostV4;
    }
    if (auto hostV6 = parseV6(configuredHost))
    {
        auto ipV6 = parseV6(ipToCheck);
        return ipV6 && *ipV6 == *hostV6;
    }
    // configuredHost is an allowlisted *hostname* (not an IP literal).
    // A hostname entry cannot pin resolutions, so DNS zone takeover or
    // rebinding could point it at a dangerous address. Trust the
    // hostname for ordinary destinations, but keep a hard floor:
    // cloud-metadata and link-local resolutions are still blocked.
    // Operators that genuinely need an allowlisted name to resolve to
    // those ranges (e.g. a known internal metadata proxy) can opt that
    // specific host in via SsrfPolicy::allowHostsTrustRebinding.
    if (trustsRebinding(configuredHost, policy))
        return true;
    const char *reason = reasonForIpString(ipToCheck, policy);
    const std::string_view reasonView(reason);
    if (reasonView == kMetadataReason || reasonView == kLinkLocalReason)
        return false;
    return true;
}

}

SsrfPolicy SsrfGuard::tieredDefaultPolicy()
{
    return SsrfPolicy{};
}

bool SsrfGuard::isBlocked(const ultrantor::InetAddress &address,
                          const SsrfPolicy &policy,
                          std::string_view configuredHost)
{
    if (allowListBypasses(address.toIp(), configuredHost, policy))
        return false;
    return reasonForIpString(address.toIp(), policy)[0] != '\0';
}

bool SsrfGuard::isBlockedIpString(std::string_view ip,
                                  const SsrfPolicy &policy,
                                  std::string_view configuredHost)
{
    if (allowListBypasses(ip, configuredHost, policy))
        return false;
    return reasonForIpString(ip, policy)[0] != '\0';
}

std::string SsrfGuard::blockReason(std::string_view ip,
                                   const SsrfPolicy &policy)
{
    return reasonForIpString(ip, policy);
}

}
}
