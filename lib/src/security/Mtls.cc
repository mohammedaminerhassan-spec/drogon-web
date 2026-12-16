#include <drogon/security/Crypto.h>
#include <drogon/security/Mtls.h>
#include <algorithm>
#include <cctype>

namespace drogon
{
namespace security
{
namespace
{

std::string normalizeFingerprint(std::string_view value)
{
    std::string out;
    out.reserve(value.size());
    for (char ch : value)
    {
        if (ch == ':' || ch == ' ' || ch == '-')
            continue;
        out.push_back(
            static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

}
ultrantor::TLSPolicyPtr makeServerMtlsPolicy(
    const ultrantor::TLSPolicyPtr &base,
    const std::string &caPathOrPem)
{
    ultrantor::TLSPolicyPtr policy;
    if (base)
        policy = std::make_shared<ultrantor::TLSPolicy>(*base);
    else
        policy = ultrantor::TLSPolicy::defaultServerPolicy(std::string(),
                                                         std::string());
    if (!caPathOrPem.empty())
        policy->setCaPath(caPathOrPem);
    // Request AND require a client certificate. Despite the method
    // name, setPeerCertificateRequest(true) sets both
    // requestPeerCertificate_ and requirePeerCertificate_ (see
    // TLSPolicy.h), and the TLS provider turns requirePeerCertificate_
    // into SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT. Without
    // the require flag a server configured for mTLS would still accept
    // connections from peers that present no certificate (e.g. when the
    // CA is missing), so this call is what makes the client cert
    // mandatory. It is set unconditionally — including when no CA path
    // is supplied — so mTLS never silently degrades to "optional".
    policy->setPeerCertificateRequest(true);
    policy->setCertificateVerification(true);
    return policy;
}

bool hasPeerCertificate(const HttpRequestPtr &req) noexcept
{
    try
    {
        return req && req->peerCertificate() != nullptr;
    }
    catch (...)
    {
        return false;
    }
}

bool peerCertificateSha256Matches(const HttpRequestPtr &req,
                                  std::string_view expectedSha256Hex) noexcept
{
    try
    {
        if (!req || !req->peerCertificate())
            return false;
        const std::string expected = normalizeFingerprint(expectedSha256Hex);
        if (expected.empty())
            return false;
        const std::string actual =
            normalizeFingerprint(req->peerCertificate()->sha256Fingerprint());
        return constantTimeEqual(actual, expected);
    }
    catch (...)
    {
        return false;
    }
}

}
}
