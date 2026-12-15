#include <drogon/security/Crypto.h>
#include <drogon/security/Jwt.h>
#include <drogon/security/SecureString.h>
#include <drogon/utils/Utilities.h>
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#if OPENSSL_VERSION_MAJOR >= 3
#include <openssl/params.h>
#endif
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace drogon
{
namespace security
{
namespace
{

constexpr std::size_t kMaxTokenLength = 16384;
constexpr std::size_t kMaxKeyMaterialLength = 1024 * 1024;
constexpr std::size_t kMaxJwkComponentLength = 2048;
constexpr int64_t kMaxClockSkewSeconds = 300;
constexpr std::size_t kMinHmacSecretBytes = 32;
struct EvpPkeyDeleter
{
    void operator()(EVP_PKEY *p) const noexcept
    {
        EVP_PKEY_free(p);
    }
};
struct EvpMdCtxDeleter
{
    void operator()(EVP_MD_CTX *p) const noexcept
    {
        EVP_MD_CTX_free(p);
    }
};
struct EvpPkeyCtxDeleter
{
    void operator()(EVP_PKEY_CTX *p) const noexcept
    {
        EVP_PKEY_CTX_free(p);
    }
};
struct BioDeleter
{
    void operator()(BIO *p) const noexcept
    {
        BIO_free(p);
    }
};
struct BnDeleter
{
    void operator()(BIGNUM *p) const noexcept
    {
        BN_free(p);
    }
};
struct EcdsaSigDeleter
{
    void operator()(ECDSA_SIG *p) const noexcept
    {
        ECDSA_SIG_free(p);
    }
};
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using EvpMdCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;
using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter>;
using BioPtr = std::unique_ptr<BIO, BioDeleter>;
using BnPtr = std::unique_ptr<BIGNUM, BnDeleter>;
using EcdsaSigPtr = std::unique_ptr<ECDSA_SIG, EcdsaSigDeleter>;

bool startsWithIgnoreCase(std::string_view value, std::string_view prefix)
{
    if (value.size() < prefix.size())
        return false;
    for (std::size_t i = 0; i < prefix.size(); ++i)
    {
        char a = value[i];
        char b = prefix[i];
        if (a >= 'A' && a <= 'Z')
            a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = static_cast<char>(b - 'A' + 'a');
        if (a != b)
            return false;
    }
    return true;
}

bool equalsIgnoreCase(std::string_view lhs, std::string_view rhs)
{
    return lhs.size() == rhs.size() && startsWithIgnoreCase(lhs, rhs);
}

bool endsWithIgnoreCase(std::string_view value, std::string_view suffix)
{
    if (value.size() < suffix.size())
        return false;
    return startsWithIgnoreCase(value.substr(value.size() - suffix.size()),
                                suffix);
}
EvpPkeyPtr loadEvpKey(const JwtKey &key, bool wantPrivate)
{
    if (!key.pem.empty())
    {
        if (key.pem.size() > kMaxKeyMaterialLength)
            return nullptr;
        auto loadFromPem = [&key](bool priv) -> EvpPkeyPtr {
            BioPtr bio(BIO_new_mem_buf(key.pem.data(),
                                       static_cast<int>(key.pem.size())));
            if (!bio)
                return nullptr;
            EVP_PKEY *raw = priv ? PEM_read_bio_PrivateKey(bio.get(),
                                                           nullptr,
                                                           nullptr,
                                                           nullptr)
                                 : PEM_read_bio_PUBKEY(bio.get(),
                                                       nullptr,
                                                       nullptr,
                                                       nullptr);
            ERR_clear_error();
            return EvpPkeyPtr(raw);
        };
        EvpPkeyPtr loaded = loadFromPem(wantPrivate);
        if (!loaded && !wantPrivate)
            loaded = loadFromPem(true);
        return loaded;
    }
    if (!key.der.empty())
    {
        if (key.der.size() > kMaxKeyMaterialLength)
            return nullptr;
        auto loadFromDer = [&key](bool priv) -> EvpPkeyPtr {
            const unsigned char *p =
                reinterpret_cast<const unsigned char *>(key.der.data());
            const unsigned char *begin = p;
            EVP_PKEY *raw = nullptr;
            if (priv)
            {
                raw = d2i_PrivateKey(0,
                                     &raw,
                                     &p,
                                     static_cast<long>(key.der.size()));
            }
            else
            {
                raw = d2i_PUBKEY(&raw,
                                 &p,
                                 static_cast<long>(key.der.size()));
            }
            if (raw == nullptr ||
                p != begin + static_cast<long>(key.der.size()))
            {
                if (raw != nullptr)
                    EVP_PKEY_free(raw);
                ERR_clear_error();
                return nullptr;
            }
            return EvpPkeyPtr(raw);
        };
        EvpPkeyPtr loaded = loadFromDer(wantPrivate);
        if (!loaded && !wantPrivate)
            loaded = loadFromDer(true);
        return loaded;
    }
    return nullptr;
}

// Content-addressed cache of parsed EVP_PKEY objects. The cache key
// is a SHA-256 fingerprint of a domain separator, the parse mode,
// and the exact pem and der bytes, with length prefixes so field
// boundaries cannot collide. Material that changes therefore maps
// to a different entry and can never hit a stale parse, while
// unchanged material is parsed once and shared. Callers still run
// evpKeyMatchesAlgorithm on every use, so caching a key does not
// weaken the type, curve, or RSA minimum size checks. The cache is
// bounded: inserting past the limit clears it, and in-flight users
// keep their own shared reference alive.
using EvpPkeySharedPtr = std::shared_ptr<EVP_PKEY>;
constexpr std::size_t kMaxCachedEvpKeys = 128;

std::mutex &evpKeyCacheMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, EvpPkeySharedPtr> &evpKeyCache()
{
    static std::unordered_map<std::string, EvpPkeySharedPtr> cache;
    return cache;
}

std::optional<std::string> evpKeyCacheKey(const JwtKey &key,
                                          bool wantPrivate)
{
    if (key.pem.empty() && key.der.empty())
        return std::nullopt;
    if (key.pem.size() > kMaxKeyMaterialLength ||
        key.der.size() > kMaxKeyMaterialLength)
        return std::nullopt;
    EvpMdCtxPtr ctx(EVP_MD_CTX_new());
    if (!ctx)
        return std::nullopt;
    if (EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1)
        return std::nullopt;
    auto updateBytes = [&ctx](const void *data, std::size_t size) {
        return size == 0 || EVP_DigestUpdate(ctx.get(), data, size) == 1;
    };
    auto updateLength = [&updateBytes](uint64_t value) {
        unsigned char bytes[8] = {};
        for (int shift = 56; shift >= 0; shift -= 8)
        {
            bytes[(56 - shift) / 8] =
                static_cast<unsigned char>((value >> shift) & 0xff);
        }
        return updateBytes(bytes, sizeof(bytes));
    };
    static constexpr char kCacheDomain[] = "drogon-jwt-evp-cache-v1";
    const unsigned char privateFlag = wantPrivate ? 1 : 0;
    unsigned char digest[EVP_MAX_MD_SIZE] = {};
    unsigned int digestLength = 0;
    if (!updateBytes(kCacheDomain, sizeof(kCacheDomain) - 1) ||
        !updateBytes(&privateFlag, sizeof(privateFlag)) ||
        !updateLength(static_cast<uint64_t>(key.pem.size())) ||
        !updateBytes(key.pem.data(), key.pem.size()) ||
        !updateLength(static_cast<uint64_t>(key.der.size())) ||
        !updateBytes(key.der.data(), key.der.size()) ||
        EVP_DigestFinal_ex(ctx.get(), digest, &digestLength) != 1 ||
        digestLength != 32)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    return std::string(reinterpret_cast<const char *>(digest),
                       digestLength);
}

EvpPkeySharedPtr loadEvpKeyCached(const JwtKey &key, bool wantPrivate)
{
    const std::optional<std::string> cacheKey =
        evpKeyCacheKey(key, wantPrivate);
    if (!cacheKey)
        return nullptr;
    {
        std::lock_guard<std::mutex> lock(evpKeyCacheMutex());
        const auto found = evpKeyCache().find(*cacheKey);
        if (found != evpKeyCache().end())
            return found->second;
    }
    EvpPkeyPtr parsed = loadEvpKey(key, wantPrivate);
    if (!parsed)
        return nullptr;
    EvpPkeySharedPtr shared(parsed.release(), EvpPkeyDeleter{});
    std::lock_guard<std::mutex> lock(evpKeyCacheMutex());
    auto &cache = evpKeyCache();
    if (cache.size() >= kMaxCachedEvpKeys)
        cache.clear();
    cache.emplace(*cacheKey, shared);
    return shared;
}

// Per-key slot in front of the global content cache. The slot is
// filled (once, under the key's own mutex) through
// loadEvpKeyCached, so the SHA-256 fingerprint over the key
// material is computed only for the first use of each distinct
// JwtKey object; steady-state calls return the slot directly.
// Lock ordering is per-key mutex before the global cache mutex,
// and invalidateJwtKeyEvpCache follows the same order.
EvpPkeySharedPtr loadEvpKeyForKey(const JwtKey &key, bool wantPrivate)
{
    auto &slot = wantPrivate ? key.cachedEvpPrivate_ : key.cachedEvpPublic_;
    const auto mutexPtr = key.evpCacheMutex_;
    if (!mutexPtr)
    {
        // Moved-from key object: no shared slot to fill.
        return loadEvpKeyCached(key, wantPrivate);
    }
    // Validate the slot against the CURRENT material fingerprint:
    // copies share the slot, so mutated material (key rotation)
    // must miss the slot instead of hitting a stale parse.
    const auto fingerprint = evpKeyCacheKey(key, wantPrivate);
    auto &slotFingerprint = wantPrivate
                                ? key.cachedEvpPrivateFingerprint_
                                : key.cachedEvpPublicFingerprint_;
    std::lock_guard<std::mutex> lock(*mutexPtr);
    if (slot && fingerprint && *fingerprint == slotFingerprint)
        return std::static_pointer_cast<EVP_PKEY>(slot);
    EvpPkeySharedPtr parsed = loadEvpKeyCached(key, wantPrivate);
    slot = parsed;
    slotFingerprint = fingerprint.value_or(std::string{});
    return parsed;
}

bool evpKeyMatchesAlgorithm(const EVP_PKEY *pkey, JwtAlgorithm algorithm)
{
    if (pkey == nullptr)
        return false;
    const int baseId = EVP_PKEY_base_id(pkey);
    switch (algorithm)
    {
        case JwtAlgorithm::RS256:
            return baseId == EVP_PKEY_RSA && EVP_PKEY_bits(pkey) >= 2048;
        case JwtAlgorithm::EdDSA:
            return baseId == EVP_PKEY_ED25519;
        case JwtAlgorithm::ES256:
        {
            if (baseId != EVP_PKEY_EC)
                return false;
#if OPENSSL_VERSION_MAJOR >= 3
            char groupName[64] = {};
            std::size_t groupLen = 0;
            if (EVP_PKEY_get_group_name(pkey,
                                        groupName,
                                        sizeof(groupName),
                                        &groupLen) != 1)
            {
                ERR_clear_error();
                return false;
            }
            const std::string_view group(groupName, groupLen);
            return group == "P-256" || group == "prime256v1";
#else
            return EVP_PKEY_bits(pkey) == 256;
#endif
        }
        case JwtAlgorithm::HS256:
            return false;
    }
    return false;
}

void setRsaPkcs1Padding(EVP_PKEY_CTX *pctx)
{
    if (pctx != nullptr)
    {
        (void)EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PADDING);
        (void)EVP_PKEY_CTX_set_signature_md(pctx, EVP_sha256());
    }
}
std::optional<std::string> signWithEvp(JwtAlgorithm algorithm,
                                       EVP_PKEY *pkey,
                                       std::string_view signingInput)
{
    EvpMdCtxPtr ctx(EVP_MD_CTX_new());
    if (!ctx)
        return std::nullopt;
    const unsigned char *data =
        reinterpret_cast<const unsigned char *>(signingInput.data());
    std::string signature;
    if (algorithm == JwtAlgorithm::EdDSA)
    {
        EVP_PKEY_CTX *pctx = nullptr;
        if (EVP_DigestSignInit(ctx.get(), &pctx, nullptr, nullptr, pkey) != 1)
        {
            ERR_clear_error();
            return std::nullopt;
        }
        std::size_t sigLen = 0;
        if (EVP_DigestSign(ctx.get(),
                           nullptr,
                           &sigLen,
                           data,
                           signingInput.size()) != 1)
        {
            ERR_clear_error();
            return std::nullopt;
        }
        signature.resize(sigLen);
        if (EVP_DigestSign(ctx.get(),
                           reinterpret_cast<unsigned char *>(
                               signature.data()),
                           &sigLen,
                           data,
                           signingInput.size()) != 1)
        {
            ERR_clear_error();
            return std::nullopt;
        }
        signature.resize(sigLen);
        return signature;
    }
    const EVP_MD *md = EVP_sha256();
    EVP_PKEY_CTX *pctx = nullptr;
    if (EVP_DigestSignInit(ctx.get(), &pctx, md, nullptr, pkey) != 1)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    if (algorithm == JwtAlgorithm::RS256)
        setRsaPkcs1Padding(pctx);
    if (EVP_DigestSignUpdate(ctx.get(), data, signingInput.size()) != 1)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    std::size_t sigLen = 0;
    if (EVP_DigestSignFinal(ctx.get(), nullptr, &sigLen) != 1)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    signature.resize(sigLen);
    if (EVP_DigestSignFinal(ctx.get(),
                            reinterpret_cast<unsigned char *>(
                                signature.data()),
                            &sigLen) != 1)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    signature.resize(sigLen);
    if (algorithm == JwtAlgorithm::ES256)
    {
        const unsigned char *p =
            reinterpret_cast<const unsigned char *>(signature.data());
        EcdsaSigPtr sig(
            d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(signature.size())));
        if (!sig)
        {
            ERR_clear_error();
            return std::nullopt;
        }
        const BIGNUM *r = nullptr;
        const BIGNUM *s = nullptr;
        ECDSA_SIG_get0(sig.get(), &r, &s);
        std::string raw(64, '\0');
        unsigned char *rawData = reinterpret_cast<unsigned char *>(raw.data());
        if (BN_bn2binpad(r, rawData, 32) != 32 ||
            BN_bn2binpad(s, rawData + 32, 32) != 32)
        {
            ERR_clear_error();
            return std::nullopt;
        }
        return raw;
    }
    return signature;
}

bool verifyWithEvp(JwtAlgorithm algorithm,
                   EVP_PKEY *pkey,
                   std::string_view signingInput,
                   std::string_view jwsSignature)
{
    std::string derSignature;
    const unsigned char *sigData =
        reinterpret_cast<const unsigned char *>(jwsSignature.data());
    std::size_t sigLen = jwsSignature.size();
    if (algorithm == JwtAlgorithm::ES256)
    {
        if (jwsSignature.size() != 64)
            return false;
        BnPtr r(BN_bin2bn(sigData, 32, nullptr));
        BnPtr s(BN_bin2bn(sigData + 32, 32, nullptr));
        EcdsaSigPtr sig(ECDSA_SIG_new());
        if (!r || !s || !sig ||
            ECDSA_SIG_set0(sig.get(), r.release(), s.release()) != 1)
        {
            ERR_clear_error();
            return false;
        }
        const int derLen = i2d_ECDSA_SIG(sig.get(), nullptr);
        if (derLen <= 0)
        {
            ERR_clear_error();
            return false;
        }
        derSignature.resize(static_cast<std::size_t>(derLen));
        unsigned char *p = reinterpret_cast<unsigned char *>(
            derSignature.data());
        if (i2d_ECDSA_SIG(sig.get(), &p) != derLen)
        {
            ERR_clear_error();
            return false;
        }
        sigData = reinterpret_cast<const unsigned char *>(
            derSignature.data());
        sigLen = derSignature.size();
    }
    EvpMdCtxPtr ctx(EVP_MD_CTX_new());
    if (!ctx)
        return false;
    const unsigned char *data =
        reinterpret_cast<const unsigned char *>(signingInput.data());
    if (algorithm == JwtAlgorithm::EdDSA)
    {
        EVP_PKEY_CTX *pctx = nullptr;
        if (EVP_DigestVerifyInit(ctx.get(), &pctx, nullptr, nullptr, pkey) != 1)
        {
            ERR_clear_error();
            return false;
        }
        const int rc = EVP_DigestVerify(ctx.get(),
                                        sigData,
                                        sigLen,
                                        data,
                                        signingInput.size());
        if (rc != 1)
            ERR_clear_error();
        return rc == 1;
    }
    EVP_PKEY_CTX *pctx = nullptr;
    if (EVP_DigestVerifyInit(ctx.get(), &pctx, EVP_sha256(), nullptr, pkey) != 1)
    {
        ERR_clear_error();
        return false;
    }
    if (algorithm == JwtAlgorithm::RS256)
        setRsaPkcs1Padding(pctx);
    if (EVP_DigestVerifyUpdate(ctx.get(), data, signingInput.size()) != 1)
    {
        ERR_clear_error();
        return false;
    }
    const int rc = EVP_DigestVerifyFinal(ctx.get(), sigData, sigLen);
    if (rc != 1)
        ERR_clear_error();
    return rc == 1;
}

int base64UrlValue(unsigned char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '-')
        return 62;
    if (c == '_')
        return 63;
    return -1;
}

std::string encodeSegment(std::string_view data)
{
    if (data.empty())
        return std::string();
    return drogon::utils::base64Encode(
        reinterpret_cast<const unsigned char *>(data.data()),
        data.size(),
        true,
        false);
}

std::optional<std::string> decodeStrictImpl(std::string_view input)
{
    if (input.size() % 4 == 1)
        return std::nullopt;
    const std::size_t remainder = input.size() % 4;
    const std::size_t outLength = (input.size() / 4) * 3 +
                                  (remainder == 0 ? 0 : remainder - 1);
    std::string out(outLength, '\0');
    unsigned char *bytes = reinterpret_cast<unsigned char *>(out.data());
    std::size_t inPos = 0;
    std::size_t outPos = 0;
    auto valueAt = [&input](std::size_t pos) -> int {
        return base64UrlValue(static_cast<unsigned char>(input[pos]));
    };
    while (inPos + 4 <= input.size())
    {
        const int v0 = valueAt(inPos);
        const int v1 = valueAt(inPos + 1);
        const int v2 = valueAt(inPos + 2);
        const int v3 = valueAt(inPos + 3);
        if (v0 < 0 || v1 < 0 || v2 < 0 || v3 < 0)
            return std::nullopt;
        bytes[outPos++] =
            static_cast<unsigned char>((v0 << 2) | (v1 >> 4));
        bytes[outPos++] =
            static_cast<unsigned char>(((v1 & 0xF) << 4) | (v2 >> 2));
        bytes[outPos++] =
            static_cast<unsigned char>(((v2 & 0x3) << 6) | v3);
        inPos += 4;
    }
    if (remainder == 2)
    {
        const int v0 = valueAt(inPos);
        const int v1 = valueAt(inPos + 1);
        if (v0 < 0 || v1 < 0 || (v1 & 0xF) != 0)
            return std::nullopt;
        bytes[outPos++] =
            static_cast<unsigned char>((v0 << 2) | (v1 >> 4));
    }
    else if (remainder == 3)
    {
        const int v0 = valueAt(inPos);
        const int v1 = valueAt(inPos + 1);
        const int v2 = valueAt(inPos + 2);
        if (v0 < 0 || v1 < 0 || v2 < 0 || (v2 & 0x3) != 0)
            return std::nullopt;
        bytes[outPos++] =
            static_cast<unsigned char>((v0 << 2) | (v1 >> 4));
        bytes[outPos++] =
            static_cast<unsigned char>(((v1 & 0xF) << 4) | (v2 >> 2));
    }
    return out;
}

bool numericDate(const JsonValue &claims,
                 std::string_view name,
                 bool &present,
                 int64_t &value)
{
    present = false;
    value = 0;
    if (!claims.isMember(name))
        return true;
    present = true;
    const JsonValue &v = claims[name];
    if (!v.isIntegral())
        return false;
    if (v.type() == JsonValue::Type::UInt &&
        v.asUInt64() >
            static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()))
    {
        value = (std::numeric_limits<int64_t>::max)();
        return true;
    }
    value = v.asInt64();
    return true;
}

int64_t nowUnixSeconds(const JwtExpected &expected)
{
    if (expected.nowUnixSeconds.has_value())
        return *expected.nowUnixSeconds;
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

int64_t clampedSkew(const JwtExpected &expected)
{
    int64_t skew = expected.clockSkewSeconds;
    if (skew < 0)
        skew = 0;
    if (skew > kMaxClockSkewSeconds)
        skew = kMaxClockSkewSeconds;
    return skew;
}

std::optional<std::string> stringField(const JsonValue &object,
                                       std::string_view name)
{
    if (!object.isObject() || !object.isMember(name))
        return std::nullopt;
    const JsonValue &v = object[name];
    if (!v.isString())
        return std::nullopt;
    return v.asString();
}

std::string normalizeEcCoordinate(std::string_view bytes)
{
    std::size_t first = 0;
    while (first < bytes.size() && bytes[first] == '\0')
        ++first;
    std::string_view significant = bytes.substr(first);
    if (significant.size() > 32)
        return std::string();
    std::string out(32, '\0');
    if (!significant.empty())
    {
        std::memcpy(out.data() + (32 - significant.size()),
                    significant.data(),
                    significant.size());
    }
    return out;
}

#if OPENSSL_VERSION_MAJOR >= 3
std::optional<JwtKey> derPublicKeyFromParams(JwtAlgorithm algorithm,
                                             const char *keyTypeName,
                                             OSSL_PARAM *params)
{
    EvpPkeyCtxPtr ctx(
        EVP_PKEY_CTX_new_from_name(nullptr, keyTypeName, nullptr));
    if (!ctx || EVP_PKEY_fromdata_init(ctx.get()) != 1)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    EVP_PKEY *raw = nullptr;
    if (EVP_PKEY_fromdata(ctx.get(),
                          &raw,
                          EVP_PKEY_PUBLIC_KEY,
                          params) != 1 ||
        raw == nullptr)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    EvpPkeyPtr pkey(raw);
    const int derLen = i2d_PUBKEY(pkey.get(), nullptr);
    if (derLen <= 0)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    std::string der(static_cast<std::size_t>(derLen), '\0');
    unsigned char *p = reinterpret_cast<unsigned char *>(der.data());
    if (i2d_PUBKEY(pkey.get(), &p) != derLen)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    return JwtKey::fromDerPublic(algorithm, der);
}
#endif

}

std::string_view toString(JwtAlgorithm algorithm) noexcept
{
    switch (algorithm)
    {
        case JwtAlgorithm::HS256:
            return "HS256";
        case JwtAlgorithm::ES256:
            return "ES256";
        case JwtAlgorithm::RS256:
            return "RS256";
        case JwtAlgorithm::EdDSA:
            return "EdDSA";
    }
    return "unknown";
}

std::optional<JwtAlgorithm> jwtAlgorithmFromString(
    std::string_view name) noexcept
{
    if (name == "HS256")
        return JwtAlgorithm::HS256;
    if (name == "ES256")
        return JwtAlgorithm::ES256;
    if (name == "RS256")
        return JwtAlgorithm::RS256;
    if (name == "EdDSA")
        return JwtAlgorithm::EdDSA;
    return std::nullopt;
}

JwtKey JwtKey::symmetricSecret(std::string_view secret)
{
    JwtKey key;
    key.algorithm = JwtAlgorithm::HS256;
    key.secret.assign(secret);
    key.isSymmetric = true;
    key.isPrivate = true;
    return key;
}

JwtKey JwtKey::fromPemPrivate(JwtAlgorithm algorithm, std::string_view pem)
{
    JwtKey key;
    key.algorithm = algorithm;
    key.pem.assign(pem);
    key.isPrivate = true;
    return key;
}

JwtKey JwtKey::fromPemPublic(JwtAlgorithm algorithm, std::string_view pem)
{
    JwtKey key;
    key.algorithm = algorithm;
    key.pem.assign(pem);
    key.isPrivate = false;
    return key;
}

JwtKey JwtKey::fromDerPublic(JwtAlgorithm algorithm, std::string_view der)
{
    JwtKey key;
    key.algorithm = algorithm;
    key.der.assign(der);
    key.isPrivate = false;
    return key;
}

JwtKey JwtKey::fromDerPrivate(JwtAlgorithm algorithm, std::string_view der)
{
    JwtKey key;
    key.algorithm = algorithm;
    key.der.assign(der);
    key.isPrivate = true;
    return key;
}

void invalidateJwtKeyEvpCache(const JwtKey &key) noexcept
{
    try
    {
        // Per-key mutex before global cache mutex (same order as
        // loadEvpKeyForKey): drop this object's slots and the global
        // entries for its material atomically w.r.t. loaders
        // through this object.
        const auto mutexPtr = key.evpCacheMutex_;
        std::unique_lock<std::mutex> keyLock;
        if (mutexPtr)
            keyLock = std::unique_lock<std::mutex>(*mutexPtr);
        key.cachedEvpPublic_.reset();
        key.cachedEvpPrivate_.reset();
        key.cachedEvpPublicFingerprint_.clear();
        key.cachedEvpPrivateFingerprint_.clear();
        for (const bool wantPrivate : {false, true})
        {
            const std::optional<std::string> cacheKey =
                evpKeyCacheKey(key, wantPrivate);
            if (!cacheKey)
                continue;
            std::lock_guard<std::mutex> lock(evpKeyCacheMutex());
            evpKeyCache().erase(*cacheKey);
        }
    }
    catch (...)
    {
    }
}

void clearJwtEvpKeyCache() noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(evpKeyCacheMutex());
        evpKeyCache().clear();
    }
    catch (...)
    {
    }
}

void wipeJwtKeyMaterial(JwtKey &key) noexcept
{
    invalidateJwtKeyEvpCache(key);
    wipeStdString(key.secret);
    wipeStdString(key.pem);
    wipeStdString(key.der);
}

std::string base64UrlEncode(std::string_view data)
{
    return encodeSegment(data);
}

std::optional<std::string> base64UrlDecodeStrict(
    std::string_view input) noexcept
{
    try
    {
        return decodeStrictImpl(input);
    }
    catch (...)
    {
        return std::nullopt;
    }
}

JwtEncodeResult encode(const JsonValue &claims,
                       const JwtKey &key,
                       std::string_view kid)
{
    JwtEncodeResult result;
    try
    {
        if (!claims.isObject())
        {
            result.error = "claims must be a JSON object";
            return result;
        }
        JsonValue header(JsonValue::Type::Object);
        header["alg"] = JsonValue(std::string(toString(key.algorithm)));
        header["typ"] = JsonValue("JWT");
        if (!kid.empty())
            header["kid"] = JsonValue(std::string(kid));
        const std::string signingInput = encodeSegment(header.toJsonString()) +
                                         "." +
                                         encodeSegment(claims.toJsonString());
        std::string signature;
        if (key.algorithm == JwtAlgorithm::HS256)
        {
            if (!key.isSymmetric || key.secret.empty())
            {
                result.error = "HS256 secret is empty";
                return result;
            }
            if (key.secret.size() < kMinHmacSecretBytes)
            {
                result.error = "HS256 secret must be at least 32 bytes";
                return result;
            }
            if (!key.pem.empty() || !key.der.empty())
            {
                result.error = "HS256 key must use a symmetric secret";
                return result;
            }
            signature = drogon::utils::hmacSha256(key.secret, signingInput);
        }
        else
        {
            if (key.isSymmetric || !key.isPrivate)
            {
                result.error = "asymmetric signing requires a private key";
                return result;
            }
            EvpPkeySharedPtr pkey = loadEvpKeyForKey(key, true);
            if (!pkey)
            {
                result.error = "failed to load private key";
                return result;
            }
            if (!evpKeyMatchesAlgorithm(pkey.get(), key.algorithm))
            {
                result.error = "key type does not match algorithm";
                return result;
            }
            std::optional<std::string> signedValue =
                signWithEvp(key.algorithm, pkey.get(), signingInput);
            if (!signedValue)
            {
                result.error = "signing failed";
                return result;
            }
            signature = std::move(*signedValue);
        }
        result.token = signingInput + "." + encodeSegment(signature);
        result.ok = true;
        return result;
    }
    catch (...)
    {
        result.ok = false;
        result.token.clear();
        result.error = "encoding failed";
        return result;
    }
}

JwtEncodeResult encode(const JsonValue::Object &claims,
                       const JwtKey &key,
                       std::string_view kid)
{
    JsonValue value(JsonValue::Type::Object);
    for (const auto &member : claims)
        value[member.first] = member.second;
    return encode(value, key, kid);
}

namespace
{
template <typename ResolveKeyFn>
JwtVerifyResult decodeAndVerifyCore(std::string_view token,
                                    ResolveKeyFn &&resolveKey,
                                    const JwtExpected &expected) noexcept
{
    JwtVerifyResult result;
    try
    {
        if (token.empty() || token.size() > kMaxTokenLength)
        {
            result.error = "token is malformed";
            return result;
        }
        const std::size_t dot1 = token.find('.');
        if (dot1 == std::string_view::npos)
        {
            result.error = "token is malformed";
            return result;
        }
        const std::size_t dot2 = token.find('.', dot1 + 1);
        if (dot2 == std::string_view::npos ||
            token.find('.', dot2 + 1) != std::string_view::npos)
        {
            result.error = "token is malformed";
            return result;
        }
        const std::string_view headerSegment = token.substr(0, dot1);
        const std::string_view payloadSegment =
            token.substr(dot1 + 1, dot2 - dot1 - 1);
        const std::string_view signatureSegment = token.substr(dot2 + 1);
        if (headerSegment.empty() || payloadSegment.empty() ||
            signatureSegment.empty())
        {
            result.error = "token is malformed";
            return result;
        }
        std::optional<std::string> headerJson =
            base64UrlDecodeStrict(headerSegment);
        if (!headerJson)
        {
            result.error = "token is malformed";
            return result;
        }
        JsonValue header;
        std::string parseError;
        if (!JsonValue::tryParse(*headerJson, header, &parseError) ||
            !header.isObject())
        {
            result.error = "token header is malformed";
            return result;
        }
        std::optional<std::string> algText = stringField(header, "alg");
        if (!algText)
        {
            result.error = "token header is malformed";
            return result;
        }
        std::optional<JwtAlgorithm> algorithm =
            jwtAlgorithmFromString(*algText);
        if (!algorithm)
        {
            result.error = "unsupported alg";
            return result;
        }
        if (expected.allowedAlgorithms.find(*algorithm) ==
            expected.allowedAlgorithms.end())
        {
            result.error = "algorithm not allowed";
            return result;
        }
        if (header.isMember("crit"))
        {
            result.error = "critical header extensions are not supported";
            return result;
        }
        if (header.isMember("typ"))
        {
            std::optional<std::string> typ = stringField(header, "typ");
            if (!typ || !(equalsIgnoreCase(*typ, "JWT") ||
                           endsWithIgnoreCase(*typ, "+jwt")))
            {
                result.error = "token header is malformed";
                return result;
            }
        }
        std::string kid;
        if (header.isMember("kid"))
        {
            std::optional<std::string> kidValue = stringField(header, "kid");
            if (!kidValue)
            {
                result.error = "token header is malformed";
                return result;
            }
            kid = *kidValue;
        }
        const JwtKey *key = resolveKey(kid, *algorithm);
        if (!key || key->empty() || key->algorithm != *algorithm)
        {
            result.error = "unknown kid";
            return result;
        }
        std::optional<std::string> signature =
            base64UrlDecodeStrict(signatureSegment);
        if (!signature)
        {
            result.error = "signature is malformed";
            return result;
        }
        const std::string_view signingInput = token.substr(0, dot2);
        bool signatureOk = false;
        if (*algorithm == JwtAlgorithm::HS256)
        {
            if (!key->isSymmetric || key->secret.empty() ||
                !key->pem.empty() || !key->der.empty())
            {
                result.error = "key type does not match algorithm";
                return result;
            }
            if (key->secret.size() < kMinHmacSecretBytes)
            {
                result.error = "HS256 secret must be at least 32 bytes";
                return result;
            }
            const std::string computed =
                drogon::utils::hmacSha256(key->secret, signingInput);
            signatureOk = constantTimeEqual(computed, *signature);
        }
        else
        {
            if (key->isSymmetric)
            {
                result.error = "key type does not match algorithm";
                return result;
            }
            EvpPkeySharedPtr pkey = loadEvpKeyForKey(*key, false);
            if (!pkey)
            {
                result.error = "failed to load public key";
                return result;
            }
            if (!evpKeyMatchesAlgorithm(pkey.get(), *algorithm))
            {
                result.error = "key type does not match algorithm";
                return result;
            }
            signatureOk = verifyWithEvp(*algorithm,
                                        pkey.get(),
                                        signingInput,
                                        *signature);
        }
        if (!signatureOk)
        {
            result.error = "signature verification failed";
            return result;
        }
        std::optional<std::string> payloadJson =
            base64UrlDecodeStrict(payloadSegment);
        if (!payloadJson)
        {
            result.error = "claims are malformed";
            return result;
        }
        JsonValue claims;
        if (!JsonValue::tryParse(*payloadJson, claims, &parseError) ||
            !claims.isObject())
        {
            result.error = "claims are malformed";
            return result;
        }
        const int64_t now = nowUnixSeconds(expected);
        const int64_t skew = clampedSkew(expected);
        bool expPresent = false;
        int64_t expValue = 0;
        if (!numericDate(claims, "exp", expPresent, expValue))
        {
            result.error = "claims are malformed";
            return result;
        }
        if (!expPresent)
        {
            if (expected.requireExpiration)
            {
                result.error = "missing exp";
                return result;
            }
        }
        else if (expValue <= now && now - expValue >= skew)
        {
            result.error = "token expired";
            return result;
        }
        bool nbfPresent = false;
        int64_t nbfValue = 0;
        if (!numericDate(claims, "nbf", nbfPresent, nbfValue))
        {
            result.error = "claims are malformed";
            return result;
        }
        if (nbfPresent && nbfValue > now && nbfValue - now > skew)
        {
            result.error = "token not yet valid";
            return result;
        }
        bool iatPresent = false;
        int64_t iatValue = 0;
        if (!numericDate(claims, "iat", iatPresent, iatValue))
        {
            result.error = "claims are malformed";
            return result;
        }
        if (iatPresent && iatValue > now && iatValue - now > skew)
        {
            result.error = "token issued in the future";
            return result;
        }
        if (!expected.issuer.empty())
        {
            std::optional<std::string> iss = stringField(claims, "iss");
            if (!iss || *iss != expected.issuer)
            {
                result.error = "issuer mismatch";
                return result;
            }
        }
        if (!expected.audience.empty())
        {
            bool audienceOk = false;
            if (claims.isMember("aud"))
            {
                const JsonValue &aud = claims["aud"];
                if (aud.isString())
                {
                    audienceOk = aud.asString() == expected.audience;
                }
                else if (aud.isArray())
                {
                    for (const JsonValue &element : aud.elements())
                    {
                        if (element.isString() &&
                            element.asString() == expected.audience)
                        {
                            audienceOk = true;
                            break;
                        }
                    }
                }
            }
            if (!audienceOk)
            {
                result.error = "audience mismatch";
                return result;
            }
        }
        result.claims = std::move(claims);
        result.header = std::move(header);
        result.ok = true;
        return result;
    }
    catch (...)
    {
        JwtVerifyResult failed;
        failed.error = "verification failed";
        return failed;
    }
}

}

JwtVerifyResult decodeAndVerify(std::string_view token,
                                const JwtKeyResolver &resolver,
                                const JwtExpected &expected) noexcept
{
    std::optional<JwtKey> holder;
    auto resolveKey = [&resolver,
                       &holder](std::string_view kid,
                                JwtAlgorithm algorithm) -> const JwtKey * {
        if (!resolver)
            return nullptr;
        holder = resolver(kid, algorithm);
        return holder ? &*holder : nullptr;
    };
    return decodeAndVerifyCore(token, resolveKey, expected);
}

JwtVerifyResult decodeAndVerify(std::string_view token,
                                const JwtKey &key,
                                const JwtExpected &expected) noexcept
{
    auto resolveKey = [&key](std::string_view,
                             JwtAlgorithm algorithm) -> const JwtKey * {
        return key.algorithm == algorithm ? &key : nullptr;
    };
    return decodeAndVerifyCore(token, resolveKey, expected);
}

std::vector<std::string> jwtRoles(const JsonValue &claims,
                                  std::string_view claimName)
{
    std::vector<std::string> roles;
    if (!claims.isObject() || !claims.isMember(claimName))
        return roles;
    const JsonValue &value = claims[claimName];
    if (value.isString())
    {
        roles.push_back(value.asString());
    }
    else if (value.isArray())
    {
        for (const JsonValue &element : value.elements())
        {
            if (element.isString())
                roles.push_back(element.asString());
        }
    }
    return roles;
}

bool hasAnyRole(const JsonValue &claims,
                const std::set<std::string> &requiredRoles,
                std::string_view claimName)
{
    if (requiredRoles.empty() || !claims.isObject() ||
        !claims.isMember(claimName))
        return false;
    const JsonValue &value = claims[claimName];
    auto matches = [&requiredRoles](const JsonValue &candidate) {
        return candidate.isString() &&
               requiredRoles.find(candidate.asString()) !=
                   requiredRoles.end();
    };
    if (value.isString())
        return matches(value);
    if (value.isArray())
    {
        for (const JsonValue &element : value.elements())
        {
            if (matches(element))
                return true;
        }
    }
    return false;
}

std::optional<JwtKey> keyFromJwk(const JsonValue &jwk)
{
    try
    {
        if (!jwk.isObject())
            return std::nullopt;
        std::optional<std::string> use = stringField(jwk, "use");
        if (use && *use != "sig")
            return std::nullopt;
        std::optional<std::string> kty = stringField(jwk, "kty");
        std::optional<std::string> algText = stringField(jwk, "alg");
        std::optional<JwtAlgorithm> declaredAlg;
        if (algText)
        {
            declaredAlg = jwtAlgorithmFromString(*algText);
            if (!declaredAlg)
                return std::nullopt;
        }
        if (!kty)
            return std::nullopt;
        if (*kty == "oct")
        {
            if (declaredAlg && *declaredAlg != JwtAlgorithm::HS256)
                return std::nullopt;
            std::optional<std::string> encoded = stringField(jwk, "k");
            if (!encoded)
                return std::nullopt;
            std::optional<std::string> secret =
                base64UrlDecodeStrict(*encoded);
            wipeStdString(*encoded);
            if (!secret || secret->size() < kMinHmacSecretBytes ||
                secret->size() > kMaxJwkComponentLength)
                return std::nullopt;
            JwtKey result = JwtKey::symmetricSecret(*secret);
            wipeStdString(*secret);
            return result;
        }
#if OPENSSL_VERSION_MAJOR >= 3
        if (*kty == "RSA")
        {
            if (declaredAlg && *declaredAlg != JwtAlgorithm::RS256)
                return std::nullopt;
            std::optional<std::string> nText = stringField(jwk, "n");
            std::optional<std::string> eText = stringField(jwk, "e");
            if (!nText || !eText)
                return std::nullopt;
            std::optional<std::string> n = base64UrlDecodeStrict(*nText);
            std::optional<std::string> e = base64UrlDecodeStrict(*eText);
            if (!n || !e || n->empty() || e->empty() ||
                n->size() > kMaxJwkComponentLength ||
                e->size() > kMaxJwkComponentLength)
                return std::nullopt;
            std::vector<unsigned char> nBytes(n->begin(), n->end());
            std::vector<unsigned char> eBytes(e->begin(), e->end());
            OSSL_PARAM params[] = {
                OSSL_PARAM_construct_BN("n", nBytes.data(), nBytes.size()),
                OSSL_PARAM_construct_BN("e", eBytes.data(), eBytes.size()),
                OSSL_PARAM_construct_end()};
            return derPublicKeyFromParams(JwtAlgorithm::RS256, "RSA", params);
        }
        if (*kty == "EC")
        {
            if (declaredAlg && *declaredAlg != JwtAlgorithm::ES256)
                return std::nullopt;
            std::optional<std::string> crv = stringField(jwk, "crv");
            std::optional<std::string> xText = stringField(jwk, "x");
            std::optional<std::string> yText = stringField(jwk, "y");
            if (!crv || *crv != "P-256" || !xText || !yText)
                return std::nullopt;
            std::optional<std::string> x = base64UrlDecodeStrict(*xText);
            std::optional<std::string> y = base64UrlDecodeStrict(*yText);
            if (!x || !y || x->size() > 64 || y->size() > 64)
                return std::nullopt;
            const std::string xCoord = normalizeEcCoordinate(*x);
            const std::string yCoord = normalizeEcCoordinate(*y);
            if (xCoord.empty() || yCoord.empty())
                return std::nullopt;
            unsigned char point[65] = {};
            point[0] = 4;
            std::memcpy(point + 1, xCoord.data(), 32);
            std::memcpy(point + 33, yCoord.data(), 32);
            OSSL_PARAM params[] = {
                OSSL_PARAM_construct_utf8_string(
                    "group", const_cast<char *>("P-256"), 0),
                OSSL_PARAM_construct_octet_string("pub", point, sizeof(point)),
                OSSL_PARAM_construct_end()};
            return derPublicKeyFromParams(JwtAlgorithm::ES256, "EC", params);
        }
        if (*kty == "OKP")
        {
            if (declaredAlg && *declaredAlg != JwtAlgorithm::EdDSA)
                return std::nullopt;
            std::optional<std::string> crv = stringField(jwk, "crv");
            std::optional<std::string> xText = stringField(jwk, "x");
            if (!crv || *crv != "Ed25519" || !xText)
                return std::nullopt;
            std::optional<std::string> x = base64UrlDecodeStrict(*xText);
            if (!x || x->size() != 32)
                return std::nullopt;
            std::vector<unsigned char> xBytes(x->begin(), x->end());
            OSSL_PARAM params[] = {
                OSSL_PARAM_construct_octet_string("pub",
                                                  xBytes.data(),
                                                  xBytes.size()),
                OSSL_PARAM_construct_end()};
            return derPublicKeyFromParams(JwtAlgorithm::EdDSA,
                                          "ED25519",
                                          params);
        }
#endif
        return std::nullopt;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

std::optional<JwtKey> keyFromJwks(const JsonValue &jwks,
                                  std::string_view kid,
                                  JwtAlgorithm algorithm)
{
    try
    {
        if (!jwks.isObject() || !jwks.isMember("keys"))
            return std::nullopt;
        const JsonValue &keys = jwks["keys"];
        if (!keys.isArray())
            return std::nullopt;
        for (const JsonValue &jwk : keys.elements())
        {
            if (!jwk.isObject())
                continue;
            std::optional<std::string> jwkKid = stringField(jwk, "kid");
            if (!kid.empty() && (!jwkKid || *jwkKid != kid))
                continue;
            std::optional<JwtKey> key = keyFromJwk(jwk);
            if (key && key->algorithm == algorithm)
                return key;
        }
        return std::nullopt;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

JwtKeyResolver keyResolverFromJwks(const JsonValue &jwks)
{
    return [jwks](std::string_view kid,
                  JwtAlgorithm algorithm) -> std::optional<JwtKey> {
        return keyFromJwks(jwks, kid, algorithm);
    };
}

}
}
