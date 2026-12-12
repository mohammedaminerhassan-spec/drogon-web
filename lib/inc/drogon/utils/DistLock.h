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

// Distributed lock handle returned by a successful acquire.
//
// `key` is the logical lock name chosen by the caller (backend-specific
// physical keys are derived from it, see RedisDistLock / PgDistLock).
// `ownerToken` is a fresh 128-bit CSPRNG hex token
// (drogon::utils::getSecureTokenHex(16)) per acquisition; it is a bearer
// secret inside the process, never log it. `fencing` is a strictly
// increasing token issued at acquisition time: every successful acquire
// against the same backend (same Redis key space / same PostgreSQL
// database) receives a larger value than any earlier acquire. Resources
// guarded by the lock must reject writes carrying a fencing value that
// is not greater than the highest value already seen (classic fencing
// token pattern); the lock alone does not stop a paused holder whose
// lease expired underneath it. `expireAtMs` is the wall-clock epoch-ms
// deadline the holder should treat as its lease/watchdog deadline. For
// Redis it mirrors the server-side PX expiry set at acquire/extend
// time. For PostgreSQL it is advisory bookkeeping only: the server
// holds the lock until unlock or session end (see PgDistLock), so the
// Postgres deadline is enforced, if at all, by the holder itself (for
// example a watchdog that unlocks, or by fencing checks at the
// resource). Safety decisions must rely on `fencing`, not on comparing
// `expireAtMs` across machines: all server-side TTLs are relative
// durations, so clock skew between clients does not affect exclusion.
struct LockToken
{
    std::string key;
    std::string ownerToken;
    uint64_t fencing{0};
    int64_t expireAtMs{0};

    // True when this looks like a token issued by a successful acquire.
    bool valid() const noexcept
    {
        return !key.empty() && !ownerToken.empty() && fencing != 0;
    }
};

// Abstract distributed lock.
//
// `tryLock` is a single non-blocking attempt: it returns a token on
// success and std::nullopt when another owner holds the lock.
// `acquire` retries `tryLock` with backoff until `waitTimeout`
// (std::chrono::steady_clock based) elapses; waitTimeout of zero means
// exactly one attempt, equivalent to `tryLock`.
//
// `unlock(token)` releases the lock only if `token` is still the
// current owner; a stale or foreign token returns false and releases
// nothing. Return value false therefore means either "already
// released/expired" or, for PostgreSQL, "the server session no longer
// holds it"; both are logged. `extend(token, ttl)` similarly returns
// false (and does not resurrect the lock) when the caller is no longer
// the owner; on success it refreshes `token.expireAtMs`. `isHeld`
// reports whether the token is still the current owner according to
// the backend.
//
// Error contract, shared by both backends:
// - Programmer errors throw std::invalid_argument: empty key,
//   non-positive ttl, negative waitTimeout.
// - Token-state problems never throw: an invalid token passed to
//   unlock/extend/isHeld yields false.
// - Backend failures: `tryLock`/`acquire` propagate the backend
//   exception (drogon::nosql::RedisException for Redis,
//   drogon::orm::DrogonDbException subclasses for PostgreSQL, via
//   execSqlSync). `unlock`/`extend`/`isHeld` never throw for backend
//   failures: they log the error and return false, because "cannot
//   confirm ownership" must be treated by the caller as "lock lost"
//   (fail closed) and cleanup paths must stay usable. The one
//   exception is a backend that was compiled out of the build, which
//   is a configuration error and throws (see below).
//
// Blocking contract: all operations are synchronous. RedisDistLock
// blocks on RedisClient::execCommandSync and PgDistLock on
// DbClient::execSqlSync (blocking binder mode). Both clients run
// their own loop threads, so calling these methods from any thread
// other than those internal loop threads is safe; doing so from a
// request handler blocks that handler thread for the duration of the
// round trip, so prefer calling from a worker thread. Never call them
// from the loop thread that services the underlying client.
class DROGON_EXPORT DistLock
{
  public:
    virtual ~DistLock() = default;

    DistLock(const DistLock &) = delete;
    DistLock &operator=(const DistLock &) = delete;
    DistLock(DistLock &&) = delete;
    DistLock &operator=(DistLock &&) = delete;

    // Single non-blocking attempt. std::nullopt means the lock is
    // held by another owner (not an error).
    virtual std::optional<LockToken> tryLock(
        const std::string &key, std::chrono::milliseconds ttl) = 0;

    // Blocking acquire: retry tryLock until it succeeds or
    // waitTimeout elapses (then std::nullopt). Implemented once here
    // on top of tryLock with exponential backoff (5 ms doubling to a
    // 250 ms cap); the deadline uses std::chrono::steady_clock.
    std::optional<LockToken> acquire(const std::string &key,
                                     std::chrono::milliseconds ttl,
                                     std::chrono::milliseconds waitTimeout);

    // Release the lock iff `token` is still the current owner.
    virtual bool unlock(const LockToken &token) = 0;

    // Renew the lease iff `token` is still the current owner. On
    // success `token.expireAtMs` is refreshed to now + ttl. Backend
    // specifics differ (see RedisDistLock / PgDistLock).
    virtual bool extend(LockToken &token,
                        std::chrono::milliseconds ttl) = 0;

    // True iff `token` is still the current owner.
    virtual bool isHeld(const LockToken &token) = 0;

  protected:
    DistLock() = default;
};

// Redis lease lock on top of a drogon::nosql::RedisClient.
//
// Physical keys (hash-tagged so both keys land in the same Redis
// Cluster slot, which the atomic Lua scripts below require):
//   lock key:  "drogon:distlock:{" + key + "}"
//   fence key: "drogon:distlock:{" + key + "}:fence"
//
// Acquire runs ONE Lua script, so SET NX PX and the fence INCR happen
// atomically: a client that stalls between two separate round trips
// could otherwise lose its lease, watch a second client acquire, and
// then increment the fence last and wrongly appear newest. The
// failure path (lock held) consumes no fence value.
//
// Expiry is a real server-side lease (PX): the lock disappears at most
// ttl after the last acquire/extend even if the holder process dies.
// extend is a Lua GET-compare + PEXPIRE, so renewal only succeeds for
// the current owner token. unlock is a Lua GET-compare + DEL.
// isHeld is a plain GET compared (constant-time) with the owner token.
//
// Fence caveat: the fence key is created by INCR with no TTL and must
// never be deleted, expired by hand, evicted, or wiped with the lock
// database (no FLUSHALL/FLUSHDB on the lock DB; do not run maxmemory
// policies that can evict fence keys). If the fence key is lost the
// counter restarts at 1 and monotonicity is broken. Treat the Redis
// instance as lock state, not as disposable cache.
//
// Thread safety: the underlying RedisClient is thread-safe (pooled
// connections, per-call completion); RedisDistLock keeps no mutable
// state beyond the client pointer and needs no internal lock.
//
// Without Redis support (USE_REDIS undefined at drogon build time)
// this class still links: the constructor behaves normally and every
// lock operation throws drogon::nosql::RedisException with
// RedisErrorCode::kInternalError. The class is declared
// unconditionally so downstream code compiles in both configurations
// (mirrors the RedisClientSkipped / HealthCheck patterns).
class DROGON_EXPORT RedisDistLock : public DistLock
{
  public:
    // Throws std::invalid_argument when `client` is null.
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
    nosql::RedisClientPtr client_;
};

// PostgreSQL session-level advisory lock on a DEDICATED connection.
//
// The constructor builds its own DbClient with connNum = 1
// (DbClient::newPgClient(connInfo, 1)). Advisory locks are scoped to
// the backend session, so this instance owns that single session:
// never share, reset, or otherwise use the underlying client
// elsewhere, and never point two PgDistLock instances at the same
// session (there is only one session per instance by construction).
// One PgDistLock instance therefore serializes its operations with an
// internal mutex (a session executes statements serially anyway).
// The lock domain is one PostgreSQL database: every contender must
// connect to the same database (and, for the fence sequence, resolve
// names through the same search_path).
//
// Key mapping is server-side: pg_try_advisory_lock takes one bigint
// computed by hashtextextended(key, kPgSeed) on the server. Computing
// the hash on the server means clients never diverge from each other
// (there is no client-side hash to version), and a lock domain has
// exactly one server computing it. `hashtextextended` (PostgreSQL 10+)
// is the 64-bit member of the hashtext family; a 64-bit key makes
// accidental collisions between distinct logical keys negligible, at
// the price of the documented caveat that hashtext-family results are
// only guaranteed stable within a PostgreSQL version. That is safe
// here because advisory locks themselves are per-cluster state: all
// contenders are resolved by the same server.
// The seed namespaces this module away from other advisory-lock users
// hashing with seed 0.
//
// TTL semantics differ fundamentally from Redis: session advisory
// locks do NOT expire. `ttl` is an advisory contract only. The lock
// is released by unlock(), by PgDistLock destruction (session
// teardown), or by the session ending for any other reason
// (disconnect, backend termination, reconnect to a new backend).
// Correspondingly, extend() does NOT re-acquire anything (a second
// pg_try_advisory_lock on a session-held lock would succeed
// reentrantly and silently change the hold count, masking a loss).
// extend() instead verifies liveness on the same session via
// pg_locks (pid = pg_backend_pid() plus the classid/objid split of
// the bigint key) and refreshes the local expireAtMs bookkeeping.
// isHeld() is that same verification. If the connection silently
// reconnected, the backend pid changes and both report the lock lost.
// Because the server lock never times out, a forgotten unlock blocks
// contenders until the session ends; holders that need a bounded
// lease must unlock from a watchdog at their ttl deadline, and must
// still fence writes at the resource (see LockToken).
//
// Fencing: after the advisory lock is acquired, the token fence comes
// from nextval('drogon_dist_lock_fence'), a global (per-database)
// sequence created by ensureFencingSequence() with CACHE 1. The
// sequence value is taken while holding the lock, so allocation order
// matches lock hand-over order. Values are strictly increasing across
// the whole database (gaps from failed or unrelated acquisitions are
// expected and harmless; only monotonicity is promised). The
// connecting role needs CREATE on the target schema for the one-time
// sequence creation and USAGE on the sequence afterwards; no special
// privilege is needed for advisory locks themselves. tryLock calls
// ensureFencingSequence() lazily once, but deployments should call it
// explicitly at startup so DDL/permission problems surface early.
//
// Reentrancy caveat (PostgreSQL semantics): acquiring a key this same
// session already holds succeeds again (session locks are counted).
// PgDistLock tracks the newest token per key and the hold count;
// unlock only accepts the currently tracked token. Applications
// should keep at most one outstanding token per key per instance.
// tryLock on a key held by another session returns std::nullopt and
// consumes no fence value.
//
// Without PostgreSQL support (USE_POSTGRESQL=0 at drogon build time)
// the constructor throws drogon::orm::FeatureNotSupported instead of
// reaching DbClient::newPgClient, which would exit(1) in that
// configuration.
class DROGON_EXPORT PgDistLock : public DistLock
{
  public:
    // `connInfo` is a libpq connection string. Throws
    // std::invalid_argument for an empty string.
    explicit PgDistLock(std::string connInfo);
    // Best-effort session teardown: closing the dedicated client
    // ends the backend session, which releases every session advisory
    // lock it held, including keys never unlocked explicitly.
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

    // Idempotent one-time setup: CREATE SEQUENCE IF NOT EXISTS
    // drogon_dist_lock_fence ... CACHE 1. Safe to call concurrently
    // from several instances (the create-if-absent race is absorbed
    // by verifying the sequence exists afterwards). Throws
    // drogon::orm::DrogonDbException subclasses on failure.
    void ensureFencingSequence();

  private:
    struct HeldInfo
    {
        std::string ownerToken;
        uint64_t fencing{0};
        int64_t expireAtMs{0};
        int holdCount{0};
        int64_t backendPid{0};
    };

    // Helpers below require mutex_ to be held (suffix Locked) where
    // the name says so; they are only called under the lock.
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
