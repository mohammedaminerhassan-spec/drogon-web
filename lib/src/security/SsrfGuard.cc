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
        return "cloud metadata address";
    if (b0 == 127 && policy.blockLoopback)
        return "loopback address";
    if (b0 == 10 && policy.blockPrivate)
        return "private address";
    if (b0 == 172 && b1 >= 16 && b1 <= 31 && policy.blockPrivate)
        return "private address";
    if (b0 == 192 && b1 == 168 && policy.blockPrivate)
        return "private address";
    if (b0 == 169 && b1 == 254 && policy.blockLinkLocal)
        return "link-local address";
    if (b0 == 100 && b1 >= 64 && b1 <= 127 && policy.blockCgnat)
        return "CGNAT shared address space";
    if (b0 == 0 && policy.blockUnspecified)
        return "unspecified address";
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
        return "link-local address";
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

// Resolver libraries (inet_aton/getaddrinfo) also accept encoded IPv4 forms
// that parseV4 rejects: a single decimal integer (2130706433), short forms
// (127.1), octal parts (0177.0.0.1) and hex parts (0x7f000001). A literal
// made only of numeric or 0x-hex labels can never be a public hostname (a
// TLD is never all-numeric), so treating it as a blocked address is safe:
// ordinary hostnames still return no reason here and are judged after DNS
// resolution on their resolved addresses. The phase4 ssrfTests cover
// both shapes.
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

bool allowListBypasses(std::string_view ipToCheck,
                       std::string_view configuredHost,
                       const SsrfPolicy &policy)
{
    if (!isAllowListed(configuredHost, policy))
        return false;
    // A hostname entry bypasses any resolved address (legacy semantics:
    // the operator explicitly trusted that name). An IP-literal entry
    // bypasses only that exact address, so an allowlisted literal cannot
    // be used to reach a different private address.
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
    return true;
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

}

SsrfPolicy SsrfGuard::tieredDefaultPolicy()
{
    // Fail-closed baseline (Phase-1): identical to the strict
    // SsrfPolicy{} defaults, so private and loopback destinations are
    // blocked unless the application explicitly constructs a
    // permissive policy. The historical tiered behavior (allow
    // loopback/private, block only metadata/link-local/unspecified/
    // multicast) is still available by explicitly building an
    // SsrfPolicy with blockPrivate/blockLoopback set to false.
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
