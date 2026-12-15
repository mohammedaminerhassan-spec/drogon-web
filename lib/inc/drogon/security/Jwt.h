#pragma once

#include <drogon/JsonValue.h>
#include <drogon/exports.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
namespace security
{

enum class JwtAlgorithm
{
    HS256,
    ES256,
    RS256,
    EdDSA
};

DROGON_EXPORT std::string_view toString(JwtAlgorithm algorithm) noexcept;
DROGON_EXPORT std::optional<JwtAlgorithm> jwtAlgorithmFromString(
    std::string_view name) noexcept;
struct DROGON_EXPORT JwtKey
{
    JwtAlgorithm algorithm{JwtAlgorithm::HS256};
    std::string secret;
    std::string pem;
    std::string der;
    bool isPrivate{false};
    bool isSymmetric{false};
    static JwtKey symmetricSecret(std::string_view secret);
    static JwtKey fromPemPrivate(JwtAlgorithm algorithm,
                                 std::string_view pem);
    static JwtKey fromPemPublic(JwtAlgorithm algorithm,
                                std::string_view pem);
    static JwtKey fromDerPublic(JwtAlgorithm algorithm, std::string_view der);
    static JwtKey fromDerPrivate(JwtAlgorithm algorithm,
                                 std::string_view der);

    bool empty() const noexcept
    {
        return secret.empty() && pem.empty() && der.empty();
    }

    // Parsed EVP_PKEY caches (public parse / private parse), filled
    // lazily on first use under evpCacheMutex_. Copies of a JwtKey
    // share the same slots and mutex, so resolvers returning JwtKey
    // by value still parse each distinct key object only once and
    // steady-state verifies skip the PEM/DER fingerprint hash. The
    // slots hold shared_ptr<void> (EVP_PKEY with its deleter
    // attached in Jwt.cc) to keep OpenSSL types out of this header.
    // Slots are validated against a fingerprint of the current
    // material on every use (see loadEvpKeyForKey in Jwt.cc), so
    // mutating material through a copy can never hit a stale parse;
    // invalidateJwtKeyEvpCache() / wipeJwtKeyMaterial() remain the
    // explicit invalidation paths.
    mutable std::shared_ptr<void> cachedEvpPublic_;
    mutable std::shared_ptr<void> cachedEvpPrivate_;
    mutable std::string cachedEvpPublicFingerprint_;
    mutable std::string cachedEvpPrivateFingerprint_;
    mutable std::shared_ptr<std::mutex> evpCacheMutex_{
        std::make_shared<std::mutex>()};
};

// Parsed EVP_PKEY objects are cached across encode and decode calls
// at two levels. Each JwtKey object carries its own lazy slot (see
// JwtKey::cachedEvpPublic_), filled once via the process-wide
// content cache, which is keyed by a SHA-256 fingerprint of the
// exact key material so rotating to different material can never
// produce a stale hit there. These functions make invalidation
// explicit for operators that rotate or revoke a key and want the
// parsed material released promptly rather than at cache eviction.
// invalidateJwtKeyEvpCache drops the per-key slots of the supplied
// object and the global entries parsed from its material (both
// public and private parses). clearJwtEvpKeyCache drops only the
// global entries; per-key slots on live JwtKey objects are released
// by invalidateJwtKeyEvpCache/wipeJwtKeyMaterial. Both are safe to
// call concurrently with encode and decode, and neither affects the
// algorithm or minimum key size checks applied to cached keys.
DROGON_EXPORT void invalidateJwtKeyEvpCache(const JwtKey &key) noexcept;
DROGON_EXPORT void clearJwtEvpKeyCache() noexcept;

// Zeroes the secret, pem, and der material of a key in place and
// then clears the strings, and drops any cached EVP parses of that
// material first. The key is left empty and unusable for signing or
// verification. This is for discarding a key object the caller
// exclusively owns, for example when a configuration reload retires
// a credential. It must not be called on a JwtKey that other threads
// may still be reading, for example a key still reachable from a
// live resolver. Retained capacities are zeroed, not released.
DROGON_EXPORT void wipeJwtKeyMaterial(JwtKey &key) noexcept;

struct JwtExpected
{
    std::string issuer;
    std::string audience;
    std::set<JwtAlgorithm> allowedAlgorithms{
        JwtAlgorithm::HS256, JwtAlgorithm::ES256, JwtAlgorithm::RS256,
        JwtAlgorithm::EdDSA};
    int64_t clockSkewSeconds{60};
    bool requireExpiration{true};
    std::optional<int64_t> nowUnixSeconds;
};

using JwtKeyResolver =
    std::function<std::optional<JwtKey>(std::string_view kid,
                                         JwtAlgorithm algorithm)>;
inline JwtKeyResolver resolverForSingleKey(const JwtKey &key)
{
    return [key](std::string_view, JwtAlgorithm algorithm)
           -> std::optional<JwtKey> {
        if (key.algorithm != algorithm)
            return std::nullopt;
        return key;
    };
}

struct JwtVerifyResult
{
    bool ok{false};
    JsonValue claims;
    JsonValue header;
    std::string error;
    explicit operator bool() const noexcept
    {
        return ok;
    }
};

struct JwtEncodeResult
{
    bool ok{false};
    std::string token;
    std::string error;
    explicit operator bool() const noexcept
    {
        return ok;
    }
};
DROGON_EXPORT JwtEncodeResult encode(const JsonValue &claims,
                                     const JwtKey &key,
                                     std::string_view kid = {});
DROGON_EXPORT JwtEncodeResult encode(const JsonValue::Object &claims,
                                     const JwtKey &key,
                                     std::string_view kid = {});
DROGON_EXPORT std::optional<std::string> base64UrlDecodeStrict(
    std::string_view input) noexcept;
DROGON_EXPORT std::string base64UrlEncode(std::string_view data);
DROGON_EXPORT JwtVerifyResult decodeAndVerify(
    std::string_view token,
    const JwtKeyResolver &resolver,
    const JwtExpected &expected = {}) noexcept;
DROGON_EXPORT JwtVerifyResult decodeAndVerify(
    std::string_view token,
    const JwtKey &key,
    const JwtExpected &expected = {}) noexcept;
DROGON_EXPORT std::vector<std::string> jwtRoles(
    const JsonValue &claims,
    std::string_view claimName = "roles");
DROGON_EXPORT bool hasAnyRole(const JsonValue &claims,
                              const std::set<std::string> &requiredRoles,
                              std::string_view claimName = "roles");
DROGON_EXPORT std::optional<JwtKey> keyFromJwk(const JsonValue &jwk);
DROGON_EXPORT JwtKeyResolver keyResolverFromJwks(const JsonValue &jwks);
DROGON_EXPORT std::optional<JwtKey> keyFromJwks(const JsonValue &jwks,
                                                std::string_view kid,
                                                JwtAlgorithm algorithm);

}
}
