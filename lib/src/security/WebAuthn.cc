#include <drogon/security/WebAuthn.h>
#include <drogon/security/Crypto.h>
#include <drogon/security/Jwt.h>
#include <drogon/utils/Utilities.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#if OPENSSL_VERSION_MAJOR >= 3
#include <openssl/params.h>
#endif
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/rsa.h>
#include <algorithm>
#include <limits>
#include <mutex>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace drogon
{
namespace security
{
namespace
{

constexpr std::size_t kMaxCborInput = 65536;
constexpr std::size_t kMaxCoseInput = 8192;
constexpr std::size_t kMaxCborDepth = 10;
constexpr std::size_t kMaxCborBytesItem = 16384;
constexpr std::size_t kMaxCborArrayItems = 128;
constexpr std::size_t kMaxCborMapPairs = 64;
constexpr std::size_t kMaxAuthDataBytes = 16384;
constexpr std::size_t kMaxCredentialIdLength = 1023;
constexpr std::size_t kMaxSignatureLength = 8192;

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
using BnPtr = std::unique_ptr<BIGNUM, BnDeleter>;
using EcdsaSigPtr = std::unique_ptr<ECDSA_SIG, EcdsaSigDeleter>;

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

std::string hexEncode(std::string_view bytes)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const char ch : bytes)
    {
        const unsigned char byte = static_cast<unsigned char>(ch);
        out.push_back(kHex[(byte >> 4) & 0xf]);
        out.push_back(kHex[byte & 0xf]);
    }
    return out;
}
struct CborMember;
struct CborValue
{
    enum class Type
    {
        Unsigned,
        Negative,
        Bytes,
        Text,
        Array,
        Map,
        Bool,
        Null
    };
    Type type{Type::Null};
    uint64_t unsignedValue{0};
    int64_t signedValue{0};
    bool boolValue{false};
    std::string stringValue;
    std::vector<CborValue> items;
    std::vector<CborMember> members;

    bool asInt64(int64_t &out) const noexcept
    {
        if (type == Type::Unsigned)
        {
            if (unsignedValue >
                static_cast<uint64_t>(
                    (std::numeric_limits<int64_t>::max)()))
                return false;
            out = static_cast<int64_t>(unsignedValue);
            return true;
        }
        if (type == Type::Negative)
        {
            out = signedValue;
            return true;
        }
        return false;
    }

    const CborValue *findIntKey(int64_t key) const;
    const CborValue *findTextKey(std::string_view key) const;
};

struct CborMember
{
    CborValue key;
    CborValue value;
};

inline const CborValue *CborValue::findIntKey(int64_t key) const
{
    if (type != Type::Map)
        return nullptr;
    for (const auto &member : members)
    {
        int64_t candidate = 0;
        if (member.key.asInt64(candidate) && candidate == key)
            return &member.value;
    }
    return nullptr;
}

inline const CborValue *CborValue::findTextKey(std::string_view key) const
{
    if (type != Type::Map)
        return nullptr;
    for (const auto &member : members)
    {
        if (member.key.type == Type::Text &&
            member.key.stringValue == key)
            return &member.value;
    }
    return nullptr;
}

class CborDecoder
{
  public:
    explicit CborDecoder(std::string_view input) noexcept : input_(input)
    {
    }

    bool decodeOne(CborValue &out, std::size_t &consumedOut)
    {
        if (!decodeValue(out, 0))
            return false;
        consumedOut = pos_;
        return true;
    }

  private:
    std::string_view input_;
    std::size_t pos_{0};

    bool readArgument(unsigned additional, uint64_t &out) noexcept
    {
        if (additional < 24)
        {
            out = additional;
            return true;
        }
        if (additional == 24)
        {
            if (input_.size() - pos_ < 1)
                return false;
            out = static_cast<unsigned char>(input_[pos_]);
            ++pos_;
            return true;
        }
        if (additional == 25 || additional == 26 || additional == 27)
        {
            const std::size_t count = additional == 25 ? 2
                                        : additional == 26 ? 4
                                                           : 8;
            if (input_.size() - pos_ < count)
                return false;
            uint64_t value = 0;
            for (std::size_t i = 0; i < count; ++i)
            {
                value = (value << 8) +
                        static_cast<unsigned char>(input_[pos_ + i]);
            }
            pos_ += count;
            out = value;
            return true;
        }
        return false;
    }

    bool decodeValue(CborValue &out, std::size_t depth)
    {
        if (depth > kMaxCborDepth || pos_ >= input_.size())
            return false;
        const unsigned char initial =
            static_cast<unsigned char>(input_[pos_]);
        ++pos_;
        const unsigned major = initial >> 5;
        const unsigned additional = initial & 0x1f;
        if (major == 7)
        {
            if (additional == 20)
            {
                out.type = CborValue::Type::Bool;
                out.boolValue = false;
                return true;
            }
            if (additional == 21)
            {
                out.type = CborValue::Type::Bool;
                out.boolValue = true;
                return true;
            }
            if (additional == 22)
            {
                out.type = CborValue::Type::Null;
                return true;
            }
            return false;
        }
        uint64_t argument = 0;
        if (!readArgument(additional, argument))
            return false;
        switch (major)
        {
            case 0:
                out.type = CborValue::Type::Unsigned;
                out.unsignedValue = argument;
                return true;
            case 1:
                if (argument >
                    static_cast<uint64_t>(
                        (std::numeric_limits<int64_t>::max)()))
                    return false;
                out.type = CborValue::Type::Negative;
                out.signedValue = -1 - static_cast<int64_t>(argument);
                return true;
            case 2:
            case 3:
            {
                if (argument > kMaxCborBytesItem ||
                    argument > input_.size() - pos_)
                    return false;
                const std::string_view chunk =
                    input_.substr(pos_, static_cast<std::size_t>(argument));
                if (major == 3 && !drogon::utils::isValidUTF8(chunk))
                    return false;
                out.type = major == 2 ? CborValue::Type::Bytes
                                      : CborValue::Type::Text;
                out.stringValue = std::string(chunk);
                pos_ += static_cast<std::size_t>(argument);
                return true;
            }
            case 4:
            {
                if (argument > kMaxCborArrayItems)
                    return false;
                out.type = CborValue::Type::Array;
                out.items.reserve(static_cast<std::size_t>(argument));
                for (uint64_t i = 0; i < argument; ++i)
                {
                    CborValue item;
                    if (!decodeValue(item, depth + 1))
                        return false;
                    out.items.push_back(std::move(item));
                }
                return true;
            }
            case 5:
            {
                if (argument > kMaxCborMapPairs)
                    return false;
                out.type = CborValue::Type::Map;
                out.members.reserve(static_cast<std::size_t>(argument));
                for (uint64_t i = 0; i < argument; ++i)
                {
                    CborValue key;
                    CborValue value;
                    if (!decodeValue(key, depth + 1) ||
                        !decodeValue(value, depth + 1))
                        return false;
                    out.members.push_back(
                        CborMember{std::move(key), std::move(value)});
                }
                return true;
            }
            default:
                return false;
        }
    }
};

bool decodeCborExactly(std::string_view input, CborValue &out)
{
    if (input.empty() || input.size() > kMaxCborInput)
        return false;
    CborDecoder decoder(input);
    std::size_t consumed = 0;
    return decoder.decodeOne(out, consumed) && consumed == input.size();
}

bool decodeCborPrefix(std::string_view input,
                      CborValue &out,
                      std::size_t &consumedOut)
{
    if (input.empty() || input.size() > kMaxCborInput)
        return false;
    CborDecoder decoder(input);
    return decoder.decodeOne(out, consumedOut);
}

bool intMember(const CborValue &map, int64_t key, int64_t &out)
{
    const CborValue *value = map.findIntKey(key);
    return value != nullptr && value->asInt64(out);
}

bool bytesMember(const CborValue &map, int64_t key, const CborValue *&out)
{
    out = map.findIntKey(key);
    return out != nullptr && out->type == CborValue::Type::Bytes;
}

bool parseCoseValue(const CborValue &value,
                    CosePublicKey &out,
                    std::string &errorOut)
{
    errorOut.clear();
    if (value.type != CborValue::Type::Map)
    {
        errorOut = "COSE key is not a map";
        return false;
    }
    int64_t kty = 0;
    int64_t alg = 0;
    if (!intMember(value, 1, kty) || !intMember(value, 3, alg))
    {
        errorOut = "COSE key is missing kty or alg";
        return false;
    }
    out.kty = kty;
    out.algorithm = alg;
    if (kty == 2)
    {
        int64_t curve = 0;
        const CborValue *x = nullptr;
        const CborValue *y = nullptr;
        if (!intMember(value, -1, curve) || curve != 1 ||
            !bytesMember(value, -2, x) || !bytesMember(value, -3, y))
        {
            errorOut = "COSE EC key is malformed";
            return false;
        }
        if (alg != -7 || x->stringValue.empty() || x->stringValue.size() > 32 ||
            y->stringValue.empty() || y->stringValue.size() > 32)
        {
            errorOut = "COSE EC key shape is not allowed";
            return false;
        }
        out.curve = curve;
        out.x = x->stringValue;
        out.y = y->stringValue;
        return true;
    }
    if (kty == 3)
    {
        const CborValue *n = nullptr;
        const CborValue *e = nullptr;
        if (!bytesMember(value, -1, n) || !bytesMember(value, -2, e))
        {
            errorOut = "COSE RSA key is malformed";
            return false;
        }
        if (alg != -257 || n->stringValue.size() < 256 ||
            n->stringValue.size() > 512 ||
            static_cast<unsigned char>(n->stringValue.front()) == 0 ||
            e->stringValue.empty() || e->stringValue.size() > 8)
        {
            errorOut = "COSE RSA key shape is not allowed";
            return false;
        }
        uint64_t exponent = 0;
        for (const char ch : e->stringValue)
        {
            exponent = (exponent << 8) +
                       static_cast<unsigned char>(ch);
        }
        if (exponent < 3 || (exponent & 1) == 0)
        {
            errorOut = "COSE RSA exponent is not allowed";
            return false;
        }
        out.n = n->stringValue;
        out.e = e->stringValue;
        return true;
    }
    errorOut = "COSE key type is not allowed";
    return false;
}

std::optional<std::string> paddedCoordinate(std::string_view coordinate)
{
    if (coordinate.empty() || coordinate.size() > 32)
        return std::nullopt;
    std::string out(32, '\0');
    const std::size_t offset = 32 - coordinate.size();
    std::copy(coordinate.begin(), coordinate.end(), out.begin() + offset);
    return out;
}

#if OPENSSL_VERSION_MAJOR >= 3
EvpPkeyPtr coseToEvp(const CosePublicKey &key)
{
    if (key.kty == 2 && key.algorithm == -7 && key.curve == 1)
    {
        const auto x = paddedCoordinate(key.x);
        const auto y = paddedCoordinate(key.y);
        if (!x || !y)
            return nullptr;
        unsigned char point[65] = {};
        point[0] = 4;
        std::copy(x->begin(), x->end(), point + 1);
        std::copy(y->begin(), y->end(), point + 33);
        EvpPkeyCtxPtr ctx(
            EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr));
        if (!ctx || EVP_PKEY_fromdata_init(ctx.get()) != 1)
        {
            ERR_clear_error();
            return nullptr;
        }
        OSSL_PARAM params[] = {
            OSSL_PARAM_construct_utf8_string(
                "group", const_cast<char *>("P-256"), 0),
            OSSL_PARAM_construct_octet_string("pub", point, sizeof(point)),
            OSSL_PARAM_construct_end()};
        EVP_PKEY *raw = nullptr;
        if (EVP_PKEY_fromdata(ctx.get(),
                              &raw,
                              EVP_PKEY_PUBLIC_KEY,
                              params) != 1 ||
            raw == nullptr)
        {
            ERR_clear_error();
            return nullptr;
        }
        return EvpPkeyPtr(raw);
    }
    if (key.kty == 3 && key.algorithm == -257)
    {
        std::vector<unsigned char> nBytes(key.n.begin(), key.n.end());
        std::vector<unsigned char> eBytes(key.e.begin(), key.e.end());
        EvpPkeyCtxPtr ctx(
            EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr));
        if (!ctx || EVP_PKEY_fromdata_init(ctx.get()) != 1)
        {
            ERR_clear_error();
            return nullptr;
        }
        OSSL_PARAM params[] = {
            OSSL_PARAM_construct_BN("n", nBytes.data(), nBytes.size()),
            OSSL_PARAM_construct_BN("e", eBytes.data(), eBytes.size()),
            OSSL_PARAM_construct_end()};
        EVP_PKEY *raw = nullptr;
        if (EVP_PKEY_fromdata(ctx.get(),
                              &raw,
                              EVP_PKEY_PUBLIC_KEY,
                              params) != 1 ||
            raw == nullptr)
        {
            ERR_clear_error();
            return nullptr;
        }
        return EvpPkeyPtr(raw);
    }
    return nullptr;
}
#else
EvpPkeyPtr coseToEvp(const CosePublicKey &) noexcept
{
    return nullptr;
}
#endif

using EvpPkeySharedPtr = std::shared_ptr<EVP_PKEY>;
constexpr std::size_t kMaxCachedCoseKeys = 128;

std::mutex &coseKeyCacheMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, EvpPkeySharedPtr> &coseKeyCache()
{
    static std::unordered_map<std::string, EvpPkeySharedPtr> cache;
    return cache;
}

#if OPENSSL_VERSION_MAJOR >= 3
std::optional<std::string> coseCacheKey(const CosePublicKey &key)
{
    if (key.x.size() > kMaxCoseInput || key.y.size() > kMaxCoseInput ||
        key.n.size() > kMaxCoseInput || key.e.size() > kMaxCoseInput)
        return std::nullopt;
    EvpMdCtxPtr ctx(EVP_MD_CTX_new());
    if (!ctx)
        return std::nullopt;
    if (EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    auto updateBytes = [&ctx](const void *data, std::size_t size) {
        return size == 0 || EVP_DigestUpdate(ctx.get(), data, size) == 1;
    };
    auto updateInt64 = [&updateBytes](int64_t value) {
        const uint64_t bits = static_cast<uint64_t>(value);
        unsigned char bytes[8] = {};
        for (int shift = 56; shift >= 0; shift -= 8)
        {
            bytes[(56 - shift) / 8] =
                static_cast<unsigned char>((bits >> shift) & 0xff);
        }
        return updateBytes(bytes, sizeof(bytes));
    };
    auto updateField = [&updateBytes, &updateInt64](const std::string &field) {
        return updateInt64(static_cast<int64_t>(field.size())) &&
               updateBytes(field.data(), field.size());
    };
    static constexpr char kCacheDomain[] = "drogon-webauthn-cose-evp-v1";
    unsigned char digest[EVP_MAX_MD_SIZE] = {};
    unsigned int digestLength = 0;
    if (!updateBytes(kCacheDomain, sizeof(kCacheDomain) - 1) ||
        !updateInt64(key.kty) || !updateInt64(key.algorithm) ||
        !updateInt64(key.curve) || !updateField(key.x) ||
        !updateField(key.y) || !updateField(key.n) ||
        !updateField(key.e) ||
        EVP_DigestFinal_ex(ctx.get(), digest, &digestLength) != 1 ||
        digestLength != 32)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    return std::string(reinterpret_cast<const char *>(digest),
                       digestLength);
}

EvpPkeySharedPtr coseToEvpCached(const CosePublicKey &key)
{
    const std::optional<std::string> cacheKey = coseCacheKey(key);
    if (!cacheKey)
    {
        EvpPkeyPtr parsed = coseToEvp(key);
        if (!parsed)
            return nullptr;
        return EvpPkeySharedPtr(parsed.release(), EvpPkeyDeleter{});
    }
    {
        std::lock_guard<std::mutex> lock(coseKeyCacheMutex());
        const auto found = coseKeyCache().find(*cacheKey);
        if (found != coseKeyCache().end())
            return found->second;
    }
    EvpPkeyPtr parsed = coseToEvp(key);
    if (!parsed)
        return nullptr;
    EvpPkeySharedPtr shared(parsed.release(), EvpPkeyDeleter{});
    std::lock_guard<std::mutex> lock(coseKeyCacheMutex());
    auto &cache = coseKeyCache();
    if (cache.size() >= kMaxCachedCoseKeys)
        cache.clear();
    cache.emplace(*cacheKey, shared);
    return shared;
}
#else
EvpPkeySharedPtr coseToEvpCached(const CosePublicKey &) noexcept
{
    return nullptr;
}
#endif

bool verifyCoseSignature(const CosePublicKey &key,
                         std::string_view data,
                         std::string_view signature)
{
    if (signature.empty() || signature.size() > kMaxSignatureLength)
        return false;
    // COSE ECDSA signatures are the raw concatenation of the big-endian r
    // and s values (RFC 8152 section 8.1); for ES256 (alg -7) on P-256 the
    // fixed length is 64 bytes. OpenSSL's EVP verification expects DER, so
    // convert exactly like the JWT ES256 verifier does.
    std::string derSignature;
    const unsigned char *sigData =
        reinterpret_cast<const unsigned char *>(signature.data());
    std::size_t sigLen = signature.size();
    // COSE signatures are raw r||s (64 bytes for ES256) and must be
    // converted. Non-64-byte signatures are passed through unchanged:
    // some authenticators/test vectors supply DER instead, which EVP
    // accepts directly (and rejects if malformed).
    if (key.algorithm == -7 && signature.size() == 64)
    {
        BnPtr r(BN_bin2bn(sigData, 32, nullptr));
        BnPtr s(BN_bin2bn(sigData + 32, 32, nullptr));
        EcdsaSigPtr ecdsaSig(ECDSA_SIG_new());
        if (!r || !s || !ecdsaSig ||
            ECDSA_SIG_set0(ecdsaSig.get(), r.release(), s.release()) != 1)
        {
            ERR_clear_error();
            return false;
        }
        const int derLength = i2d_ECDSA_SIG(ecdsaSig.get(), nullptr);
        if (derLength <= 0)
        {
            ERR_clear_error();
            return false;
        }
        derSignature.resize(static_cast<std::size_t>(derLength), '\0');
        unsigned char *derPtr =
            reinterpret_cast<unsigned char *>(derSignature.data());
        if (i2d_ECDSA_SIG(ecdsaSig.get(), &derPtr) != derLength)
        {
            ERR_clear_error();
            return false;
        }
        sigData = reinterpret_cast<const unsigned char *>(
            derSignature.data());
        sigLen = derSignature.size();
    }
    EvpPkeySharedPtr pkey = coseToEvpCached(key);
    if (!pkey)
        return false;
    EvpMdCtxPtr ctx(EVP_MD_CTX_new());
    if (!ctx)
        return false;
    EVP_PKEY_CTX *pctx = nullptr;
    if (EVP_DigestVerifyInit(ctx.get(), &pctx, EVP_sha256(), nullptr,
                             pkey.get()) != 1)
    {
        ERR_clear_error();
        return false;
    }
    if (key.algorithm == -257 && pctx != nullptr)
    {
        (void)EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PADDING);
        (void)EVP_PKEY_CTX_set_signature_md(pctx, EVP_sha256());
    }
    const unsigned char *dataBytes =
        reinterpret_cast<const unsigned char *>(data.data());
    if (EVP_DigestVerifyUpdate(ctx.get(), dataBytes, data.size()) != 1)
    {
        ERR_clear_error();
        return false;
    }
    const int rc = EVP_DigestVerifyFinal(ctx.get(), sigData, sigLen);
    if (rc != 1)
        ERR_clear_error();
    return rc == 1;
}

struct AuthDataInfo
{
    std::string rpIdHash;
    uint8_t flags{0};
    uint32_t signCount{0};
    bool userPresent{false};
    bool userVerified{false};
    bool backupEligible{false};
    bool backedUp{false};
    bool hasAttestedCredentialData{false};
    bool hasExtensions{false};
    std::string aaguid;
    std::string credentialId;
    std::size_t coseOffset{0};
};

bool parseAuthDataHeader(std::string_view authData,
                         AuthDataInfo &out,
                         std::string &errorOut)
{
    if (authData.size() < 37 || authData.size() > kMaxAuthDataBytes)
    {
        errorOut = "authenticatorData size is out of bounds";
        return false;
    }
    out.rpIdHash = std::string(authData.substr(0, 32));
    out.flags = static_cast<uint8_t>(authData[32]);
    out.userPresent = (out.flags & 0x01) != 0;
    out.userVerified = (out.flags & 0x04) != 0;
    out.backupEligible = (out.flags & 0x08) != 0;
    out.backedUp = (out.flags & 0x10) != 0;
    out.hasAttestedCredentialData = (out.flags & 0x40) != 0;
    out.hasExtensions = (out.flags & 0x80) != 0;
    out.signCount =
        (static_cast<uint32_t>(
             static_cast<unsigned char>(authData[33])) <<
         24) |
        (static_cast<uint32_t>(
             static_cast<unsigned char>(authData[34])) <<
         16) |
        (static_cast<uint32_t>(
             static_cast<unsigned char>(authData[35])) <<
         8) |
        static_cast<uint32_t>(static_cast<unsigned char>(authData[36]));
    if (out.backedUp && !out.backupEligible)
    {
        errorOut = "authenticator backup flags are inconsistent";
        return false;
    }
    out.coseOffset = 37;
    if (out.hasAttestedCredentialData)
    {
        if (authData.size() < 37 + 18)
        {
            errorOut = "attested credential data is truncated";
            return false;
        }
        out.aaguid = std::string(authData.substr(37, 16));
        const std::size_t idLength =
            (static_cast<std::size_t>(
                 static_cast<unsigned char>(authData[53])) <<
             8) |
            static_cast<std::size_t>(
                static_cast<unsigned char>(authData[54]));
        if (idLength == 0 || idLength > kMaxCredentialIdLength)
        {
            errorOut = "credential id length is out of bounds";
            return false;
        }
        if (authData.size() < 55 + idLength)
        {
            errorOut = "attested credential data is truncated";
            return false;
        }
        out.credentialId =
            std::string(authData.substr(55, idLength));
        out.coseOffset = 55 + idLength;
        if (out.coseOffset >= authData.size())
        {
            errorOut = "credential public key is missing";
            return false;
        }
    }
    return true;
}

bool validateAuthDataTail(std::string_view authData,
                          std::size_t offset,
                          bool hasExtensions,
                          std::string &errorOut)
{
    if (offset > authData.size())
    {
        errorOut = "authenticatorData offset is out of bounds";
        return false;
    }
    const std::string_view tail = authData.substr(offset);
    if (!hasExtensions)
    {
        if (!tail.empty())
        {
            errorOut = "authenticatorData has trailing bytes";
            return false;
        }
        return true;
    }
    if (tail.empty())
    {
        errorOut = "authenticator extensions are missing";
        return false;
    }
    CborValue extensions;
    std::size_t consumed = 0;
    if (!decodeCborPrefix(tail, extensions, consumed) ||
        consumed != tail.size())
    {
        errorOut = "authenticator extensions are malformed";
        return false;
    }
    return true;
}

bool checkCommonAuthData(const AuthDataInfo &info,
                         const std::string &rpId,
                         bool requireUserVerification,
                         std::string &errorOut)
{
    const auto expectedHash = sha256Bytes(rpId);
    if (!expectedHash)
    {
        errorOut = "failed to hash RP ID";
        return false;
    }
    if (!constantTimeEqual(info.rpIdHash, *expectedHash))
    {
        errorOut = "RP ID hash mismatch";
        return false;
    }
    if (!info.userPresent)
    {
        errorOut = "user presence flag is not set";
        return false;
    }
    if (requireUserVerification && !info.userVerified)
    {
        errorOut = "user verification flag is not set";
        return false;
    }
    return true;
}

bool verifyClientData(const std::string &clientDataJson,
                      const char *expectedType,
                      const std::string &expectedChallengeBytes,
                      const std::vector<std::string> &expectedOrigins,
                      std::string &errorOut)
{
    if (clientDataJson.empty() || clientDataJson.size() > kMaxCborInput)
    {
        errorOut = "clientDataJSON size is out of bounds";
        return false;
    }
    if (expectedChallengeBytes.empty())
    {
        errorOut = "expected challenge is not configured";
        return false;
    }
    if (expectedOrigins.empty())
    {
        errorOut = "expected origins are not configured";
        return false;
    }
    JsonValue clientData;
    std::string parseError;
    if (!JsonValue::tryParse(clientDataJson, clientData, &parseError) ||
        !clientData.isObject())
    {
        errorOut = "clientDataJSON is malformed";
        return false;
    }
    if (!clientData.isMember("type") ||
        !clientData["type"].isString() ||
        clientData["type"].asString() != expectedType)
    {
        errorOut = "clientDataJSON type mismatch";
        return false;
    }
    if (!clientData.isMember("challenge") ||
        !clientData["challenge"].isString())
    {
        errorOut = "clientDataJSON challenge is missing";
        return false;
    }
    const auto challenge = base64UrlDecodeStrict(
        clientData["challenge"].asStringView());
    if (!challenge ||
        !constantTimeEqual(*challenge, expectedChallengeBytes))
    {
        errorOut = "clientDataJSON challenge mismatch";
        return false;
    }
    if (!clientData.isMember("origin") ||
        !clientData["origin"].isString())
    {
        errorOut = "clientDataJSON origin is missing";
        return false;
    }
    const std::string origin = clientData["origin"].asString();
    if (std::find(expectedOrigins.begin(), expectedOrigins.end(), origin) ==
        expectedOrigins.end())
    {
        errorOut = "clientDataJSON origin mismatch";
        return false;
    }
    if (clientData.isMember("crossOrigin"))
    {
        const JsonValue &crossOrigin = clientData["crossOrigin"];
        if (!crossOrigin.isBool() || crossOrigin.asBool())
        {
            errorOut = "cross-origin WebAuthn use is not accepted";
            return false;
        }
    }
    return true;
}

}

std::optional<JsonValue> buildRegistrationOptions(
    const WebAuthnRegistrationOptionsParams &params) noexcept
{
    try
    {
        if (params.rp.rpId.empty() || params.rp.origins.empty() ||
            params.user.idBytes.empty() || params.user.idBytes.size() > 64 ||
            params.user.name.empty())
            return std::nullopt;
        std::string challenge = params.challengeBytes;
        if (challenge.empty())
            challenge = secureRandomBytesString(32);
        else if (challenge.size() < 16 || challenge.size() > 64)
            return std::nullopt;
        if (params.attestationPreference != "none" &&
            params.attestationPreference != "direct" &&
            params.attestationPreference != "indirect" &&
            params.attestationPreference != "enterprise")
            return std::nullopt;
        if (params.userVerification != "required" &&
            params.userVerification != "preferred" &&
            params.userVerification != "discouraged")
            return std::nullopt;
        if (params.rp.timeoutMs < 0)
            return std::nullopt;
        JsonValue options(JsonValue::Type::Object);
        JsonValue rp(JsonValue::Type::Object);
        rp["id"] = JsonValue(params.rp.rpId);
        rp["name"] = JsonValue(params.rp.rpName.empty()
                                   ? params.rp.rpId
                                   : params.rp.rpName);
        options["rp"] = rp;
        JsonValue user(JsonValue::Type::Object);
        user["id"] = JsonValue(base64UrlEncode(params.user.idBytes));
        user["name"] = JsonValue(params.user.name);
        user["displayName"] =
            JsonValue(params.user.displayName.empty()
                          ? params.user.name
                          : params.user.displayName);
        options["user"] = user;
        options["challenge"] = JsonValue(base64UrlEncode(challenge));
        JsonValue algorithms(JsonValue::Type::Array);
        for (const int64_t alg : {-7, -257})
        {
            JsonValue entry(JsonValue::Type::Object);
            entry["type"] = JsonValue("public-key");
            entry["alg"] = JsonValue(alg);
            algorithms.append(entry);
        }
        options["pubKeyCredParams"] = algorithms;
        if (params.rp.timeoutMs > 0)
            options["timeout"] = JsonValue(params.rp.timeoutMs);
        if (!params.excludeCredentialIdsB64Url.empty())
        {
            JsonValue excluded(JsonValue::Type::Array);
            for (const std::string &idText :
                 params.excludeCredentialIdsB64Url)
            {
                const auto decoded = base64UrlDecodeStrict(idText);
                if (!decoded || decoded->empty() ||
                    decoded->size() > kMaxCredentialIdLength)
                    return std::nullopt;
                JsonValue entry(JsonValue::Type::Object);
                entry["type"] = JsonValue("public-key");
                entry["id"] = JsonValue(idText);
                excluded.append(entry);
            }
            options["excludeCredentials"] = excluded;
        }
        JsonValue selection(JsonValue::Type::Object);
        selection["requireResidentKey"] =
            JsonValue(params.requireResidentKey);
        selection["userVerification"] =
            JsonValue(params.userVerification);
        options["authenticatorSelection"] = selection;
        options["attestation"] = JsonValue(params.attestationPreference);
        return options;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

std::optional<CosePublicKey> parseCosePublicKey(
    std::string_view cborBytes) noexcept
{
    try
    {
        if (cborBytes.size() > kMaxCoseInput)
            return std::nullopt;
        CborValue value;
        if (!decodeCborExactly(cborBytes, value))
            return std::nullopt;
        CosePublicKey key;
        std::string error;
        if (!parseCoseValue(value, key, error))
            return std::nullopt;
        return key;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

WebAuthnRegistrationResult verifyRegistrationAttestation(
    const WebAuthnRegistrationVerification &params) noexcept
{
    WebAuthnRegistrationResult result;
    try
    {
        auto fail = [&result](std::string error) {
            result.ok = false;
            result.error = std::move(error);
            return result;
        };
        CborValue attestationObject;
        if (!decodeCborExactly(params.attestationObjectCbor,
                               attestationObject) ||
            attestationObject.type != CborValue::Type::Map)
            return fail("attestationObject is malformed");
        const CborValue *fmtValue =
            attestationObject.findTextKey("fmt");
        const CborValue *authDataValue =
            attestationObject.findTextKey("authData");
        const CborValue *attStmtValue =
            attestationObject.findTextKey("attStmt");
        if (fmtValue == nullptr || fmtValue->type != CborValue::Type::Text ||
            authDataValue == nullptr ||
            authDataValue->type != CborValue::Type::Bytes ||
            attStmtValue == nullptr ||
            attStmtValue->type != CborValue::Type::Map)
            return fail("attestationObject fields are malformed");
        const std::string &fmt = fmtValue->stringValue;
        const std::string &authData = authDataValue->stringValue;
        if (std::find(params.allowedAttestationFormats.begin(),
                      params.allowedAttestationFormats.end(),
                      fmt) == params.allowedAttestationFormats.end())
            return fail("attestation format is not allowed");
        AuthDataInfo info;
        std::string error;
        if (!parseAuthDataHeader(authData, info, error))
            return fail(error);
        if (!info.hasAttestedCredentialData)
            return fail("attested credential data is missing");
        if (!checkCommonAuthData(info,
                                 params.rpId,
                                 params.requireUserVerification,
                                 error))
            return fail(error);
        if (!verifyClientData(params.clientDataJson,
                              "webauthn.create",
                              params.expectedChallengeBytes,
                              params.expectedOrigins,
                              error))
            return fail(error);
        const auto clientDataHash = sha256Bytes(params.clientDataJson);
        if (!clientDataHash)
            return fail("failed to hash clientDataJSON");
        CborValue coseValue;
        std::size_t coseConsumed = 0;
        if (!decodeCborPrefix(
                std::string_view(authData).substr(info.coseOffset),
                coseValue,
                coseConsumed))
            return fail("credential public key CBOR is malformed");
        if (!parseCoseValue(coseValue, result.publicKey, error))
            return fail(error);
        if (!validateAuthDataTail(authData,
                                  info.coseOffset + coseConsumed,
                                  info.hasExtensions,
                                  error))
            return fail(error);
        result.credentialId = info.credentialId;
        result.credentialIdB64Url = base64UrlEncode(info.credentialId);
        result.signCount = info.signCount;
        result.userPresent = info.userPresent;
        result.userVerified = info.userVerified;
        result.backupEligible = info.backupEligible;
        result.backedUp = info.backedUp;
        result.aaguidHex = hexEncode(info.aaguid);
        result.attestationFormat = fmt;
        if (fmt == "none")
        {
            if (!attStmtValue->members.empty())
                return fail("none attestation statement must be empty");
            result.ok = true;
            return result;
        }
        if (fmt == "packed")
        {
            if (attStmtValue->findTextKey("ecdaaKeyId") != nullptr)
                return fail("packed ECDAA attestation is not supported");
            int64_t alg = 0;
            const CborValue *algValue =
                attStmtValue->findTextKey("alg");
            const CborValue *sigValue =
                attStmtValue->findTextKey("sig");
            if (algValue == nullptr || !algValue->asInt64(alg) ||
                sigValue == nullptr ||
                sigValue->type != CborValue::Type::Bytes)
                return fail("packed attestation statement is malformed");
            const CborValue *x5cValue =
                attStmtValue->findTextKey("x5c");
            if (x5cValue != nullptr)
            {
                if (!params.x5cVerifier)
                {
                    return fail(
                        "packed x5c attestation requires a verifier");
                }
                if (x5cValue->type != CborValue::Type::Array ||
                    x5cValue->items.empty())
                    return fail("packed x5c chain is malformed");
                WebAuthnX5cContext context;
                context.authData = authData;
                context.clientDataHash = *clientDataHash;
                context.alg = alg;
                context.signature = sigValue->stringValue;
                context.credentialPublicKey = result.publicKey;
                for (const CborValue &cert : x5cValue->items)
                {
                    if (cert.type != CborValue::Type::Bytes)
                        return fail("packed x5c chain is malformed");
                    context.certificateChainDer.push_back(
                        cert.stringValue);
                }
                if (!params.x5cVerifier(context))
                    return fail("packed x5c attestation was rejected");
                result.attestationVerifiedViaCallback = true;
                result.ok = true;
                return result;
            }
            if (alg != result.publicKey.algorithm)
                return fail("packed attestation algorithm mismatch");
            std::string signedData = authData;
            signedData.append(*clientDataHash);
            if (!verifyCoseSignature(result.publicKey,
                                     signedData,
                                     sigValue->stringValue))
                return fail("packed self-attestation signature failed");
            result.selfAttestationVerified = true;
            result.ok = true;
            return result;
        }
        return fail("attestation format is not supported");
    }
    catch (...)
    {
        WebAuthnRegistrationResult failed;
        failed.error = "attestation verification failed";
        return failed;
    }
}

WebAuthnAssertionResult verifyWebAuthnAssertion(
    const WebAuthnAssertionVerification &params) noexcept
{
    WebAuthnAssertionResult result;
    try
    {
        auto fail = [&result](std::string error) {
            result.ok = false;
            result.error = std::move(error);
            return result;
        };
        if (params.publicKey.empty())
            return fail("credential public key is missing");
        AuthDataInfo info;
        std::string error;
        if (!parseAuthDataHeader(params.authenticatorData, info, error))
            return fail(error);
        if (info.hasAttestedCredentialData)
            return fail("assertion contains attested credential data");
        if (!validateAuthDataTail(params.authenticatorData,
                                  info.coseOffset,
                                  info.hasExtensions,
                                  error))
            return fail(error);
        if (!checkCommonAuthData(info,
                                 params.rpId,
                                 params.requireUserVerification,
                                 error))
            return fail(error);
        if (!verifyClientData(params.clientDataJson,
                              "webauthn.get",
                              params.expectedChallengeBytes,
                              params.expectedOrigins,
                              error))
            return fail(error);
        const auto clientDataHash = sha256Bytes(params.clientDataJson);
        if (!clientDataHash)
            return fail("failed to hash clientDataJSON");
        std::string signedData = params.authenticatorData;
        signedData.append(*clientDataHash);
        if (!verifyCoseSignature(params.publicKey,
                                 signedData,
                                 params.signature))
            return fail("assertion signature verification failed");
        if ((info.signCount != 0 || params.storedSignCount != 0) &&
            info.signCount <= params.storedSignCount)
            return fail("signature counter did not increase");
        result.signCount = info.signCount;
        result.userPresent = info.userPresent;
        result.userVerified = info.userVerified;
        result.backupEligible = info.backupEligible;
        result.backedUp = info.backedUp;
        result.ok = true;
        return result;
    }
    catch (...)
    {
        WebAuthnAssertionResult failed;
        failed.error = "assertion verification failed";
        return failed;
    }
}

void InMemoryWebAuthnCredentialStore::put(
    std::string credentialIdBytes,
    CosePublicKey publicKey,
    uint32_t signCount)
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_[std::move(credentialIdBytes)] =
        Entry{std::move(publicKey), signCount};
}

std::optional<CosePublicKey> InMemoryWebAuthnCredentialStore::findPublicKey(
    std::string_view credentialIdBytes) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = entries_.find(std::string(credentialIdBytes));
    if (found == entries_.end())
        return std::nullopt;
    return found->second.publicKey;
}

uint32_t InMemoryWebAuthnCredentialStore::storedSignCount(
    std::string_view credentialIdBytes) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = entries_.find(std::string(credentialIdBytes));
    if (found == entries_.end())
        return 0;
    return found->second.signCount;
}

bool InMemoryWebAuthnCredentialStore::updateSignCount(
    std::string_view credentialIdBytes,
    uint32_t signCount)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = entries_.find(std::string(credentialIdBytes));
    if (found == entries_.end())
        return false;
    found->second.signCount = signCount;
    return true;
}

bool InMemoryWebAuthnCredentialStore::casSignCount(
    std::string_view credentialIdBytes,
    uint32_t expectedSignCount,
    uint32_t nextSignCount)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = entries_.find(std::string(credentialIdBytes));
    if (found == entries_.end() ||
        found->second.signCount != expectedSignCount)
        return false;
    found->second.signCount = nextSignCount;
    return true;
}

WebAuthnAssertionResult verifyAssertionWithStore(
    const WebAuthnAssertionRequest &request,
    std::string_view credentialIdBytes,
    WebAuthnCredentialStore &store) noexcept
{
    WebAuthnAssertionResult result;
    try
    {
        if (credentialIdBytes.empty())
        {
            result.error = "credential id is missing";
            return result;
        }
        const auto publicKey = store.findPublicKey(credentialIdBytes);
        if (!publicKey)
        {
            result.error = "credential is not registered";
            return result;
        }
        WebAuthnAssertionVerification params;
        params.rpId = request.rpId;
        params.expectedOrigins = request.expectedOrigins;
        params.expectedChallengeBytes = request.expectedChallengeBytes;
        params.clientDataJson = request.clientDataJson;
        params.authenticatorData = request.authenticatorData;
        params.signature = request.signature;
        params.publicKey = *publicKey;
        params.storedSignCount = store.storedSignCount(credentialIdBytes);
        params.requireUserVerification = request.requireUserVerification;
        result = verifyWebAuthnAssertion(params);
        if (!result)
            return result;
        const bool counterActive =
            result.signCount != 0 || params.storedSignCount != 0;
        if (counterActive &&
            !store.casSignCount(credentialIdBytes,
                                params.storedSignCount,
                                result.signCount))
        {
            result.ok = false;
            result.error = "signature counter could not be persisted";
            return result;
        }
        return result;
    }
    catch (...)
    {
        WebAuthnAssertionResult failed;
        failed.error = "assertion verification failed";
        return failed;
    }
}

}
}
