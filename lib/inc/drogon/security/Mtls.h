#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/exports.h>
#include <trantor/net/TLSPolicy.h>
#include <string>
#include <string_view>

namespace drogon
{
namespace security
{

// Mutual TLS wiring over the existing trantor TLSPolicy seam. There is
// no clean SSL_CTX hook exposed to drogon filters, so the supported
// pattern is: configure the listener with a TLSPolicy that requests a
// peer certificate (see makeServerMtlsPolicy), then authorize the peer
// per request with peerCertificateSha256Matches or the fingerprint
// carried by HttpRequest::peerCertificate().
//
// makeServerMtlsPolicy copies base (or creates a default server policy
// when base is null), requires a client certificate chained to
// caPathOrPem, and enables certificate validation. An empty caPathOrPem
// leaves the CA setting of base unchanged. The caller passes the
// resulting policy to the listener registration used by the app.
DROGON_EXPORT trantor::TLSPolicyPtr makeServerMtlsPolicy(
    const trantor::TLSPolicyPtr &base,
    const std::string &caPathOrPem);

// True when the request arrived over TLS with a peer certificate whose
// SHA-256 fingerprint equals expectedSha256Hex (case-insensitive, with
// optional colon separators). The comparison is constant time after
// normalisation; fingerprints are not secret, but pinning checks should
// not become a timing oracle for partially known values.
DROGON_EXPORT bool peerCertificateSha256Matches(
    const HttpRequestPtr &req,
    std::string_view expectedSha256Hex) noexcept;

// True when any peer certificate was presented. Presentation alone is
// not authentication: combine with a CA requirement in the policy or
// with fingerprint pinning before granting access.
DROGON_EXPORT bool hasPeerCertificate(const HttpRequestPtr &req) noexcept;

}
}
