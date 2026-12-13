#pragma once

#include <drogon/JsonValue.h>
#include <drogon/exports.h>
#include <optional>
#include <string>

namespace drogon
{
namespace security
{
struct OidcDiscovery
{
    std::string issuer;
    std::string jwksUri;
    std::string authorizationEndpoint;
    std::string tokenEndpoint;
    std::string userinfoEndpoint;
};
DROGON_EXPORT std::optional<OidcDiscovery> parseOidcDiscovery(
    const JsonValue &document) noexcept;

}
}
