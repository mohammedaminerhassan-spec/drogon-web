#include <drogon/security/ApiKey.h>
#include <drogon/security/Crypto.h>
#include <drogon/security/Jwt.h>
#include <drogon/security/SecureString.h>
#include <drogon/utils/Utilities.h>
#include <chrono>
#include <utility>

namespace drogon
{
namespace security
{
namespace
{

constexpr const char *kGenericFailure = "invalid api key";
constexpr std::size_t kKeyIdRandomBytes = 8;
constexpr std::size_t kSecretBytes = 32;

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

int64_t nowUnixSeconds() noexcept
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

ApiKeyAuthResult authFailure() noexcept
{
    ApiKeyAuthResult result;
    result.error = kGenericFailure;
    return result;
}

}

std::string apiKeyDigestHex(std::string_view secretBytes)
{
    std::string digest =
        drogon::utils::getSha256(secretBytes.data(), secretBytes.size());
    for (char &ch : digest)
    {
        if (ch >= 'A' && ch <= 'F')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return digest;
}

std::optional<std::pair<std::string, std::string>>
splitApiKeyPresented(std::string_view presentedKey) noexcept
{
    try
    {
        const std::size_t dot = presentedKey.find('.');
        if (dot == std::string_view::npos || dot == 0 ||
            presentedKey.find('.', dot + 1) != std::string_view::npos)
            return std::nullopt;
        const std::string keyId(presentedKey.substr(0, dot));
        if (keyId.size() != 3 + kKeyIdRandomBytes * 2 ||
            keyId.compare(0, 3, "ak_") != 0)
            return std::nullopt;
        for (std::size_t i = 3; i < keyId.size(); ++i)
        {
            const char ch = keyId[i];
            const bool hexDigit = (ch >= '0' && ch <= '9') ||
                                  (ch >= 'a' && ch <= 'f');
            if (!hexDigit)
                return std::nullopt;
        }
        auto secret = base64UrlDecodeStrict(presentedKey.substr(dot + 1));
        if (!secret || secret->size() != kSecretBytes)
            return std::nullopt;
        std::pair<std::string, std::string> parts{keyId, *secret};
        wipeStdString(*secret);
        return parts;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

std::optional<ApiKeyRecord> InMemoryApiKeyStore::findByKeyId(
    std::string_view keyId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = records_.find(std::string(keyId));
    if (found == records_.end())
        return std::nullopt;
    return found->second;
}

bool InMemoryApiKeyStore::put(const ApiKeyRecord &record)
{
    if (record.keyId.empty())
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    records_[record.keyId] = record;
    return true;
}

bool InMemoryApiKeyStore::remove(std::string_view keyId)
{
    std::lock_guard<std::mutex> lock(mutex_);
    return records_.erase(std::string(keyId)) > 0;
}

std::size_t InMemoryApiKeyStore::size() const noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    return records_.size();
}

ApiKeyManager::ApiKeyManager(std::shared_ptr<ApiKeyStore> store)
    : store_(std::move(store))
{
}

std::optional<std::string> ApiKeyManager::create(
    const ApiKeyCreateParams &params)
{
    try
    {
        if (!store_)
            return std::nullopt;
        ApiKeyRecord record;
        record.keyId =
            "ak_" + hexEncode(secureRandomBytesString(kKeyIdRandomBytes));
        record.ownerId = params.ownerId;
        record.tenantId = params.tenantId;
        record.scopes = params.scopes;
        record.expiresAtUnix = params.expiresAtUnix;
        const SecureString secret =
            SecureString::randomBytes(kSecretBytes);
        record.digestHex = digestHexOfSecret(secret.view());
        if (!store_->put(record))
            return std::nullopt;
        std::string presented = record.keyId;
        presented.push_back('.');
        presented.append(base64UrlEncode(secret.view()));
        return presented;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

ApiKeyAuthResult ApiKeyManager::authenticate(
    std::string_view presentedKey,
    std::string_view requiredScope) const noexcept
{
    try
    {
        // Fixed-length dummy for the miss-path constant-time compares; a
        // function-local static avoids a per-request allocation. Declared
        // inside the try so a throwing initialization is caught like any
        // other allocation failure (the function is noexcept).
        static const std::string kDummyDigest(64, '0');
        if (!store_)
            return authFailure();
        auto parts = splitApiKeyPresented(presentedKey);
        if (!parts)
        {
            (void)digestHexOfSecret(presentedKey);
            return authFailure();
        }
        const SecureString secret(parts->second);
        wipeStdString(parts->second);
        const std::string computed = digestHexOfSecret(secret.view());
        const auto record = store_->findByKeyId(parts->first);
        if (!record || record->revoked)
        {
            (void)constantTimeEqual(computed, kDummyDigest);
            return authFailure();
        }
        const int64_t now = nowUnixSeconds();
        if (record->expiresAtUnix > 0 && now >= record->expiresAtUnix)
        {
            (void)constantTimeEqual(computed, kDummyDigest);
            return authFailure();
        }
        bool usedPrevious = false;
        if (constantTimeEqual(computed, record->digestHex))
        {
            usedPrevious = false;
        }
        else if (!record->previousDigestHex.empty() &&
                 now < record->previousValidUntilUnix &&
                 constantTimeEqual(computed,
                                   record->previousDigestHex))
        {
            usedPrevious = true;
        }
        else
        {
            return authFailure();
        }
        if (!requiredScope.empty() && !record->hasScope(requiredScope))
            return authFailure();
        ApiKeyAuthResult result;
        result.ok = true;
        result.usedPrevious = usedPrevious;
        result.record = *record;
        return result;
    }
    catch (...)
    {
        return authFailure();
    }
}

std::optional<std::string> ApiKeyManager::rotate(
    std::string_view keyId, int64_t graceSeconds) noexcept
{
    try
    {
        if (!store_)
            return std::nullopt;
        // Serialize the find-modify-put sequence against concurrent
        // rotate/revoke calls on this manager.
        std::lock_guard<std::mutex> lock(opMutex_);
        auto record = store_->findByKeyId(keyId);
        if (!record || record->revoked)
            return std::nullopt;
        const SecureString secret =
            SecureString::randomBytes(kSecretBytes);
        record->previousDigestHex = record->digestHex;
        const int64_t grace = graceSeconds < 0 ? 0 : graceSeconds;
        record->previousValidUntilUnix = nowUnixSeconds() + grace;
        record->digestHex = digestHexOfSecret(secret.view());
        if (!store_->put(*record))
            return std::nullopt;
        std::string presented = record->keyId;
        presented.push_back('.');
        presented.append(base64UrlEncode(secret.view()));
        return presented;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

bool ApiKeyManager::revoke(std::string_view keyId)
{
    try
    {
        if (!store_)
            return false;
        // Serialize against rotate so a rotation cannot overwrite the
        // revoked flag (which would resurrect the key).
        std::lock_guard<std::mutex> lock(opMutex_);
        auto record = store_->findByKeyId(keyId);
        if (!record)
            return false;
        record->revoked = true;
        return store_->put(*record);
    }
    catch (...)
    {
        return false;
    }
}

std::optional<std::pair<std::string, std::string>>
ApiKeyManager::splitPresentedKey(std::string_view presentedKey) noexcept
{
    return splitApiKeyPresented(presentedKey);
}

std::string ApiKeyManager::digestHexOfSecret(std::string_view secretBytes)
{
    return apiKeyDigestHex(secretBytes);
}

}
}
