#include <drogon/utils/DistLock.h>
#include <drogon/config.h>
#include <drogon/utils/Utilities.h>
#include <trantor/utils/Logger.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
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

// Wall-clock deadline now + ttl, saturated instead of overflowing.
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

// Atomic acquire: SET NX PX, then INCR the fence counter, in one Lua
// script so the two steps cannot be interleaved with lease expiry and
// a competing acquire. Returns the fence value, or -1 when the lock
// key already exists. KEYS[1] is the lock key, KEYS[2] the fence key
// (same hash tag, hence same Cluster slot). ARGV[1] owner token,
// ARGV[2] PX milliseconds.
constexpr const char *kRedisAcquireScript =
    "if redis.call('SET', KEYS[1], ARGV[1], 'NX', 'PX', ARGV[2]) then "
    "return redis.call('INCR', KEYS[2]) else return -1 end";

// Atomic compare-and-delete release. Returns 1 when deleted.
constexpr const char *kRedisUnlockScript =
    "if redis.call('GET', KEYS[1]) == ARGV[1] then "
    "return redis.call('DEL', KEYS[1]) else return 0 end";

// Atomic compare-and-pexpire renewal. Returns 1 when renewed.
constexpr const char *kRedisExtendScript =
    "if redis.call('GET', KEYS[1]) == ARGV[1] then "
    "return redis.call('PEXPIRE', KEYS[1], ARGV[2]) else return 0 end";

// Shared reply handling for the integer-returning scripts above. A
// nil reply is mapped to -1 (not acquired / not renewed); anything
// else unexpected is a backend error and throws RedisException, which
// execCommandSync surfaces to the caller.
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

#endif  // USE_REDIS

// Fixed seed for hashtextextended. It namespaces this module away
// from other advisory-lock users that hash with seed 0.
constexpr int64_t kPgHashSeed = 20261212;
constexpr const char *kPgFenceSequence = "drogon_dist_lock_fence";

// The logical key is always sent as the $1 text parameter; the seed
// is a compile-time constant embedded in the SQL text. No user input
// is ever concatenated into these statements.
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

// Session liveness probe for one logical key. For the single-bigint
// advisory form PostgreSQL displays the high 32 bits of the key in
// pg_locks.classid and the low 32 bits in pg_locks.objid, so the
// count below matches exactly the locks the current backend holds
// under hashtextextended(key, seed). objsubid is deliberately not
// filtered: it only distinguishes the bigint form from the two-int
// form, and this module never mixes the forms.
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

}  // namespace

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
    for (;;)
    {
        auto token = tryLock(key, ttl);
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
        std::this_thread::sleep_for((std::min)(backoff, remaining));
        backoff = (std::min)(backoff * 2, kMaxBackoff);
    }
}

// ---------------------------------------------------------------------
// RedisDistLock
// ---------------------------------------------------------------------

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
    validateKey(key);
    validateTtl(ttl);
#ifndef USE_REDIS
    (void)key;
    (void)ttl;
    throwRedisUnavailable();
#else
    // getSecureTokenHex throws std::runtime_error when the CSPRNG
    // fails; that propagates to the caller as-is.
    const std::string ownerToken = getSecureTokenHex(16);
    const std::string lockKey = redisLockKey(key);
    const std::string fenceKey = redisFenceKey(key);
    const std::string ttlMs = std::to_string(ttl.count());

    // hiredis format: %b takes (char *, size_t) and is binary safe,
    // so keys and tokens never need escaping. execCommandSync blocks
    // until the reply arrives (the RedisClient runs its own loop
    // threads); backend failures surface as RedisException.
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

// ---------------------------------------------------------------------
// PgDistLock
// ---------------------------------------------------------------------

PgDistLock::PgDistLock(std::string connInfo)
{
#if USE_POSTGRESQL
    if (connInfo.empty())
    {
        throw std::invalid_argument(
            "PgDistLock: connection info string is empty");
    }
    // connNum 1 is load-bearing: session advisory locks belong to one
    // backend session, so this instance must own exactly one physical
    // connection and use it for nothing else.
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
            // Ending the session releases every session advisory lock
            // it holds; per-key unlock round trips are unnecessary
            // during teardown.
            client_->closeAll();
        }
    }
    catch (...)
    {
        // Destructor must not throw; the session still ends with the
        // client, releasing the locks server-side.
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
        // CREATE SEQUENCE IF NOT EXISTS can lose a race against a
        // concurrent creator (duplicate-object error). Absorb exactly
        // that case: if the sequence exists now, setup is done;
        // otherwise rethrow the original error.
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
    // A new backend session holds none of the advisory locks taken by
    // the previous one. Local bookkeeping must not claim otherwise.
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
            // The connection was re-established: the old session and
            // all of its advisory locks are gone.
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
        // Transient/unknown failure: report not-held (fail closed)
        // but keep the bookkeeping; a later definitive probe decides.
        LOG_ERROR << "PgDistLock: liveness probe failed for key '" << key
                  << "': " << e.base().what();
        return false;
    }
}

std::optional<LockToken> PgDistLock::tryLock(const std::string &key,
                                             std::chrono::milliseconds ttl)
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

    const std::string ownerToken = getSecureTokenHex(16);
    orm::Result lockResult = client_->execSqlSync(pgTryLockSql(), key);
    if (lockResult.empty())
    {
        throw orm::InternalError(
            "PgDistLock: empty result for pg_try_advisory_lock");
    }
    if (!lockResult[0]["locked"].as<bool>())
    {
        // Held by another session. No fence value is consumed.
        return std::nullopt;
    }

    // From here on this session holds the advisory lock. Any failure
    // must release it again before propagating, otherwise the session
    // would leak a lock for which no token was ever issued.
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
            // Best effort rollback; the original exception wins.
        }
        throw;
    }

    if (backendPid_ != 0 && pid != backendPid_)
    {
        // Reconnected since earlier acquisitions: those session locks
        // are gone even though the local map still lists them.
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
        // The server session does not hold this lock (for example the
        // connection was re-established). The lock is lost, not held.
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
    // PostgreSQL session advisory locks do not expire, so extend is a
    // pure liveness check on the same session (see header). Calling
    // pg_try_advisory_lock again here would wrongly succeed
    // reentrantly and change the hold count, masking a lost session.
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
    bool lost = false;
    return sessionStillHoldsLocked(token.key, lost);
}

}  // namespace utils
}  // namespace drogon
