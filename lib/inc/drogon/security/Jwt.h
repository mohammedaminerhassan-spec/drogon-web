#pragma once

#include <drogon/JsonValue.h>
#include <drogon/exports.h>
#include <cstdint>
#include <functional>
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

// Key material for one JWT algorithm. Exactly one representation is
// populated: secret for HS256, pem for the PEM factories and der for
// the DER factories. The algorithm tag is authoritative: a key never
// changes algorithm at verification time, which prevents the classic
// confusion attack where a public RSA key is reused as an HMAC secret.
struct DROGON_EXPORT JwtKey
{
    JwtAlgorithm algorithm{JwtAlgorithm::HS256};
    std::string secret;
    std::string pem;
    std::string der;
    bool isPrivate{false};
    bool isSymmetric{false};

    // HS256 with a raw shared secret. Use at least 32 random bytes;
    // encode and verification reject an empty secret.
    static JwtKey symmetricSecret(std::string_view secret);
    static JwtKey fromPemPrivate(JwtAlgorithm algorithm,
                                 std::string_view pem);
    static JwtKey fromPemPublic(JwtAlgorithm algorithm,
                                std::string_view pem);
    // DER SubjectPublicKeyInfo for fromDerPublic and PKCS#8 for
    // fromDerPrivate, as produced by i2d_PUBKEY and i2d_PrivateKey.
    static JwtKey fromDerPublic(JwtAlgorithm algorithm, std::string_view der);
    static JwtKey fromDerPrivate(JwtAlgorithm algorithm,
                                 std::string_view der);

    bool empty() const noexcept
    {
        return secret.empty() && pem.empty() && der.empty();
    }
};

struct JwtExpected
{
    std::string issuer;
    std::string audience;
    std::set<JwtAlgorithm> allowedAlgorithms{
        JwtAlgorithm::HS256, JwtAlgorithm::ES256, JwtAlgorithm::RS256,
        JwtAlgorithm::EdDSA};
    // Accepted clock difference for exp, nbf and iat. The value is
    // clamped to [0, 86400] during verification; a negative value is
    // treated as zero rather than rejected.
    int64_t clockSkewSeconds{60};
    bool requireExpiration{true};
    // Test and replay-clock override. When empty, the system clock is
    // used. Production callers should leave this empty.
    std::optional<int64_t> nowUnixSeconds;
};

using JwtKeyResolver =
    std::function<std::optional<JwtKey>(std::string_view kid,
                                         JwtAlgorithm algorithm)>;

// Resolver that always returns the same key, ignoring kid. The key is
// captured by value so rotation cannot mutate it behind the caller.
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

// RFC 7519 claims must be a JSON object. The header is built by this
// function with alg, typ and, when kid is not empty, kid. No claim is
// added or rewritten. Failures are reported in the result instead of
// thrown, matching the error-code style of verifyPassword.
DROGON_EXPORT JwtEncodeResult encode(const JsonValue &claims,
                                     const JwtKey &key,
                                     std::string_view kid = {});
DROGON_EXPORT JwtEncodeResult encode(const JsonValue::Object &claims,
                                     const JwtKey &key,
                                     std::string_view kid = {});

// Strict base64url without padding: padding, standard-alphabet
// characters, whitespace and non-canonical trailing bits are rejected.
DROGON_EXPORT std::optional<std::string> base64UrlDecodeStrict(
    std::string_view input) noexcept;
DROGON_EXPORT std::string base64UrlEncode(std::string_view data);

// Verifies structure, algorithm allow-list, signature (through OpenSSL
// EVP), and the exp, nbf, iat, iss and aud claims. The resolver is
// consulted with the parsed kid and alg before any claim is trusted.
// This function does not throw.
DROGON_EXPORT JwtVerifyResult decodeAndVerify(
    std::string_view token,
    const JwtKeyResolver &resolver,
    const JwtExpected &expected = {}) noexcept;
DROGON_EXPORT JwtVerifyResult decodeAndVerify(
    std::string_view token,
    const JwtKey &key,
    const JwtExpected &expected = {}) noexcept;

// Role extraction for RBAC filters. Reads the named claim as either an
// array of strings or a single string. Missing or mistyped claims yield
// an empty list.
DROGON_EXPORT std::vector<std::string> jwtRoles(
    const JsonValue &claims,
    std::string_view claimName = "roles");
DROGON_EXPORT bool hasAnyRole(const JsonValue &claims,
                              const std::set<std::string> &requiredRoles,
                              std::string_view claimName = "roles");

// JWK and JWKS support for public keys. keyFromJwk accepts RSA (n, e),
// EC P-256 (x, y) and OKP Ed25519 (x) public JWKs, plus oct keys for
// HS256. Private JWK parameters are not accepted; JWKS documents are
// public by design. Conversion uses EVP_PKEY_fromdata and the result
// is stored as DER SubjectPublicKeyInfo inside a JwtKey.
DROGON_EXPORT std::optional<JwtKey> keyFromJwk(const JsonValue &jwk);
DROGON_EXPORT JwtKeyResolver keyResolverFromJwks(const JsonValue &jwks);
DROGON_EXPORT std::optional<JwtKey> keyFromJwks(const JsonValue &jwks,
                                                std::string_view kid,
                                                JwtAlgorithm algorithm);

}
}
