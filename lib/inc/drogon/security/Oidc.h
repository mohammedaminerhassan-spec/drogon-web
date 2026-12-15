#pragma once

#include <drogon/HttpClient.h>
#include <drogon/JsonValue.h>
#include <drogon/exports.h>
#include <drogon/security/Jwt.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace drogon
{
namespace security
{

struct DROGON_EXPORT OidcDiscovery
{
    std::string issuer;
    std::string jwksUri;
    std::string authorizationEndpoint;
    std::string tokenEndpoint;
    std::string userinfoEndpoint;
    std::string revocationEndpoint;
    std::string introspectionEndpoint;
    std::string endSessionEndpoint;
    std::vector<std::string> idTokenSigningAlgValues;
    std::vector<std::string> tokenEndpointAuthMethods;
};
DROGON_EXPORT std::optional<OidcDiscovery> parseOidcDiscovery(
    const JsonValue &document) noexcept;
struct PkcePair
{
    std::string verifier;
    std::string codeChallenge;
};

DROGON_EXPORT std::optional<PkcePair> generatePkce() noexcept;
DROGON_EXPORT std::optional<std::string> generateOidcTokenValue() noexcept;

struct AuthorizationRequestParams
{
    std::string clientId;
    std::string redirectUri;
    std::string scope{"openid"};
    std::string state;
    std::string nonce;
    std::string responseType{"code"};
    PkcePair pkce;
    bool pkceEnabled{true};
    std::vector<std::pair<std::string, std::string>> extraParams;
};
DROGON_EXPORT std::optional<std::string> buildAuthorizationUrl(
    const OidcDiscovery &discovery,
    const AuthorizationRequestParams &params) noexcept;

struct TokenResponse
{
    bool ok{false};
    std::string accessToken;
    std::string idToken;
    std::string refreshToken;
    std::string tokenType;
    std::string scope;
    int64_t expiresIn{0};
    std::string error;
    JsonValue raw;
    explicit operator bool() const noexcept
    {
        return ok;
    }
};
DROGON_EXPORT TokenResponse parseTokenResponse(
    const JsonValue &document) noexcept;

struct TokenIntrospection
{
    bool ok{false};
    bool active{false};
    std::string error;
    JsonValue claims;
    explicit operator bool() const noexcept
    {
        return ok;
    }
};

DROGON_EXPORT TokenIntrospection parseTokenIntrospection(
    const JsonValue &document) noexcept;
DROGON_EXPORT std::set<JwtAlgorithm> allowedIdTokenAlgorithms(
    const OidcDiscovery &discovery) noexcept;
DROGON_EXPORT JwtVerifyResult validateIdToken(
    std::string_view idToken,
    const OidcDiscovery &discovery,
    const JwtKeyResolver &resolver,
    const JwtExpected &expected,
    std::string_view expectedNonce) noexcept;
class DROGON_EXPORT JwksCache
{
  public:
    explicit JwksCache(std::size_t maxKeys = 128,
                       int64_t minRefetchIntervalSeconds = 20) noexcept;
    JwksCache(const JwksCache &) = delete;
    JwksCache &operator=(const JwksCache &) = delete;

    std::optional<JwtKey> resolve(std::string_view kid,
                                  JwtAlgorithm algorithm) const;
    bool updateFromJwksJson(const JsonValue &jwks,
                            int64_t ttlSeconds,
                            std::string &errorOut);
    bool isFresh() const noexcept;
    bool tryBeginRefetch() noexcept;
    void endRefetch() noexcept;
    std::size_t size() const noexcept;

  private:
    // Immutable snapshot published atomically: readers load the
    // pointer and scan without holding mutex_. The mutex guards only
    // the refetch coalescing flags (and the C++17 fallback state).
    struct JwksState
    {
        std::vector<std::pair<std::string, JwtKey>> entries;
        std::chrono::steady_clock::time_point expiresAt{};
        bool hasExpiry{false};
    };
    std::shared_ptr<const JwksState> loadState() const;
    void storeState(std::shared_ptr<const JwksState> state);
    mutable std::mutex mutex_;
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    std::atomic<std::shared_ptr<const JwksState>> state_{
        std::make_shared<const JwksState>()};
#else
    std::shared_ptr<const JwksState> state_{
        std::make_shared<const JwksState>()};
#endif
    std::chrono::steady_clock::time_point lastRefetchAt_{};
    bool hasRefetched_{false};
    bool refetchInFlight_{false};
    std::size_t maxKeys_{128};
    int64_t minRefetchIntervalSeconds_{20};
};

using OidcHttpClientFactory =
    std::function<HttpClientPtr(const std::string &absoluteUrl)>;

struct OidcClientConfig
{
    std::string issuer;
    std::string clientId;
    std::string clientSecret;
    std::string redirectUri;
    double timeoutSeconds{10.0};
    int64_t discoveryTtlSeconds{3600};
    int64_t jwksDefaultTtlSeconds{300};
    int64_t jwksMinRefetchIntervalSeconds{20};
    std::size_t maxResponseBodyBytes{1024 * 1024};
    std::size_t maxJwksKeys{128};
    OidcHttpClientFactory httpClientFactory;
};

using OidcDiscoveryCallback =
    std::function<void(std::optional<OidcDiscovery>, std::string)>;
using OidcTokenCallback = std::function<void(TokenResponse)>;
using OidcIntrospectionCallback = std::function<void(TokenIntrospection)>;
using OidcIdTokenCallback = std::function<void(JwtVerifyResult)>;
using OidcKeyCallback =
    std::function<void(std::optional<JwtKey>, std::string)>;
class DROGON_EXPORT OidcClient
{
  public:
    explicit OidcClient(OidcClientConfig config);
    OidcClient(const OidcClient &) = delete;
    OidcClient &operator=(const OidcClient &) = delete;

    const OidcClientConfig &config() const noexcept
    {
        return config_;
    }

    void fetchDiscoveryAsync(bool forceRefresh,
                             OidcDiscoveryCallback callback);
    std::optional<OidcDiscovery> cachedDiscovery() const noexcept;
    void resolveKeyAsync(std::string_view kid,
                         JwtAlgorithm algorithm,
                         OidcKeyCallback callback);
    JwtKeyResolver keyResolver() const;

    void exchangeCodeAsync(std::string code,
                           std::string codeVerifier,
                           OidcTokenCallback callback);
    void refreshAsync(std::string refreshToken,
                      OidcTokenCallback callback);
    void introspectAsync(std::string token,
                         std::string tokenTypeHint,
                         OidcIntrospectionCallback callback);
    void validateIdTokenAsync(std::string idToken,
                              std::string expectedNonce,
                              OidcIdTokenCallback callback);

  private:
    HttpClientPtr makeClient(const std::string &absoluteUrl) const;
    void withDiscovery(std::function<void(const OidcDiscovery &)> action,
                       std::function<void(std::string)> onError);
    void fetchJwksOnce(
        std::function<void(bool, std::string)> done);
    void postTokenForm(
        const std::string &endpoint,
        const std::vector<std::pair<std::string, std::string>> &fields,
        std::function<void(bool, JsonValue, std::string)> done) const;

    OidcClientConfig config_;
    std::shared_ptr<JwksCache> jwks_;
    // Immutable discovery snapshot published atomically together
    // with its expiry. discoveryMutex_ guards only the fetch
    // coalescing state (in-flight flag, waiters, retry cooldown) and
    // the C++17 fallback state. loadDiscoveryState() is lock-free on
    // the atomic path; loadDiscoveryStateLocked() assumes the caller
    // already holds discoveryMutex_.
    struct DiscoveryState
    {
        OidcDiscovery discovery;
        std::chrono::steady_clock::time_point expiresAt{};
    };
    std::shared_ptr<const DiscoveryState> loadDiscoveryState() const;
    std::shared_ptr<const DiscoveryState> loadDiscoveryStateLocked() const;
    void storeDiscoveryStateLocked(
        std::shared_ptr<const DiscoveryState> state);
    mutable std::mutex discoveryMutex_;
#if defined(__cpp_lib_atomic_shared_ptr) && \
    __cpp_lib_atomic_shared_ptr >= 201711L
    std::atomic<std::shared_ptr<const DiscoveryState>> discoveryState_{
        nullptr};
#else
    std::shared_ptr<const DiscoveryState> discoveryState_{nullptr};
#endif
    bool discoveryInFlight_{false};
    bool hasDiscoveryAttempt_{false};
    std::chrono::steady_clock::time_point lastDiscoveryAttemptAt_{};
    std::vector<OidcDiscoveryCallback> discoveryWaiters_;
    mutable std::mutex keyWaitersMutex_;
    // Waiters coalesced by (kid, algorithm): concurrent misses for the
    // same key share one group entry. Total queued callbacks across
    // all groups are capped (see OidcClient::resolveKeyAsync);
    // excess callers fail fast.
    struct KeyWaiterGroup
    {
        std::string kid;
        JwtAlgorithm algorithm{JwtAlgorithm::RS256};
        std::vector<OidcKeyCallback> callbacks;
    };
    std::vector<KeyWaiterGroup> keyWaiters_;
};

}
}
