#pragma once

#include <drogon/exports.h>
#include <drogon/nosql/RedisClient.h>
#include <drogon/orm/DbClient.h>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace drogon
{
namespace utils
{
struct LockToken
{
    std::string key;
    std::string ownerToken;
    uint64_t fencing{0};
    int64_t expireAtMs{0};
    bool valid() const noexcept
    {
        return !key.empty() && !ownerToken.empty() && fencing != 0;
    }
};
class DROGON_EXPORT DistLock
{
  public:
    virtual ~DistLock() = default;

    DistLock(const DistLock &) = delete;
    DistLock &operator=(const DistLock &) = delete;
    DistLock(DistLock &&) = delete;
    DistLock &operator=(DistLock &&) = delete;
    virtual std::optional<LockToken> tryLock(
        const std::string &key, std::chrono::milliseconds ttl) = 0;
    std::optional<LockToken> acquire(const std::string &key,
                                     std::chrono::milliseconds ttl,
                                     std::chrono::milliseconds waitTimeout);
    virtual bool unlock(const LockToken &token) = 0;
    virtual bool extend(LockToken &token,
                        std::chrono::milliseconds ttl) = 0;
    virtual bool isHeld(const LockToken &token) = 0;

  protected:
    DistLock() = default;
    // Attempt one lock using a caller-supplied owner token (so
    // acquire() can generate the token once instead of per retry).
    // Default implementations ignore the token and delegate to
    // tryLock(); backends override to use it.
    virtual std::optional<LockToken> tryLockWithOwnerToken(
        const std::string &key,
        std::chrono::milliseconds ttl,
        const std::string &ownerToken)
    {
        (void)ownerToken;
        return tryLock(key, ttl);
    }
};
class DROGON_EXPORT RedisDistLock : public DistLock
{
  public:
    explicit RedisDistLock(nosql::RedisClientPtr client);
    ~RedisDistLock() override = default;

    RedisDistLock(const RedisDistLock &) = delete;
    RedisDistLock &operator=(const RedisDistLock &) = delete;
    RedisDistLock(RedisDistLock &&) = delete;
    RedisDistLock &operator=(RedisDistLock &&) = delete;

    std::optional<LockToken> tryLock(
        const std::string &key,
        std::chrono::milliseconds ttl) override;
    bool unlock(const LockToken &token) override;
    bool extend(LockToken &token, std::chrono::milliseconds ttl) override;
    bool isHeld(const LockToken &token) override;

  private:
    std::optional<LockToken> tryLockWithOwnerToken(
        const std::string &key,
        std::chrono::milliseconds ttl,
        const std::string &ownerToken) override;
    nosql::RedisClientPtr client_;
};
class DROGON_EXPORT PgDistLock : public DistLock
{
  public:
    explicit PgDistLock(std::string connInfo);
    ~PgDistLock() override;

    PgDistLock(const PgDistLock &) = delete;
    PgDistLock &operator=(const PgDistLock &) = delete;
    PgDistLock(PgDistLock &&) = delete;
    PgDistLock &operator=(PgDistLock &&) = delete;

    std::optional<LockToken> tryLock(
        const std::string &key,
        std::chrono::milliseconds ttl) override;
    bool unlock(const LockToken &token) override;
    bool extend(LockToken &token, std::chrono::milliseconds ttl) override;
    bool isHeld(const LockToken &token) override;
    void ensureFencingSequence();

  private:
    std::optional<LockToken> tryLockWithOwnerToken(
        const std::string &key,
        std::chrono::milliseconds ttl,
        const std::string &ownerToken) override;
    struct HeldInfo
    {
        std::string ownerToken;
        uint64_t fencing{0};
        int64_t expireAtMs{0};
        int holdCount{0};
        int64_t backendPid{0};
    };
    void ensureFencingSequenceLocked();
    bool sessionStillHoldsLocked(const std::string &key, bool &lost);
    void forgetSessionEverywhereLocked();
    int64_t currentBackendPidLocked();

    orm::DbClientPtr client_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, HeldInfo> held_;
    bool fenceReady_{false};
    int64_t backendPid_{0};
};

}
}
