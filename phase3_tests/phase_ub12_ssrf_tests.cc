// phase_ub12_ssrf_tests.cc — standalone suite for the drogon SSRF guard
// translation-prefix + allowlist-rebinding fixes (UB-12 batch, findings
// #23 and #24). Pure functions; no network.
//
// #23: NAT64 (64:ff9b::/96) and 6to4/Teredo (2002::/16) embed an IPv4
//   address that a gateway resolves on the client's behalf. Without
//   decoding them, 64:ff9b::a9fe:a9fe (-> 169.254.169.254) and
//   2002:7f00:0001:: (-> 127.0.0.1) slip through. Also covers the
//   deprecated 6to4 relay anycast 192.88.99.0/24.
// #24: an allowlisted *hostname* must still not resolve to cloud
//   metadata / link-local (DNS rebinding floor), unless it explicitly
//   opts in via allowHostsTrustRebinding.

#include <drogon/security/SsrfGuard.h>

#include <iostream>
#include <string>

namespace
{

int g_failures = 0;

#define CHECK(cond)                                                            \
    do                                                                         \
    {                                                                          \
        if (!(cond))                                                           \
        {                                                                      \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": "        \
                      << #cond << std::endl;                                   \
            ++g_failures;                                                      \
        }                                                                      \
    } while (false)

using drogon::security::SsrfGuard;
using drogon::security::SsrfPolicy;

static bool blocked(const std::string &ip, const SsrfPolicy &policy)
{
    return !SsrfGuard::blockReason(ip, policy).empty();
}

// #23: translation prefixes must decode their embedded v4 and be judged
// by the v4 rules.
void testTranslationPrefixes()
{
    const SsrfPolicy policy;  // strict defaults

    // NAT64 well-known prefix embedding the cloud-metadata address.
    CHECK(blocked("64:ff9b::a9fe:a9fe", policy));
    // NAT64 embedding loopback.
    CHECK(blocked("64:ff9b::7f00:0001", policy));
    // 6to4 / Teredo embedding loopback.
    CHECK(blocked("2002:7f00:0001::", policy));
    // 6to4 embedding a private address.
    CHECK(blocked("2002:0a00:0001::", policy));  // -> 10.0.0.1

    // Benign embedded v4 (public) must NOT be blocked — the guard
    // judges the decoded destination, it does not blanket-ban the
    // translation prefixes.
    CHECK(!blocked("64:ff9b::808:808", policy));    // -> 8.8.8.8
    CHECK(!blocked("2002:0808:0808::", policy));    // -> 8.8.8.8

    // Deprecated 6to4 relay anycast 192.88.99.0/24.
    CHECK(blocked("192.88.99.1", policy));
    CHECK(blocked("192.88.99.254", policy));
    // A neighbouring public address is not caught by the /24.
    CHECK(!blocked("192.88.98.1", policy));

    // Direct metadata / loopback still blocked (regression guard).
    CHECK(blocked("169.254.169.254", policy));
    CHECK(blocked("127.0.0.1", policy));
    std::cout << "[ub12] translation prefixes (NAT64/6to4/Teredo/relay): done"
              << std::endl;
}

// #24: allowlisted hostname rebinding floor.
void testAllowListRebindingFloor()
{
    SsrfPolicy policy;
    policy.allowHosts = {"internal.example"};

    // An allowlisted hostname that rebinds to cloud metadata is still
    // blocked (the floor), even though the host is trusted.
    CHECK(SsrfGuard::isBlockedIpString("169.254.169.254", policy,
                                       "internal.example"));
    // ... and link-local too.
    CHECK(SsrfGuard::isBlockedIpString("169.254.10.20", policy,
                                       "internal.example"));
    // An ordinary (public) resolution for the allowlisted host is
    // allowed — the floor only covers metadata/link-local.
    CHECK(!SsrfGuard::isBlockedIpString("8.8.8.8", policy,
                                        "internal.example"));

    // A host that is NOT allowlisted is judged purely by address (the
    // metadata address is blocked regardless of host).
    CHECK(SsrfGuard::isBlockedIpString("169.254.169.254", policy,
                                       "other.example"));

    // Opt-in: allowHostsTrustRebinding exempts the host from the floor.
    SsrfPolicy trusting;
    trusting.allowHosts = {"proxy.example"};
    trusting.allowHostsTrustRebinding = {"proxy.example"};
    CHECK(!SsrfGuard::isBlockedIpString("169.254.169.254", trusting,
                                        "proxy.example"));

    // IP-literal allowlist entries still pin only the exact address.
    SsrfPolicy literal;
    literal.allowHosts = {"10.0.0.5"};
    CHECK(!SsrfGuard::isBlockedIpString("10.0.0.5", literal, "10.0.0.5"));
    CHECK(SsrfGuard::isBlockedIpString("10.0.0.6", literal, "10.0.0.5"));
    std::cout << "[ub12] allowlist rebinding floor: done" << std::endl;
}

}  // namespace

int main()
{
    testTranslationPrefixes();
    testAllowListRebindingFloor();
    if (g_failures != 0)
    {
        std::cerr << "phase_ub12_ssrf_tests: " << g_failures << " FAILURE(s)"
                  << std::endl;
        return 1;
    }
    std::cout << "phase_ub12_ssrf_tests: ALL PASS" << std::endl;
    return 0;
}