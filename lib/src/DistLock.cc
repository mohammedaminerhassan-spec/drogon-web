#include <drogon/utils/DistLock.h>
#include <drogon/config.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace drogon
{
namespace utils
{
namespace
{

void validateKey(const std::string &key)
{
    if (key.empty())
    {
        throw std::invalid_argument("DistLock: lock key must not be empty");
    }
}

void validateTtl(std::chrono::milliseconds ttl)
{
    if (ttl.count() <= 0)
    {
        throw std::invalid_argument("DistLock: ttl must be positive");
    }
}

int64_t wallNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
int64_t expiryFromNow(std::chrono::milliseconds ttl)
{
    const int64_t now = wallNowMs();
    const int64_t span = ttl.count();
    if (span > (std::numeric_limits<int64_t>::max)() - now)
    {
        return (std::numeric_limits<int64_t>::max)();
    }
    return now + span;
}

std::chrono::milliseconds jitteredSleep(std::chrono::milliseconds base)
{
    if (base.count() <= 0)
        return base;
    thread_local std::mt19937_64 rng(
        std::random_device{}() ^
        (std::hash<std::thread::id>{}(std::this_thread::get_id()) << 32));
    std::uniform_real_distribution<double> dist(0.5, 1.5);
    const double value =
        static_cast<double>(base.count()) * dist(rng);
    const int64_t ms = static_cast<int64_t>(value);
    return std::chrono::milliseconds(ms < 1 ? 1 : ms);
}

#ifndef USE_REDIS
[[noreturn]] void throwRedisUnavailable()
{
    throw nosql::RedisException(
        nosql::RedisErrorCode::kInternalError,
        "RedisDistLock: drogon was built without Redis support "
        "(USE_REDIS is undefined); rebuild with hiredis / "
        "BUILD_REDIS=ON to use RedisDistLock");
}
#endif

#ifdef USE_REDIS
std::string redisLockKey(const std::string &key)
{
    std::string result;
    result.append("drogon:distlock:{");
    result.append(key);
    result.push_back('}');
    return result;
}

std::string redisFenceKey(const std::string &key)
{
    std::string result;
    result.append("drogon:distlock:{");
    result.append(key);
    result.append("}:fence");
    return result;
}
constexpr const char *kRedisAcquireScript =
    "if redis.call('SET', KEYS[1], ARGV[1], 'NX', 'PX', ARGV[2]) then "
    "return redis.call('INCR', KEYS[2]) else return -1 end";
constexpr const char *kRedisUnlockScript =
    "if redis.call('GET', KEYS[1]) == ARGV[1] then "
    "return redis.call('DEL', KEYS[1]) else return 0 end";
constexpr const char *kRedisExtendScript =
    "if redis.call('GET', KEYS[1]) == ARGV[1] then "
    "return redis.call('PEXPIRE', KEYS[1], ARGV[2]) else return 0 end";
int64_t redisScriptReplyToInt(const nosql::RedisResult &result)
{
    if (result.isNil())
    {
        return -1;
    }
    if (result.type() == nosql::RedisResultType::kInteger)
    {
        return result.asInteger();
    }
    std::string message{"RedisDistLock: unexpected reply to lock script: "};
    message.append(result.getStringForDisplaying());
    throw nosql::RedisException(nosql::RedisErrorCode::kRedisError,
                                std::move(message));
}

#endif
constexpr int64_t kPgHashSeed = 20261212;
constexpr const char *kPgFenceSequence = "drogon_dist_lock_fence";
std::string pgTryLockSql()
{
    std::string sql{"SELECT pg_try_advisory_lock(hashtextextended($1, "};
    sql.append(std::to_string(kPgHashSeed));
    sql.append(")) AS locked");
    return sql;
}

std::string pgUnlockSql()
{
    std::string sql{"SELECT pg_advisory_unlock(hashtextextended($1, "};
    sql.append(std::to_string(kPgHashSeed));
    sql.append(")) AS unlocked");
    return sql;
}
std::string pgLivenessSql()
{
    std::string sql{
        "SELECT pg_backend_pid() AS pid, "
        "(SELECT count(*) FROM pg_locks "
        "WHERE locktype = 'advisory' AND granted "
        "AND pid = pg_backend_pid() "
        "AND classid::bigint = ((k.v >> 32) & 4294967295) "
        "AND objid::bigint = (k.v & 4294967295)) AS lock_count "
        "FROM (SELECT hashtextextended($1, "};
    sql.append(std::to_string(kPgHashSeed));
    sql.append(") AS v) AS k");
    return sql;
}

const char *pgNextFenceSql()
{
    return "SELECT nextval('drogon_dist_lock_fence') AS fence";
}

const char *pgCreateFenceSequenceSql()
{
    return "CREATE SEQUENCE IF NOT EXISTS drogon_dist_lock_fence "
           "AS bigint START WITH 1 INCREMENT BY 1 NO CYCLE CACHE 1";
}

}

std::optional<LockToken> DistLock::acquire(
    const std::string &key,
    std::chrono::milliseconds ttl,
    std::chrono::milliseconds waitTimeout)
{
    validateKey(key);
    validateTtl(ttl);
    if (waitTimeout.count() < 0)
    {
        throw std::invalid_argument(
            "DistLock::acquire: waitTimeout must not be negative");
    }

    const std::chrono::milliseconds kInitialBackoff{5};
    const std::chrono::milliseconds kMaxBackoff{250};
    const auto deadline = std::chrono::steady_clock::now() + waitTimeout;
    std::chrono::milliseconds backoff = kInitialBackoff;
    const std::string ownerToken = getSecureTokenHex(16);
    for (;;)
    {
        auto token = tryLockWithOwnerToken(key, ttl, ownerToken);
        if (token.has_value())
        {
            return token;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
        {
            return std::nullopt;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - now);
        auto sleepFor = jitteredSleep((std::min)(backoff, remaining));
        if (sleepFor > remaining)
            sleepFor = remaining;
        if (sleepFor.count() > 0)
            std::this_thread::sleep_for(sleepFor);
        backoff = (std::min)(backoff * 2, kMaxBackoff);
    }
}
RedisDistLock::RedisDistLock(nosql::RedisClientPtr client)
    : client_(std::move(client))
{
    if (!client_)
    {
        throw std::invalid_argument("RedisDistLock: RedisClientPtr is null");
    }
}

std::optional<LockToken> RedisDistLock::tryLock(
    const std::string &key,
    std::chrono::milliseconds ttl)
{
    return tryLockWithOwnerToken(key, ttl, "");
}

std::optional<LockToken> RedisDistLock::tryLockWithOwnerToken(
    const std::string &key,
    std::chrono::milliseconds ttl,
    const std::string &ownerTokenParam)
{
    validateKey(key);
    validateTtl(ttl);
#ifndef USE_REDIS
    (void)key;
    (void)ttl;
    (void)ownerTokenParam;
    throwRedisUnavailable();
#else
    const std::string ownerToken =
        ownerTokenParam.empty() ? getSecureTokenHex(16) : ownerTokenParam;
    const std::string lockKey = redisLockKey(key);
    const std::string fenceKey = redisFenceKey(key);
    const std::string ttlMs = std::to_string(ttl.count());
    const int64_t fence = client_->execCommandSync(
        &redisScriptReplyToInt,
        "EVAL %b %d %b %b %b %b",
        kRedisAcquireScript,
        std::char_traits<char>::length(kRedisAcquireScript),
        2,
        lockKey.data(),
        lockKey.size(),
        fenceKey.data(),
        fenceKey.size(),
        ownerToken.data(),
        ownerToken.size(),
        ttlMs.data(),
        ttlMs.size());
    if (fence < 0)
    {
        return std::nullopt;
    }
    if (fence == 0)
    {
        std::string message{
            "RedisDistLock: fence counter returned 0 for key '"};
        message.append(key);
        message.append("'; the fence key is corrupted");
        throw nosql::RedisException(nosql::RedisErrorCode::kRedisError,
                                    std::move(message));
    }
    LockToken token;
    token.key = key;
    token.ownerToken = ownerToken;
    token.fencing = static_cast<uint64_t>(fence);
    token.expireAtMs = expiryFromNow(ttl);
    return token;
#endif
}

bool RedisDistLock::unlock(const LockToken &token)
{
#ifndef USE_REDIS
    (void)token;
    throwRedisUnavailable();
#else
    if (!token.valid())
    {
        LOG_WARN << "RedisDistLock::unlock called with an invalid token";
        return false;
    }
    try
    {
        const std::string lockKey = redisLockKey(token.key);
        const int64_t deleted = client_->execCommandSync(
            &redisScriptReplyToInt,
            "EVAL %b %d %b %b",
            kRedisUnlockScript,
            std::char_traits<char>::length(kRedisUnlockScript),
            1,
            lockKey.data(),
            lockKey.size(),
            token.ownerToken.data(),
            token.ownerToken.size());
        if (deleted != 1)
        {
            LOG_WARN << "RedisDistLock::unlock: lock '" << token.key
                     << "' is no longer owned by this token "
                        "(already released or lease expired)";
            return false;
        }
        return true;
    }
    catch (const nosql::RedisException &e)
    {
        LOG_ERROR << "RedisDistLock::unlock failed for key '" << token.key
                  << "': " << e.what();
        return false;
    }
#endif
}

bool RedisDistLock::extend(LockToken &token, std::chrono::milliseconds ttl)
{
    validateTtl(ttl);
#ifndef USE_REDIS
    (void)token;
    (void)ttl;
    throwRedisUnavailable();
#else
    if (!token.valid())
    {
        LOG_WARN << "RedisDistLock::extend called with an invalid token";
        return false;
    }
    try
    {
        const std::string lockKey = redisLockKey(token.key);
        const std::string ttlMs = std::to_string(ttl.count());
        const int64_t renewed = client_->execCommandSync(
            &redisScriptReplyToInt,
            "EVAL %b %d %b %b %b",
            kRedisExtendScript,
            std::char_traits<char>::length(kRedisExtendScript),
            1,
            lockKey.data(),
            lockKey.size(),
            token.ownerToken.data(),
            token.ownerToken.size(),
            ttlMs.data(),
            ttlMs.size());
        if (renewed != 1)
        {
            LOG_WARN << "RedisDistLock::extend: lock '" << token.key
                     << "' is no longer owned by this token "
                        "(already released or lease expired)";
            return false;
        }
        token.expireAtMs = expiryFromNow(ttl);
        return true;
    }
    catch (const nosql::RedisException &e)
    {
        LOG_ERROR << "RedisDistLock::extend failed for key '" << token.key
                  << "': " << e.what();
        return false;
    }
#endif
}

bool RedisDistLock::isHeld(const LockToken &token)
{
#ifndef USE_REDIS
    (void)token;
    throwRedisUnavailable();
#else
    if (!token.valid())
    {
        return false;
    }
    try
    {
        const std::string lockKey = redisLockKey(token.key);
        const std::string ownerToken = token.ownerToken;
        return client_->execCommandSync(
            [&ownerToken](const nosql::RedisResult &result) {
                if (result.isNil())
                {
                    return false;
                }
                if (result.type() == nosql::RedisResultType::kString)
                {
                    return constantTimeEqual(result.asString(), ownerToken);
                }
                std::string message{
                    "RedisDistLock: unexpected reply to GET: "};
                message.append(result.getStringForDisplaying());
                throw nosql::RedisException(
                    nosql::RedisErrorCode::kRedisError,
                    std::move(message));
            },
            "GET %b",
            lockKey.data(),
            lockKey.size());
    }
    catch (const nosql::RedisException &e)
    {
        LOG_ERROR << "RedisDistLock::isHeld failed for key '" << token.key
                  << "': " << e.what();
        return false;
    }
#endif
}
PgDistLock::PgDistLock(std::string connInfo)
{
#if USE_POSTGRESQL
    if (connInfo.empty())
    {
        throw std::invalid_argument(
            "PgDistLock: connection info string is empty");
    }
    client_ = orm::DbClient::newPgClient(connInfo, 1);
#else
    (void)connInfo;
    throw orm::FeatureNotSupported(
        "PgDistLock: drogon was built without PostgreSQL support "
        "(USE_POSTGRESQL=0)");
#endif
}

PgDistLock::~PgDistLock()
{
    try
    {
        if (client_)
        {
            client_->closeAll();
        }
    }
    catch (...)
    {
    }
}

void PgDistLock::ensureFencingSequence()
{
    std::lock_guard<std::mutex> lock(mutex_);
    ensureFencingSequenceLocked();
}

void PgDistLock::ensureFencingSequenceLocked()
{
    if (fenceReady_)
    {
        return;
    }
    if (!client_)
    {
        throw orm::FeatureNotSupported(
            "PgDistLock: PostgreSQL support is not available in this "
            "build");
    }
    try
    {
        client_->execSqlSync(pgCreateFenceSequenceSql());
    }
    catch (const orm::DrogonDbException &)
    {
        std::string checkSql{"SELECT to_regclass('"};
        checkSql.append(kPgFenceSequence);
        checkSql.append("') AS reg");
        orm::Result check = client_->execSqlSync(checkSql);
        if (check.empty() || check[0]["reg"].isNull())
        {
            throw;
        }
    }
    fenceReady_ = true;
}

int64_t PgDistLock::currentBackendPidLocked()
{
    orm::Result result =
        client_->execSqlSync("SELECT pg_backend_pid() AS pid");
    if (result.empty())
    {
        throw orm::InternalError(
            "PgDistLock: empty result for pg_backend_pid()");
    }
    return result[0]["pid"].as<long long>();
}

void PgDistLock::forgetSessionEverywhereLocked()
{
    held_.clear();
}

bool PgDistLock::sessionStillHoldsLocked(const std::string &key, bool &lost)
{
    lost = false;
    try
    {
        orm::Result result = client_->execSqlSync(pgLivenessSql(), key);
        if (result.empty())
        {
            throw orm::InternalError(
                "PgDistLock: empty result for liveness probe");
        }
        const int64_t pid = result[0]["pid"].as<long long>();
        const long long lockCount =
            result[0]["lock_count"].as<long long>();
        auto it = held_.find(key);
        const int64_t expectedPid =
            (it == held_.end() ? backendPid_ : it->second.backendPid);
        if (expectedPid != 0 && pid != expectedPid)
        {
            LOG_ERROR << "PgDistLock: backend session changed (pid "
                      << expectedPid << " -> " << pid
                      << "); all session advisory locks were lost";
            forgetSessionEverywhereLocked();
            backendPid_ = pid;
            lost = true;
            return false;
        }
        backendPid_ = pid;
        if (lockCount == 0)
        {
            LOG_ERROR << "PgDistLock: session no longer holds advisory "
                         "lock for key '"
                      << key << "'";
            held_.erase(key);
            lost = true;
            return false;
        }
        return true;
    }
    catch (const orm::DrogonDbException &e)
    {
        LOG_ERROR << "PgDistLock: liveness probe failed for key '" << key
                  << "': " << e.base().what();
        return false;
    }
}

std::optional<LockToken> PgDistLock::tryLock(const std::string &key,
                                             std::chrono::milliseconds ttl)
{
    return tryLockWithOwnerToken(key, ttl, "");
}

std::optional<LockToken> PgDistLock::tryLockWithOwnerToken(
    const std::string &key,
    std::chrono::milliseconds ttl,
    const std::string &ownerTokenParam)
{
    validateKey(key);
    validateTtl(ttl);
    std::lock_guard<std::mutex> lock(mutex_);
    if (!client_)
    {
        throw orm::FeatureNotSupported(
            "PgDistLock: PostgreSQL support is not available in this "
            "build");
    }
    ensureFencingSequenceLocked();

    const std::string ownerToken =
        ownerTokenParam.empty() ? getSecureTokenHex(16) : ownerTokenParam;
    // pg_try_advisory_lock is session-reentrant: the same session can lock
    // the same key any number of times. Without this check a second token
    // in the same session would silently "acquire" a key that held_ tracks
    // under a different owner, orphaning the first holder (its unlock would
    // then fail the token comparison and the session lock count would stay
    // elevated). Fail closed: report the key unavailable until the tracked
    // holder releases it or a liveness probe (extend/isHeld) clears a stale
    // entry.
    {
        auto existing = held_.find(key);
        if (existing != held_.end() &&
            existing->second.ownerToken != ownerToken)
        {
            return std::nullopt;
        }
    }
    orm::Result lockResult = client_->execSqlSync(pgTryLockSql(), key);
    if (lockResult.empty())
    {
        throw orm::InternalError(
            "PgDistLock: empty result for pg_try_advisory_lock");
    }
    if (!lockResult[0]["locked"].as<bool>())
    {
        return std::nullopt;
    }
    uint64_t fence = 0;
    int64_t pid = 0;
    try
    {
        orm::Result fenceResult = client_->execSqlSync(pgNextFenceSql());
        if (fenceResult.empty())
        {
            throw orm::InternalError(
                "PgDistLock: empty result for fence nextval");
        }
        const long long fenceValue =
            fenceResult[0]["fence"].as<long long>();
        if (fenceValue <= 0)
        {
            throw orm::InternalError(
                "PgDistLock: fence sequence returned a non-positive "
                "value");
        }
        fence = static_cast<uint64_t>(fenceValue);
        pid = currentBackendPidLocked();
    }
    catch (...)
    {
        try
        {
            client_->execSqlSync(pgUnlockSql(), key);
        }
        catch (...)
        {
        }
        throw;
    }

    if (backendPid_ != 0 && pid != backendPid_)
    {
        LOG_ERROR << "PgDistLock: backend session changed (pid "
                  << backendPid_ << " -> " << pid
                  << "); earlier session advisory locks were lost";
        forgetSessionEverywhereLocked();
    }
    backendPid_ = pid;

    HeldInfo info;
    info.ownerToken = ownerToken;
    info.fencing = fence;
    info.expireAtMs = expiryFromNow(ttl);
    auto existing = held_.find(key);
    info.holdCount =
        (existing == held_.end() ? 1 : existing->second.holdCount + 1);
    info.backendPid = pid;
    held_[key] = info;

    LockToken token;
    token.key = key;
    token.ownerToken = ownerToken;
    token.fencing = fence;
    token.expireAtMs = info.expireAtMs;
    return token;
}

bool PgDistLock::unlock(const LockToken &token)
{
    if (!token.valid())
    {
        LOG_WARN << "PgDistLock::unlock called with an invalid token";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!client_)
    {
        LOG_ERROR << "PgDistLock::unlock: PostgreSQL support is not "
                     "available in this build";
        return false;
    }
    auto it = held_.find(token.key);
    if (it == held_.end() || it->second.ownerToken != token.ownerToken)
    {
        LOG_ERROR << "PgDistLock::unlock: token does not match the "
                     "lock currently tracked for key '"
                  << token.key
                  << "'; nothing was unlocked (stale or foreign token)";
        return false;
    }
    bool unlocked = false;
    try
    {
        orm::Result result = client_->execSqlSync(pgUnlockSql(), token.key);
        if (result.empty())
        {
            throw orm::InternalError(
                "PgDistLock: empty result for pg_advisory_unlock");
        }
        unlocked = result[0]["unlocked"].as<bool>();
    }
    catch (const orm::DrogonDbException &e)
    {
        LOG_ERROR << "PgDistLock::unlock failed for key '" << token.key
                  << "': " << e.base().what();
        held_.erase(it);
        return false;
    }
    if (!unlocked)
    {
        LOG_ERROR << "PgDistLock::unlock: pg_advisory_unlock reported "
                     "the lock is not held by this session for key '"
                  << token.key << "'; the lock was lost";
        held_.erase(it);
        return false;
    }
    if (--it->second.holdCount <= 0)
    {
        held_.erase(it);
    }
    return true;
}

bool PgDistLock::extend(LockToken &token, std::chrono::milliseconds ttl)
{
    validateTtl(ttl);
    if (!token.valid())
    {
        LOG_WARN << "PgDistLock::extend called with an invalid token";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!client_)
    {
        LOG_ERROR << "PgDistLock::extend: PostgreSQL support is not "
                     "available in this build";
        return false;
    }
    auto it = held_.find(token.key);
    if (it == held_.end() || it->second.ownerToken != token.ownerToken)
    {
        LOG_WARN << "PgDistLock::extend: token does not match the lock "
                    "currently tracked for key '"
                 << token.key << "'";
        return false;
    }
    // Best-effort TTL: PostgreSQL advisory locks are session-scoped and
    // have no server-side expiry, so a lapsed lease must not be extended.
    // Release every reentrant level we track, forget the key so it can be
    // acquired again, and report failure. (A crashed holder's lock still
    // persists until its DB session ends - inherent to advisory locks.)
    if (it->second.expireAtMs > 0 && wallNowMs() >= it->second.expireAtMs)
    {
        LOG_WARN << "PgDistLock::extend: lease for key '" << token.key
                 << "' has lapsed; releasing the session lock";
        const int levels = it->second.holdCount > 0 ? it->second.holdCount : 1;
        for (int level = 0; level < levels; ++level)
        {
            try
            {
                client_->execSqlSync(pgUnlockSql(), token.key);
            }
            catch (const orm::DrogonDbException &e)
            {
                LOG_ERROR << "PgDistLock::extend: failed to release lapsed "
                             "lease level for key '"
                          << token.key << "': " << e.base().what();
                break;
            }
        }
        held_.erase(it);
        return false;
    }
    bool lost = false;
    if (!sessionStillHoldsLocked(token.key, lost))
    {
        return false;
    }
    it = held_.find(token.key);
    if (it == held_.end())
    {
        return false;
    }
    it->second.expireAtMs = expiryFromNow(ttl);
    token.expireAtMs = it->second.expireAtMs;
    return true;
}

bool PgDistLock::isHeld(const LockToken &token)
{
    if (!token.valid())
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!client_)
    {
        LOG_ERROR << "PgDistLock::isHeld: PostgreSQL support is not "
                     "available in this build";
        return false;
    }
    auto it = held_.find(token.key);
    if (it == held_.end() || it->second.ownerToken != token.ownerToken)
    {
        return false;
    }
    // Best-effort TTL: a lapsed lease is reported as not held (read-only
    // check; no mutation). The underlying session lock may persist until
    // the owner's unlock()/extend() or session end cleans it up.
    if (it->second.expireAtMs > 0 && wallNowMs() >= it->second.expireAtMs)
    {
        return false;
    }
    bool lost = false;
    return sessionStillHoldsLocked(token.key, lost);
}

}
}
