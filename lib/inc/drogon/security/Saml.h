#pragma once

#include <drogon/exports.h>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
namespace security
{
struct SamlSignatureContext
{
    std::string documentXml;
    std::string assertionXml;
    std::string referenceUri;
    std::vector<std::string> transforms;
    std::string digestMethod;
    std::string signatureMethod;
    std::string signatureValueBase64;
};
// The verifier callback receives the raw document and assertion XML,
// the reference URI, the transform URIs, and the digest and signature
// method URIs. Implementing it requires XML canonicalization together
// with digest and signature verification against a trusted IdP key.
// This library does not provide that step, and assertion consumption
// fails closed when no verifier is configured.
using SamlSignatureVerifier =
    std::function<bool(const SamlSignatureContext &)>;

struct SamlExpected
{
    std::string audience;
    std::string issuer;
    std::string expectedInResponseTo;
    std::string recipient;
    int64_t clockSkewSeconds{60};
    std::optional<int64_t> nowUnixSeconds;
    bool requireSignature{true};
    bool requireConditions{true};
    SamlSignatureVerifier signatureVerifier;
    std::function<bool(std::string_view)> assertionReplayCheck;
};

struct SamlAssertionResult
{
    bool ok{false};
    bool signatureVerified{false};
    bool signaturePresent{false};
    std::string error;
    std::string assertionId;
    std::string issuer;
    std::string subjectNameId;
    std::string nameIdFormat;
    std::string sessionIndex;
    std::map<std::string, std::vector<std::string>> attributes;
    int64_t notBefore{0};
    int64_t notOnOrAfter{0};
    bool hasConditions{false};
    explicit operator bool() const noexcept
    {
        return ok;
    }
};
DROGON_EXPORT SamlAssertionResult consumeSamlAssertion(
    std::string_view xml, const SamlExpected &expected) noexcept;

struct SamlSpConfig
{
    std::string entityId;
    std::string assertionConsumerServiceUrl;
    std::string identityProviderSsoUrl;
    std::string nameIdFormat;
    bool forceAuthn{false};
    bool isPassive{false};
    std::optional<int> attributeConsumingServiceIndex;
};
DROGON_EXPORT std::optional<std::string> buildSamlAuthnRequestXml(
    const SamlSpConfig &config) noexcept;
DROGON_EXPORT std::optional<std::string> buildSamlRedirectUrl(
    const SamlSpConfig &config, std::string_view relayState) noexcept;
DROGON_EXPORT std::optional<int64_t> parseSamlDateTime(
    std::string_view value) noexcept;
DROGON_EXPORT std::string formatSamlDateTime(int64_t unixSeconds) noexcept;

}
}
