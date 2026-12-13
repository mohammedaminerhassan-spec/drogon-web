#include <drogon/security/Oidc.h>

namespace drogon
{
namespace security
{
namespace
{

std::string stringMember(const JsonValue &document, const char *name)
{
    if (!document.isObject() || !document.isMember(name))
        return std::string();
    const JsonValue &value = document[name];
    if (!value.isString())
        return std::string();
    return value.asString();
}

}
std::optional<OidcDiscovery> parseOidcDiscovery(
    const JsonValue &document) noexcept
{
    try
    {
        OidcDiscovery discovery;
        discovery.issuer = stringMember(document, "issuer");
        discovery.jwksUri = stringMember(document, "jwks_uri");
        if (discovery.issuer.empty() || discovery.jwksUri.empty())
            return std::nullopt;
        discovery.authorizationEndpoint =
            stringMember(document, "authorization_endpoint");
        discovery.tokenEndpoint = stringMember(document, "token_endpoint");
        discovery.userinfoEndpoint = stringMember(document, "userinfo_endpoint");
        return discovery;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

}
}
