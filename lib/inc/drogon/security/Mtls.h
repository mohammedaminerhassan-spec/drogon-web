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
DROGON_EXPORT trantor::TLSPolicyPtr makeServerMtlsPolicy(
    const trantor::TLSPolicyPtr &base,
    const std::string &caPathOrPem);
DROGON_EXPORT bool peerCertificateSha256Matches(
    const HttpRequestPtr &req,
    std::string_view expectedSha256Hex) noexcept;
DROGON_EXPORT bool hasPeerCertificate(const HttpRequestPtr &req) noexcept;

}
}
