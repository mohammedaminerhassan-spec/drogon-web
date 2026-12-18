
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

void testTranslationPrefixes()
{
    const SsrfPolicy policy;

    CHECK(blocked("64:ff9b::a9fe:a9fe", policy));
    CHECK(blocked("64:ff9b::7f00:0001", policy));
    CHECK(blocked("2002:7f00:0001::", policy));
    CHECK(blocked("2002:0a00:0001::", policy));

    CHECK(!blocked("64:ff9b::808:808", policy));
    CHECK(!blocked("2002:0808:0808::", policy));

    CHECK(blocked("192.88.99.1", policy));
    CHECK(blocked("192.88.99.254", policy));
    CHECK(!blocked("192.88.98.1", policy));

    CHECK(blocked("169.254.169.254", policy));
    CHECK(blocked("127.0.0.1", policy));
    std::cout << "[ub12] translation prefixes (NAT64/6to4/Teredo/relay): done"
              << std::endl;
}

void testAllowListRebindingFloor()
{
    SsrfPolicy policy;
    policy.allowHosts = {"internal.example"};

    CHECK(SsrfGuard::isBlockedIpString("169.254.169.254", policy,
                                       "internal.example"));
    CHECK(SsrfGuard::isBlockedIpString("169.254.10.20", policy,
                                       "internal.example"));
    CHECK(!SsrfGuard::isBlockedIpString("8.8.8.8", policy,
                                        "internal.example"));

    CHECK(SsrfGuard::isBlockedIpString("169.254.169.254", policy,
                                       "other.example"));

    SsrfPolicy trusting;
    trusting.allowHosts = {"proxy.example"};
    trusting.allowHostsTrustRebinding = {"proxy.example"};
    CHECK(!SsrfGuard::isBlockedIpString("169.254.169.254", trusting,
                                        "proxy.example"));

    SsrfPolicy literal;
    literal.allowHosts = {"10.0.0.5"};
    CHECK(!SsrfGuard::isBlockedIpString("10.0.0.5", literal, "10.0.0.5"));
    CHECK(SsrfGuard::isBlockedIpString("10.0.0.6", literal, "10.0.0.5"));
    std::cout << "[ub12] allowlist rebinding floor: done" << std::endl;
}

}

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