#pragma once

#include <drogon/JsonValue.h>
#include <drogon/exports.h>
#include <optional>
#include <string>

namespace drogon
{
namespace security
{

// Parsed subset of an OpenID Connect discovery document. The caller is
// responsible for fetching the document from a trusted HTTPS endpoint
// and for validating that issuer matches the configured authority; the
// parser performs no network access so it stays unit testable.
struct OidcDiscovery
{
    std::string issuer;
    std::string jwksUri;
    std::string authorizationEndpoint;
    std::string tokenEndpoint;
    std::string userinfoEndpoint;
};

// Returns std::nullopt when document is not an object or when the
// required issuer or jwks_uri members are missing or not strings.
DROGON_EXPORT std::optional<OidcDiscovery> parseOidcDiscovery(
    const JsonValue &document) noexcept;

}
}
