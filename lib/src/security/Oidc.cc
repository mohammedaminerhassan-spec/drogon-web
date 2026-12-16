#include <drogon/security/Oidc.h>
#include <drogon/security/Crypto.h>
#include <drogon/security/SecureString.h>
#include <drogon/utils/Utilities.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <algorithm>
#include <cctype>
#include <limits>
#include <set>
#include <utility>

namespace drogon
{
namespace security
{
namespace
{

constexpr int64_t kMinTtlSeconds = 60;
constexpr int64_t kMaxTtlSeconds = 86400;
constexpr int64_t kDiscoveryRetryCooldownSeconds = 10;
constexpr std::size_t kMaxJwksHardKeys = 1024;
constexpr std::size_t kMaxDiscoveryWaiters = 1024;
constexpr std::size_t kMaxKeyWaiters = 1024;

std::string stringMember(const JsonValue &document, const char *name)
{
    if (!document.isObject() || !document.isMember(name))
        return std::string();
    const JsonValue &value = document[name];
    if (!value.isString())
        return std::string();
    return value.asString();
}

std::vector<std::string> stringArrayMember(const JsonValue &document,
                                           const char *name)
{
    std::vector<std::string> values;
    if (!document.isObject() || !document.isMember(name))
        return values;
    const JsonValue &value = document[name];
    if (!value.isArray())
        return values;
    for (const JsonValue &element : value.elements())
    {
        if (element.isString())
            values.push_back(element.asString());
    }
    return values;
}

std::optional<std::string> sha256Bytes(std::string_view data) noexcept
{
    try
    {
        unsigned char digest[EVP_MAX_MD_SIZE] = {};
        unsigned int digestLen = 0;
        if (EVP_Digest(data.data(),
                       data.size(),
                       digest,
                       &digestLen,
                       EVP_sha256(),
                       nullptr) != 1 ||
            digestLen != 32)
        {
            ERR_clear_error();
            return std::nullopt;
        }
        return std::string(reinterpret_cast<const char *>(digest), digestLen);
    }
    catch (...)
    {
        return std::nullopt;
    }
}

int64_t clampTtlSeconds(int64_t requested, int64_t fallback) noexcept
{
    int64_t ttl = requested > 0 ? requested : fallback;
    if (ttl < kMinTtlSeconds)
        ttl = kMinTtlSeconds;
    if (ttl > kMaxTtlSeconds)
        ttl = kMaxTtlSeconds;
    return ttl;
}

std::optional<int64_t> parseCacheControlMaxAge(std::string_view header) noexcept
{
    std::size_t pos = 0;
    while (pos < header.size())
    {
        const std::size_t comma = header.find(',', pos);
        std::string_view directive = header.substr(
            pos, comma == std::string_view::npos ? std::string_view::npos
                                                 : comma - pos);
        while (!directive.empty() &&
               (directive.front() == ' ' || directive.front() == '\t'))
            directive.remove_prefix(1);
        while (!directive.empty() &&
               (directive.back() == ' ' || directive.back() == '\t'))
            directive.remove_suffix(1);
        const std::string_view kMaxAge = "max-age=";
        if (directive.size() > kMaxAge.size() &&
            drogon::utils::ci_equals(directive.substr(0, kMaxAge.size()),
                                     kMaxAge))
        {
            const std::string_view digits = directive.substr(kMaxAge.size());
            int64_t value = 0;
            for (const char ch : digits)
            {
                if (ch < '0' || ch > '9')
                    return std::nullopt;
                if (value > (kMaxTtlSeconds * 10))
                    return kMaxTtlSeconds;
                value = value * 10 + (ch - '0');
            }
            return value;
        }
        if (comma == std::string_view::npos)
            break;
        pos = comma + 1;
    }
    return std::nullopt;
}
bool splitAbsoluteUrl(std::string_view url,
                      std::string &originOut,
                      std::string &pathOut) noexcept
{
    originOut.clear();
    pathOut.clear();
    if (url.empty() || url.find('#') != std::string_view::npos)
        return false;
    for (const char ch : url)
    {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c <= ' ' || c == 0x7f)
            return false;
    }
    const std::size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string_view::npos || schemeEnd == 0)
        return false;
    const std::string_view scheme = url.substr(0, schemeEnd);
    if (!drogon::utils::ci_equals(scheme, "http") &&
        !drogon::utils::ci_equals(scheme, "https"))
        return false;
    const std::size_t hostBegin = schemeEnd + 3;
    if (hostBegin >= url.size())
        return false;
    std::size_t hostEnd = url.size();
    for (std::size_t i = hostBegin; i < url.size(); ++i)
    {
        if (url[i] == '/' || url[i] == '?')
        {
            hostEnd = i;
            break;
        }
    }
    if (hostEnd == hostBegin)
        return false;
    const std::string_view authority =
        url.substr(hostBegin, hostEnd - hostBegin);
    if (authority.find('@') != std::string_view::npos)
        return false;
    originOut = std::string(url.substr(0, hostEnd));
    if (hostEnd >= url.size())
    {
        pathOut = "/";
        return true;
    }
    if (url[hostEnd] == '?')
    {
        pathOut = std::string(url.substr(hostEnd));
        pathOut.insert(pathOut.begin(), '/');
        return true;
    }
    pathOut = std::string(url.substr(hostEnd));
    return true;
}

bool isAbsoluteHttpUrl(std::string_view url) noexcept
{
    std::string origin;
    std::string path;
    return splitAbsoluteUrl(url, origin, path);
}

// Lowercased scheme ("http"/"https") of an absolute URL, or "" when the
// URL has no usable scheme.
std::string urlSchemeLower(std::string_view url) noexcept
{
    const std::size_t sep = url.find("://");
    if (sep == std::string_view::npos || sep == 0)
        return "";
    std::string scheme(url.substr(0, sep));
    for (char &c : scheme)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return scheme;
}

// Lowercased host of an absolute URL (port stripped, IPv6 literals kept
// in their bracketed form), or "" when unparseable.
std::string urlHostLower(std::string_view url) noexcept
{
    const std::size_t sep = url.find("://");
    if (sep == std::string_view::npos)
        return "";
    std::size_t hostBegin = sep + 3;
    std::size_t hostEnd = url.size();
    for (std::size_t i = hostBegin; i < url.size(); ++i)
    {
        if (url[i] == '/' || url[i] == '?')
        {
            hostEnd = i;
            break;
        }
    }
    std::string_view authority = url.substr(hostBegin, hostEnd - hostBegin);
    std::string_view host = authority;
    if (!authority.empty() && authority.front() == '[')
    {
        const std::size_t close = authority.find(']');
        host = (close == std::string_view::npos) ? authority
                                                 : authority.substr(0, close + 1);
    }
    else
    {
        const std::size_t colon = authority.find(':');
        if (colon != std::string_view::npos)
            host = authority.substr(0, colon);
    }
    std::string lowered(host);
    for (char &c : lowered)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lowered;
}

// True for hosts that are unambiguously this machine: the "localhost"
// name, any 127.0.0.0/8 loopback address, or the ::1 IPv6 loopback.
// Used to allow plaintext http only for local development issuers.
bool isLocalhostHost(std::string_view host)
{
    if (host.empty())
        return false;
    if (host == "localhost" || host == "::1" || host == "[::1]")
        return true;
    return host.size() >= 4 && host.compare(0, 4, "127.") == 0;
}

std::string formEncode(
    const std::vector<std::pair<std::string, std::string>> &fields)
{
    std::string body;
    for (const auto &field : fields)
    {
        if (!body.empty())
            body.push_back('&');
        body.append(drogon::utils::urlEncodeComponent(field.first));
        body.push_back('=');
        body.append(drogon::utils::urlEncodeComponent(field.second));
    }
    return body;
}

std::string basicAuthValue(std::string_view clientId,
                           std::string_view clientSecret)
{
    std::string idEncoded =
        drogon::utils::urlEncodeComponent(std::string(clientId));
    std::string secretEncoded =
        drogon::utils::urlEncodeComponent(std::string(clientSecret));
    std::string joined = idEncoded;
    joined.push_back(':');
    joined.append(secretEncoded);
    wipeStdString(idEncoded);
    wipeStdString(secretEncoded);
    const SecureString credentials(joined);
    wipeStdString(joined);
    std::string value = "Basic ";
    value.append(drogon::utils::base64Encode(
        reinterpret_cast<const unsigned char *>(credentials.data()),
        credentials.size(),
        false,
        true));
    return value;
}

HttpRequestPtr makeEndpointRequest(const std::string &absoluteUrl,
                                   HttpMethod method,
                                   std::string &errorOut)
{
    std::string origin;
    std::string path;
    if (!splitAbsoluteUrl(absoluteUrl, origin, path))
    {
        errorOut = "endpoint URL is malformed";
        return nullptr;
    }
    (void)origin;
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(method);
    req->setPathEncode(false);
    req->setPath(std::move(path));
    return req;
}

struct UnverifiedHeader
{
    std::string kid;
    JwtAlgorithm algorithm{JwtAlgorithm::RS256};
};
std::optional<UnverifiedHeader> readUnverifiedHeader(
    std::string_view token) noexcept
{
    try
    {
        const std::size_t dot = token.find('.');
        if (dot == std::string_view::npos || dot == 0)
            return std::nullopt;
        const auto headerJson =
            base64UrlDecodeStrict(token.substr(0, dot));
        if (!headerJson)
            return std::nullopt;
        JsonValue header;
        std::string parseError;
        if (!JsonValue::tryParse(*headerJson, header, &parseError) ||
            !header.isObject())
            return std::nullopt;
        const std::string algText = stringMember(header, "alg");
        const auto algorithm = jwtAlgorithmFromString(algText);
        if (!algorithm)
            return std::nullopt;
        UnverifiedHeader out;
        out.kid = stringMember(header, "kid");
        out.algorithm = *algorithm;
        return out;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

JwtVerifyResult failedVerify(std::string error)
{
    JwtVerifyResult result;
    result.ok = false;
    result.error = std::move(error);
    return result;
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
        if (isAbsoluteHttpUrl(discovery.jwksUri) == false)
            return std::nullopt;
        if (!discovery.authorizationEndpoint.empty() &&
            !isAbsoluteHttpUrl(discovery.authorizationEndpoint))
            return std::nullopt;
        discovery.tokenEndpoint = stringMember(document, "token_endpoint");
        discovery.userinfoEndpoint =
            stringMember(document, "userinfo_endpoint");
        discovery.revocationEndpoint =
            stringMember(document, "revocation_endpoint");
        discovery.introspectionEndpoint =
            stringMember(document, "introspection_endpoint");
        discovery.endSessionEndpoint =
            stringMember(document, "end_session_endpoint");
        discovery.idTokenSigningAlgValues = stringArrayMember(
            document, "id_token_signing_alg_values_supported");
        discovery.tokenEndpointAuthMethods = stringArrayMember(
            document, "token_endpoint_auth_methods_supported");
        return discovery;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

std::optional<PkcePair> generatePkce() noexcept
{
    try
    {
        const std::string verifier =
            base64UrlEncode(secureRandomBytesString(32));
        const auto challengeBytes = sha256Bytes(verifier);
        if (!challengeBytes)
            return std::nullopt;
        PkcePair pair;
        pair.verifier = verifier;
        pair.codeChallenge = base64UrlEncode(*challengeBytes);
        return pair;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

std::optional<std::string> generateOidcTokenValue() noexcept
{
    try
    {
        return base64UrlEncode(secureRandomBytesString(32));
    }
    catch (...)
    {
        return std::nullopt;
    }
}

std::optional<std::string> buildAuthorizationUrl(
    const OidcDiscovery &discovery,
    const AuthorizationRequestParams &params) noexcept
{
    try
    {
        if (discovery.authorizationEndpoint.empty() ||
            !isAbsoluteHttpUrl(discovery.authorizationEndpoint) ||
            params.clientId.empty() || params.redirectUri.empty() ||
            params.responseType.empty())
            return std::nullopt;
        std::vector<std::pair<std::string, std::string>> fields;
        fields.emplace_back("response_type", params.responseType);
        fields.emplace_back("client_id", params.clientId);
        fields.emplace_back("redirect_uri", params.redirectUri);
        if (!params.scope.empty())
            fields.emplace_back("scope", params.scope);
        if (!params.state.empty())
            fields.emplace_back("state", params.state);
        if (!params.nonce.empty())
            fields.emplace_back("nonce", params.nonce);
        if (params.pkceEnabled)
        {
            std::string challenge = params.pkce.codeChallenge;
            if (challenge.empty() && !params.pkce.verifier.empty())
            {
                const auto challengeBytes =
                    sha256Bytes(params.pkce.verifier);
                if (!challengeBytes)
                    return std::nullopt;
                challenge = base64UrlEncode(*challengeBytes);
            }
            if (challenge.empty())
                return std::nullopt;
            fields.emplace_back("code_challenge", challenge);
            fields.emplace_back("code_challenge_method", "S256");
        }
        for (const auto &extra : params.extraParams)
        {
            if (!extra.first.empty())
                fields.push_back(extra);
        }
        std::string url = discovery.authorizationEndpoint;
        url.push_back(
            url.find('?') == std::string::npos ? '?' : '&');
        url.append(formEncode(fields));
        return url;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

TokenResponse parseTokenResponse(const JsonValue &document) noexcept
{
    TokenResponse result;
    try
    {
        result.raw = document;
        if (!document.isObject())
        {
            result.error = "token response is malformed";
            return result;
        }
        const std::string errorText = stringMember(document, "error");
        if (!errorText.empty())
        {
            result.error = errorText;
            const std::string description =
                stringMember(document, "error_description");
            if (!description.empty())
            {
                result.error.append(": ");
                result.error.append(description);
            }
            if (result.error.size() > 512)
                result.error.resize(512);
            return result;
        }
        result.accessToken = stringMember(document, "access_token");
        result.idToken = stringMember(document, "id_token");
        result.refreshToken = stringMember(document, "refresh_token");
        result.tokenType = stringMember(document, "token_type");
        result.scope = stringMember(document, "scope");
        if (document.isMember("expires_in") &&
            document["expires_in"].isNumeric())
        {
            const double value = document["expires_in"].asDouble();
            if (value > 0 && value <= 9007199254740991.0)
                result.expiresIn = static_cast<int64_t>(value);
        }
        if (result.accessToken.empty())
        {
            result.error = "token response has no access_token";
            return result;
        }
        result.ok = true;
        return result;
    }
    catch (...)
    {
        TokenResponse failed;
        failed.error = "token response is malformed";
        return failed;
    }
}

TokenIntrospection parseTokenIntrospection(
    const JsonValue &document) noexcept
{
    TokenIntrospection result;
    try
    {
        if (!document.isObject() || !document.isMember("active") ||
            !document["active"].isBool())
        {
            result.error = "introspection response is malformed";
            return result;
        }
        result.claims = document;
        result.active = document["active"].asBool();
        result.ok = true;
        return result;
    }
    catch (...)
    {
        TokenIntrospection failed;
        failed.error = "introspection response is malformed";
        return failed;
    }
}

std::set<JwtAlgorithm> allowedIdTokenAlgorithms(
    const OidcDiscovery &discovery) noexcept
{
    std::set<JwtAlgorithm> allowed;
    for (const std::string &name : discovery.idTokenSigningAlgValues)
    {
        const auto algorithm = jwtAlgorithmFromString(name);
        if (algorithm && *algorithm != JwtAlgorithm::HS256)
            allowed.insert(*algorithm);
    }
    if (allowed.empty())
    {
        allowed.insert(JwtAlgorithm::RS256);
        allowed.insert(JwtAlgorithm::ES256);
        allowed.insert(JwtAlgorithm::EdDSA);
    }
    return allowed;
}

JwtVerifyResult validateIdToken(std::string_view idToken,
                                const OidcDiscovery &discovery,
                                const JwtKeyResolver &resolver,
                                const JwtExpected &expected,
                                std::string_view expectedNonce) noexcept
{
    try
    {
        const std::set<JwtAlgorithm> discovered =
            allowedIdTokenAlgorithms(discovery);
        std::set<JwtAlgorithm> effectiveAlgorithms;
        for (const JwtAlgorithm algorithm : expected.allowedAlgorithms)
        {
            if (discovered.find(algorithm) != discovered.end())
                effectiveAlgorithms.insert(algorithm);
        }
        if (effectiveAlgorithms.empty())
        {
            JwtVerifyResult failed;
            failed.error = "algorithm not allowed";
            return failed;
        }
        JwtExpected effective = expected;
        effective.allowedAlgorithms = std::move(effectiveAlgorithms);
        if (effective.issuer.empty())
            effective.issuer = discovery.issuer;
        JwtVerifyResult verified =
            decodeAndVerify(idToken, resolver, effective);
        if (!verified)
            return verified;
        const std::string subject = stringMember(verified.claims, "sub");
        if (subject.empty())
        {
            verified.ok = false;
            verified.error = "missing sub claim";
            return verified;
        }
        if (!expectedNonce.empty())
        {
            const std::string nonce =
                stringMember(verified.claims, "nonce");
            if (nonce.empty() ||
                !constantTimeEqual(nonce, expectedNonce))
            {
                verified.ok = false;
                verified.error = "nonce mismatch";
                return verified;
            }
        }
        return verified;
    }
    catch (...)
    {
        return failedVerify("verification failed");
    }
}

JwksCache::JwksCache(std::size_t maxKeys,
                     int64_t minRefetchIntervalSeconds) noexcept
    : maxKeys_(maxKeys == 0 ? 1 : (std::min)(maxKeys, kMaxJwksHardKeys)),
      minRefetchIntervalSeconds_(
          (std::max)(int64_t{0}, minRefetchIntervalSeconds))
{
}

std::shared_ptr<const JwksCache::JwksState> JwksCache::loadState() const
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    return state_.load();
#else
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
#endif
}

void JwksCache::storeState(std::shared_ptr<const JwksState> state)
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    state_.store(std::move(state));
#else
    std::lock_guard<std::mutex> lock(mutex_);
    state_ = std::move(state);
#endif
}

std::optional<JwtKey> JwksCache::resolve(std::string_view kid,
                                         JwtAlgorithm algorithm) const
{
    const auto state = loadState();
    if (!state || !state->hasExpiry ||
        std::chrono::steady_clock::now() >= state->expiresAt)
        return std::nullopt;
    for (const auto &entry : state->entries)
    {
        if (entry.second.algorithm != algorithm)
            continue;
        if (kid.empty() || entry.first == kid)
            return entry.second;
    }
    return std::nullopt;
}

bool JwksCache::updateFromJwksJson(const JsonValue &jwks,
                                   int64_t ttlSeconds,
                                   std::string &errorOut)
{
    errorOut.clear();
    try
    {
        if (!jwks.isObject() || !jwks.isMember("keys") ||
            !jwks["keys"].isArray())
        {
            errorOut = "jwks document is malformed";
            return false;
        }
        const JsonValue &keys = jwks["keys"];
        if (keys.empty() || keys.size() > maxKeys_)
        {
            errorOut = "jwks key count is out of bounds";
            return false;
        }
        std::vector<std::pair<std::string, JwtKey>> entries;
        entries.reserve(keys.size());
        for (const JsonValue &jwk : keys.elements())
        {
            if (!jwk.isObject())
                continue;
            const std::string kid = stringMember(jwk, "kid");
            auto key = keyFromJwk(jwk);
            if (!key)
                continue;
            bool duplicate = false;
            for (const auto &existing : entries)
            {
                if (existing.first == kid &&
                    existing.second.algorithm == key->algorithm)
                {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate)
                entries.emplace_back(kid, std::move(*key));
        }
        if (entries.empty())
        {
            errorOut = "jwks document has no usable keys";
            return false;
        }
        const int64_t ttl = clampTtlSeconds(ttlSeconds, 300);
        JwksState nextState;
        nextState.entries = std::move(entries);
        nextState.expiresAt =
            std::chrono::steady_clock::now() + std::chrono::seconds(ttl);
        nextState.hasExpiry = true;
        storeState(
            std::make_shared<const JwksState>(std::move(nextState)));
        return true;
    }
    catch (...)
    {
        errorOut = "jwks update failed";
        return false;
    }
}

bool JwksCache::isFresh() const noexcept
{
    const auto state = loadState();
    return state && state->hasExpiry &&
           std::chrono::steady_clock::now() < state->expiresAt;
}

bool JwksCache::tryBeginRefetch() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (refetchInFlight_)
        return false;
    const auto now = std::chrono::steady_clock::now();
    if (hasRefetched_ && minRefetchIntervalSeconds_ > 0 &&
        now - lastRefetchAt_ <
            std::chrono::seconds(minRefetchIntervalSeconds_))
        return false;
    refetchInFlight_ = true;
    hasRefetched_ = true;
    lastRefetchAt_ = now;
    return true;
}

void JwksCache::endRefetch() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    refetchInFlight_ = false;
}

std::size_t JwksCache::size() const noexcept
{
    const auto state = loadState();
    return state ? state->entries.size() : 0;
}

OidcClient::OidcClient(OidcClientConfig config)
    : config_(std::move(config)),
      jwks_(std::make_shared<JwksCache>(
          config_.maxJwksKeys == 0 ? std::size_t{1} : config_.maxJwksKeys,
          config_.jwksMinRefetchIntervalSeconds))
{
}

HttpClientPtr OidcClient::makeClient(
    const std::string &absoluteUrl) const
{
    HttpClientPtr client;
    if (config_.httpClientFactory)
        client = config_.httpClientFactory(absoluteUrl);
    else
        client = HttpClient::newHttpClient(
            absoluteUrl,
            ultrantor::EventLoop::getEventLoopOfCurrentThread(),
            true);
    if (client)
        client->setMaxResponseBodySize(config_.maxResponseBodyBytes);
    return client;
}

std::shared_ptr<const OidcClient::DiscoveryState>
OidcClient::loadDiscoveryState() const
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    return discoveryState_.load();
#else
    std::lock_guard<std::mutex> lock(discoveryMutex_);
    return discoveryState_;
#endif
}

std::shared_ptr<const OidcClient::DiscoveryState>
OidcClient::loadDiscoveryStateLocked() const
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    return discoveryState_.load();
#else
    return discoveryState_;
#endif
}

void OidcClient::storeDiscoveryStateLocked(
    std::shared_ptr<const DiscoveryState> state)
{
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    discoveryState_.store(std::move(state));
#else
    discoveryState_ = std::move(state);
#endif
}

std::optional<OidcDiscovery> OidcClient::cachedDiscovery() const noexcept
{
    const auto state = loadDiscoveryState();
    if (state &&
        std::chrono::steady_clock::now() < state->expiresAt)
        return state->discovery;
    return std::nullopt;
}

void OidcClient::fetchDiscoveryAsync(bool forceRefresh,
                                     OidcDiscoveryCallback callback)
{
    if (!callback)
        return;
    if (!forceRefresh)
    {
        const auto cachedState = loadDiscoveryState();
        if (cachedState &&
            std::chrono::steady_clock::now() < cachedState->expiresAt)
        {
            auto cached = cachedState->discovery;
            callback(cached, std::string());
            return;
        }
    }
    {
        std::unique_lock<std::mutex> lock(discoveryMutex_);
        const auto now = std::chrono::steady_clock::now();
        if (!forceRefresh)
        {
            const auto state = loadDiscoveryStateLocked();
            if (state && now < state->expiresAt)
            {
                auto cached = state->discovery;
                lock.unlock();
                callback(cached, std::string());
                return;
            }
        }
        if (discoveryInFlight_)
        {
            if (discoveryWaiters_.size() >= kMaxDiscoveryWaiters)
            {
                lock.unlock();
                callback(std::nullopt,
                         std::string("discovery refetch rate limited"));
                return;
            }
            discoveryWaiters_.push_back(std::move(callback));
            return;
        }
        if (hasDiscoveryAttempt_ &&
            lastDiscoveryAttemptAt_ +
                    std::chrono::seconds(kDiscoveryRetryCooldownSeconds) >
                now)
        {
            lock.unlock();
            callback(std::nullopt,
                     std::string("discovery refetch rate limited"));
            return;
        }
        discoveryInFlight_ = true;
        hasDiscoveryAttempt_ = true;
        lastDiscoveryAttemptAt_ = now;
    }
    auto finish = [this, callback](std::optional<OidcDiscovery> discovery,
                                   std::string error) mutable {
        std::vector<OidcDiscoveryCallback> waiters;
        {
            std::lock_guard<std::mutex> lock(discoveryMutex_);
            discoveryInFlight_ = false;
            if (discovery)
            {
                DiscoveryState nextState;
                nextState.discovery = *discovery;
                nextState.expiresAt =
                    std::chrono::steady_clock::now() +
                    std::chrono::seconds(clampTtlSeconds(
                        config_.discoveryTtlSeconds, 3600));
                storeDiscoveryStateLocked(
                    std::make_shared<const DiscoveryState>(
                        std::move(nextState)));
            }
            waiters = std::move(discoveryWaiters_);
            discoveryWaiters_.clear();
        }
        callback(discovery, error);
        for (auto &waiter : waiters)
            waiter(discovery, error);
    };
    std::string origin;
    std::string issuerPath;
    if (config_.issuer.empty() ||
        !splitAbsoluteUrl(config_.issuer, origin, issuerPath))
    {
        finish(std::nullopt, "issuer URL is malformed");
        return;
    }
    // The issuer must be https, or http on localhost for development.
    // A plaintext (non-loopback) issuer would expose the discovery
    // document, tokens and keys to on-path attackers, so reject it
    // before any network traffic. This is checked before the fetch so
    // a misconfigured issuer fails fast.
    {
        const std::string issuerScheme = urlSchemeLower(config_.issuer);
        const std::string issuerHost = urlHostLower(config_.issuer);
        if (issuerScheme != "https" &&
            !(issuerScheme == "http" && isLocalhostHost(issuerHost)))
        {
            finish(std::nullopt,
                   "issuer must use https (http is only allowed on "
                   "localhost)");
            return;
        }
    }
    std::string discoveryUrl = origin;
    if (issuerPath != "/")
    {
        discoveryUrl.append(issuerPath);
    }
    discoveryUrl.append("/.well-known/openid-configuration");
    HttpClientPtr client = makeClient(discoveryUrl);
    if (!client)
    {
        finish(std::nullopt, "http client unavailable");
        return;
    }
    std::string requestError;
    auto req = makeEndpointRequest(discoveryUrl, Get, requestError);
    if (!req)
    {
        finish(std::nullopt, requestError);
        return;
    }
    req->addHeader("Accept", "application/json");
    const std::size_t maxBody = config_.maxResponseBodyBytes;
    const std::string expectedIssuer = config_.issuer;
    client->sendRequest(
        req,
        [finish, maxBody, expectedIssuer](
            ReqResult result, const HttpResponsePtr &resp) mutable {
            if (result != ReqResult::Ok || !resp)
            {
                finish(std::nullopt, "discovery request failed");
                return;
            }
            if (resp->statusCode() != k200OK)
            {
                finish(std::nullopt,
                       "discovery endpoint returned HTTP " +
                           std::to_string(
                               static_cast<int>(resp->statusCode())));
                return;
            }
            const std::string_view body = resp->getBody();
            if (body.size() > maxBody)
            {
                finish(std::nullopt, "discovery response is too large");
                return;
            }
            JsonValue document;
            std::string parseError;
            if (!JsonValue::tryParse(body, document, &parseError))
            {
                finish(std::nullopt, "discovery response is malformed");
                return;
            }
            auto discovery = parseOidcDiscovery(document);
            if (!discovery)
            {
                finish(std::nullopt, "discovery response is malformed");
                return;
            }
            std::string documentIssuer = discovery->issuer;
            std::string configuredIssuer = expectedIssuer;
            if (!documentIssuer.empty() && documentIssuer.back() == '/')
                documentIssuer.pop_back();
            if (!configuredIssuer.empty() && configuredIssuer.back() == '/')
                configuredIssuer.pop_back();
            if (documentIssuer != configuredIssuer)
            {
                finish(std::nullopt, "discovery issuer mismatch");
                return;
            }
            // Pin every absolute endpoint's scheme to the issuer's. A
            // compromised or downgraded issuer must not be able to
            // point jwks_uri / token_endpoint at a different scheme —
            // above all plaintext http for a TLS issuer — because key
            // and token traffic redirected to an attacker endpoint
            // yields forged id_tokens. Relative endpoints are left to
            // the per-use absolute-URL validation.
            const std::string issuerScheme = urlSchemeLower(expectedIssuer);
            const auto endpointSchemePinned =
                [&issuerScheme](const std::string &endpoint) {
                    if (endpoint.empty())
                        return true;  // optional endpoint absent
                    if (!isAbsoluteHttpUrl(endpoint))
                        return true;  // relative/malformed: judged later
                    return urlSchemeLower(endpoint) == issuerScheme;
                };
            if (!endpointSchemePinned(discovery->jwksUri) ||
                !endpointSchemePinned(discovery->tokenEndpoint) ||
                !endpointSchemePinned(discovery->authorizationEndpoint) ||
                !endpointSchemePinned(discovery->userinfoEndpoint) ||
                !endpointSchemePinned(discovery->revocationEndpoint) ||
                !endpointSchemePinned(discovery->introspectionEndpoint) ||
                !endpointSchemePinned(discovery->endSessionEndpoint))
            {
                finish(std::nullopt,
                       "discovery endpoint scheme does not match issuer "
                       "scheme");
                return;
            }
            finish(discovery, std::string());
        },
        config_.timeoutSeconds);
}

void OidcClient::withDiscovery(
    std::function<void(const OidcDiscovery &)> action,
    std::function<void(std::string)> onError)
{
    fetchDiscoveryAsync(
        false,
        [action = std::move(action), onError = std::move(onError)](
            std::optional<OidcDiscovery> discovery,
            std::string error) mutable {
            if (!discovery)
            {
                if (onError)
                    onError(error.empty() ? std::string("discovery unavailable")
                                          : std::move(error));
                return;
            }
            action(*discovery);
        });
}

void OidcClient::fetchJwksOnce(std::function<void(bool, std::string)> done)
{
    withDiscovery(
        [this, done](const OidcDiscovery &discovery) mutable {
            if (discovery.jwksUri.empty())
            {
                done(false, "discovery has no jwks_uri");
                return;
            }
            HttpClientPtr client = makeClient(discovery.jwksUri);
            if (!client)
            {
                done(false, "http client unavailable");
                return;
            }
            std::string requestError;
            auto req = makeEndpointRequest(discovery.jwksUri, Get,
                                           requestError);
            if (!req)
            {
                done(false, requestError);
                return;
            }
            req->addHeader("Accept", "application/json");
            const std::size_t maxBody = config_.maxResponseBodyBytes;
            const int64_t defaultTtl = config_.jwksDefaultTtlSeconds;
            auto cache = jwks_;
            client->sendRequest(
                req,
                [done, maxBody, defaultTtl, cache](
                    ReqResult result,
                    const HttpResponsePtr &resp) mutable {
                    if (result != ReqResult::Ok || !resp)
                    {
                        done(false, "jwks request failed");
                        return;
                    }
                    if (resp->statusCode() != k200OK)
                    {
                        done(false,
                             "jwks endpoint returned HTTP " +
                                 std::to_string(static_cast<int>(
                                     resp->statusCode())));
                        return;
                    }
                    const std::string_view body = resp->getBody();
                    if (body.size() > maxBody)
                    {
                        done(false, "jwks response is too large");
                        return;
                    }
                    JsonValue document;
                    std::string parseError;
                    if (!JsonValue::tryParse(body, document, &parseError))
                    {
                        done(false, "jwks response is malformed");
                        return;
                    }
                    int64_t ttl = defaultTtl;
                    if (const auto maxAge = parseCacheControlMaxAge(
                            resp->getHeader("Cache-Control")))
                        ttl = *maxAge;
                    std::string updateError;
                    if (!cache->updateFromJwksJson(document, ttl,
                                                   updateError))
                    {
                        done(false, updateError);
                        return;
                    }
                    done(true, std::string());
                },
                config_.timeoutSeconds);
        },
        [done](std::string error) mutable {
            done(false, std::move(error));
        });
}

void OidcClient::resolveKeyAsync(std::string_view kid,
                                 JwtAlgorithm algorithm,
                                 OidcKeyCallback callback)
{
    if (!callback)
        return;
    if (auto key = jwks_->resolve(kid, algorithm))
    {
        callback(key, std::string());
        return;
    }
    bool leader = false;
    {
        std::unique_lock<std::mutex> lock(keyWaitersMutex_);
        leader = jwks_->tryBeginRefetch();
        if (!leader)
        {
            std::size_t totalWaiters = 0;
            for (const auto &group : keyWaiters_)
                totalWaiters += group.callbacks.size();
            if (totalWaiters >= kMaxKeyWaiters)
            {
                lock.unlock();
                callback(std::nullopt,
                         std::string("jwks refetch rate limited"));
                return;
            }
            for (auto &group : keyWaiters_)
            {
                if (group.kid == kid && group.algorithm == algorithm)
                {
                    group.callbacks.push_back(std::move(callback));
                    return;
                }
            }
            KeyWaiterGroup group;
            group.kid = std::string(kid);
            group.algorithm = algorithm;
            group.callbacks.push_back(std::move(callback));
            keyWaiters_.push_back(std::move(group));
            return;
        }
    }
    const std::string kidText(kid);
    fetchJwksOnce(
        [this, kidText, algorithm,
         callback = std::move(callback)](bool ok,
                                          std::string error) mutable {
            std::vector<KeyWaiterGroup> waiters;
            {
                std::lock_guard<std::mutex> lock(keyWaitersMutex_);
                waiters = std::move(keyWaiters_);
                keyWaiters_.clear();
            }
            jwks_->endRefetch();
            auto answer = [this](const std::string &waiterKid,
                                 JwtAlgorithm waiterAlgorithm,
                                 const OidcKeyCallback &waiterCallback,
                                 bool fetchOk, const std::string &fetchError) {
                if (auto key = jwks_->resolve(waiterKid, waiterAlgorithm))
                {
                    waiterCallback(key, std::string());
                    return;
                }
                waiterCallback(std::nullopt,
                               fetchOk ? std::string("unknown kid")
                                       : fetchError);
            };
            for (auto &group : waiters)
            {
                for (auto &waiterCallback : group.callbacks)
                {
                    answer(group.kid, group.algorithm, waiterCallback, ok,
                           error);
                }
            }
            answer(kidText, algorithm, callback, ok, error);
        });
}

JwtKeyResolver OidcClient::keyResolver() const
{
    auto cache = jwks_;
    return [cache](std::string_view kid,
                   JwtAlgorithm algorithm) -> std::optional<JwtKey> {
        return cache->resolve(kid, algorithm);
    };
}

void OidcClient::postTokenForm(
    const std::string &endpoint,
    const std::vector<std::pair<std::string, std::string>> &fields,
    std::function<void(bool, JsonValue, std::string)> done) const
{
    if (!done)
        return;
    HttpClientPtr client = makeClient(endpoint);
    if (!client)
    {
        done(false, JsonValue(), "http client unavailable");
        return;
    }
    std::string requestError;
    auto req = makeEndpointRequest(endpoint, Post, requestError);
    if (!req)
    {
        done(false, JsonValue(), requestError);
        return;
    }
    req->setContentTypeString("application/x-www-form-urlencoded");
    req->addHeader("Accept", "application/json");
    if (!config_.clientSecret.empty())
        req->addHeader("Authorization",
                       basicAuthValue(config_.clientId,
                                      config_.clientSecret));
    req->setBody(formEncode(fields));
    const std::size_t maxBody = config_.maxResponseBodyBytes;
    client->sendRequest(
        req,
        [done, maxBody](ReqResult result,
                        const HttpResponsePtr &resp) mutable {
            if (result != ReqResult::Ok || !resp)
            {
                done(false, JsonValue(),
                     "token endpoint request failed");
                return;
            }
            const std::string_view body = resp->getBody();
            if (body.size() > maxBody)
            {
                done(false, JsonValue(),
                     "token endpoint response is too large");
                return;
            }
            JsonValue document;
            std::string parseError;
            const bool parsed =
                JsonValue::tryParse(body, document, &parseError);
            if (resp->statusCode() != k200OK)
            {
                std::string errorText;
                if (parsed)
                {
                    errorText = stringMember(document, "error");
                    const std::string description =
                        stringMember(document, "error_description");
                    if (!errorText.empty() && !description.empty())
                    {
                        errorText.append(": ");
                        errorText.append(description);
                    }
                }
                if (errorText.empty())
                {
                    errorText = "token endpoint returned HTTP " +
                                std::to_string(
                                    static_cast<int>(resp->statusCode()));
                }
                if (errorText.size() > 512)
                    errorText.resize(512);
                done(false, parsed ? document : JsonValue(), errorText);
                return;
            }
            if (!parsed)
            {
                done(false, JsonValue(),
                     "token endpoint response is malformed");
                return;
            }
            done(true, document, std::string());
        },
        config_.timeoutSeconds);
}

void OidcClient::exchangeCodeAsync(std::string code,
                                   std::string codeVerifier,
                                   OidcTokenCallback callback)
{
    if (!callback)
        return;
    withDiscovery(
        [this, code = std::move(code),
         codeVerifier = std::move(codeVerifier),
         callback](const OidcDiscovery &discovery) mutable {
            TokenResponse failed;
            if (discovery.tokenEndpoint.empty())
            {
                failed.error = "discovery has no token_endpoint";
                callback(failed);
                return;
            }
            std::vector<std::pair<std::string, std::string>> fields;
            fields.emplace_back("grant_type", "authorization_code");
            fields.emplace_back("code", code);
            if (!config_.redirectUri.empty())
                fields.emplace_back("redirect_uri", config_.redirectUri);
            if (!codeVerifier.empty())
                fields.emplace_back("code_verifier", codeVerifier);
            if (config_.clientSecret.empty() && !config_.clientId.empty())
                fields.emplace_back("client_id", config_.clientId);
            postTokenForm(
                discovery.tokenEndpoint, fields,
                [callback](bool ok, JsonValue document,
                           std::string error) mutable {
                    if (!ok)
                    {
                        TokenResponse failure;
                        failure.error = error;
                        if (document.isObject())
                            failure.raw = document;
                        callback(failure);
                        return;
                    }
                    callback(parseTokenResponse(document));
                });
        },
        [callback](std::string error) mutable {
            TokenResponse failed;
            failed.error = std::move(error);
            callback(failed);
        });
}

void OidcClient::refreshAsync(std::string refreshToken,
                              OidcTokenCallback callback)
{
    if (!callback)
        return;
    withDiscovery(
        [this, refreshToken = std::move(refreshToken),
         callback](const OidcDiscovery &discovery) mutable {
            TokenResponse failed;
            if (discovery.tokenEndpoint.empty())
            {
                failed.error = "discovery has no token_endpoint";
                callback(failed);
                return;
            }
            std::vector<std::pair<std::string, std::string>> fields;
            fields.emplace_back("grant_type", "refresh_token");
            fields.emplace_back("refresh_token", refreshToken);
            if (config_.clientSecret.empty() && !config_.clientId.empty())
                fields.emplace_back("client_id", config_.clientId);
            postTokenForm(
                discovery.tokenEndpoint, fields,
                [callback](bool ok, JsonValue document,
                           std::string error) mutable {
                    if (!ok)
                    {
                        TokenResponse failure;
                        failure.error = error;
                        if (document.isObject())
                            failure.raw = document;
                        callback(failure);
                        return;
                    }
                    callback(parseTokenResponse(document));
                });
        },
        [callback](std::string error) mutable {
            TokenResponse failed;
            failed.error = std::move(error);
            callback(failed);
        });
}

void OidcClient::introspectAsync(std::string token,
                                 std::string tokenTypeHint,
                                 OidcIntrospectionCallback callback)
{
    if (!callback)
        return;
    withDiscovery(
        [this, token = std::move(token),
         tokenTypeHint = std::move(tokenTypeHint),
         callback](const OidcDiscovery &discovery) mutable {
            TokenIntrospection failed;
            if (discovery.introspectionEndpoint.empty())
            {
                failed.error = "discovery has no introspection_endpoint";
                callback(failed);
                return;
            }
            std::vector<std::pair<std::string, std::string>> fields;
            fields.emplace_back("token", token);
            if (!tokenTypeHint.empty())
                fields.emplace_back("token_type_hint", tokenTypeHint);
            if (config_.clientSecret.empty() && !config_.clientId.empty())
                fields.emplace_back("client_id", config_.clientId);
            postTokenForm(
                discovery.introspectionEndpoint, fields,
                [callback](bool ok, JsonValue document,
                           std::string error) mutable {
                    if (!ok)
                    {
                        TokenIntrospection failure;
                        failure.error = error;
                        callback(failure);
                        return;
                    }
                    callback(parseTokenIntrospection(document));
                });
        },
        [callback](std::string error) mutable {
            TokenIntrospection failed;
            failed.error = std::move(error);
            callback(failed);
        });
}

void OidcClient::validateIdTokenAsync(std::string idToken,
                                      std::string expectedNonce,
                                      OidcIdTokenCallback callback)
{
    if (!callback)
        return;
    const auto header = readUnverifiedHeader(idToken);
    if (!header)
    {
        callback(failedVerify("token header is malformed"));
        return;
    }
    withDiscovery(
        [this, idToken = std::move(idToken),
         expectedNonce = std::move(expectedNonce), callback,
         header = *header](const OidcDiscovery &discoveryRef) mutable {
            const OidcDiscovery discovery = discoveryRef;
            const std::set<JwtAlgorithm> allowed =
                allowedIdTokenAlgorithms(discovery);
            if (allowed.find(header.algorithm) == allowed.end())
            {
                callback(failedVerify("algorithm not allowed"));
                return;
            }
            JwtExpected expected;
            expected.issuer = discovery.issuer;
            expected.audience = config_.clientId;
            expected.allowedAlgorithms = allowed;
            expected.requireExpiration = true;
            resolveKeyAsync(
                header.kid, header.algorithm,
                [idToken = std::move(idToken),
                 expectedNonce = std::move(expectedNonce), callback,
                 discovery, expected](std::optional<JwtKey> key,
                                      std::string error) mutable {
                    if (!key)
                    {
                        callback(failedVerify(
                            error.empty() ? std::string("unknown kid")
                                          : std::move(error)));
                        return;
                    }
                    callback(validateIdToken(idToken,
                                             discovery,
                                             resolverForSingleKey(*key),
                                             expected,
                                             expectedNonce));
                });
        },
        [callback](std::string error) mutable {
            callback(failedVerify(error.empty()
                                      ? std::string("discovery unavailable")
                                      : std::move(error)));
        });
}

}
}
