#pragma once

#include <drogon/exports.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace drogon
{
namespace security
{
struct ApiKeyRecord
{
    std::string keyId;
    std::string digestHex;
    std::string previousDigestHex;
    int64_t previousValidUntilUnix{0};
    int64_t expiresAtUnix{0};
    std::set<std::string> scopes;
    std::string ownerId;
    std::string tenantId;
    bool revoked{false};

    bool hasScope(std::string_view scope) const
    {
        return scopes.find(std::string(scope)) != scopes.end();
    }
};

struct ApiKeyAuthResult
{
    bool ok{false};
    bool usedPrevious{false};
    ApiKeyRecord record;
    std::string error;
    explicit operator bool() const noexcept
    {
        return ok;
    }
};
class ApiKeyStore
{
  public:
    virtual ~ApiKeyStore() = default;
    virtual std::optional<ApiKeyRecord> findByKeyId(
        std::string_view keyId) const = 0;
    virtual bool put(const ApiKeyRecord &record) = 0;
    virtual bool remove(std::string_view keyId) = 0;
};
class DROGON_EXPORT InMemoryApiKeyStore : public ApiKeyStore
{
  public:
    std::optional<ApiKeyRecord> findByKeyId(
        std::string_view keyId) const override;
    bool put(const ApiKeyRecord &record) override;
    bool remove(std::string_view keyId) override;
    std::size_t size() const noexcept;

  private:
    mutable std::mutex mutex_;
    std::unordered_map<std::string, ApiKeyRecord> records_;
};

struct ApiKeyCreateParams
{
    std::string ownerId;
    std::string tenantId;
    std::set<std::string> scopes;
    int64_t expiresAtUnix{0};
};
class DROGON_EXPORT ApiKeyManager
{
  public:
    explicit ApiKeyManager(std::shared_ptr<ApiKeyStore> store);
    ApiKeyManager(const ApiKeyManager &) = delete;
    ApiKeyManager &operator=(const ApiKeyManager &) = delete;
    std::optional<std::string> create(const ApiKeyCreateParams &params);
    ApiKeyAuthResult authenticate(
        std::string_view presentedKey,
        std::string_view requiredScope = {}) const noexcept;
    std::optional<std::string> rotate(
        std::string_view keyId, int64_t graceSeconds) noexcept;

    bool revoke(std::string_view keyId);

    std::shared_ptr<ApiKeyStore> store() const noexcept
    {
        return store_;
    }

  private:
    static std::optional<std::pair<std::string, std::string>>
    splitPresentedKey(std::string_view presentedKey) noexcept;
    static std::string digestHexOfSecret(std::string_view secretBytes);

    std::shared_ptr<ApiKeyStore> store_;
};
DROGON_EXPORT std::optional<std::pair<std::string, std::string>>
    splitApiKeyPresented(std::string_view presentedKey) noexcept;
DROGON_EXPORT std::string apiKeyDigestHex(std::string_view secretBytes);

}
}
