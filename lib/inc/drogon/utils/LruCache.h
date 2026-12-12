#pragma once

// Bounded LRU cache with entry-count and byte budgets, optional TTL,
// statistics, and an optional sharded variant for lock-contention relief.
//
// This header is self-contained (standard library only, C++20) and is
// header-only: there is no .cc to link. It intentionally does not depend
// on Trantor, the Drogon event loop, or drogon/exports.h, so it can be
// used and unit-tested standalone.
//
// Relationship to drogon::CacheMap (drogon/CacheMap.h):
//   CacheMap is an unbounded key/value store with an EventLoop-driven
//   timing wheel for active expiry and insert/erase callbacks.
//   LruCache is the opposite tool: hard bounds on entries AND bytes,
//   LRU eviction, lazy expiry on the steady clock, and no background
//   thread or event-loop coupling. Choose LruCache when memory must be
//   capped; choose CacheMap when callbacks or wheel-based expiry on an
//   EventLoop are required. Expired LruCache entries are reclaimed
//   lazily (on access, on enforcement after put/resize, or when
//   purgeExpired() is called), never by a timer thread.
//
// Core invariants (all maintained under mutex_):
//   * index_.size() == lru_.size() and bytesUsed_ == sum of entry costs.
//   * Each key appears exactly once in lru_ and once in index_.
//     The key is therefore stored twice (list node plus hash node);
//     this is the accepted memory cost of O(1) lookup plus O(1)
//     move-to-front and eviction without a second indirection layer.
//   * lru_.front() is most-recently-used, lru_.back() is least
//     recently used and is the eviction victim.
//   * earliestExpiryHint_ is either empty (no entry has a deadline)
//     or a lower bound on the earliest live deadline. It may be
//     stale-low after the hinted entry is erased or evicted; a
//     stale-low hint only causes one extra purge scan, which
//     recomputes the exact hint. It is never stale-high in a way
//     that could skip an expired entry, because it is only raised
//     by a full purge scan that recomputes it from the survivors.
//   * Public bound value 0 means unlimited. Internally unlimited is
//     stored as (std::numeric_limits<size_t>::max)() so that a
//     per-shard byte/entry slice of zero can never be confused with
//     unlimited inside the enforcement code.
//
// Cost model:
//   put() charges each entry a caller-defined cost in bytes. If no
//   cost function is supplied, a heuristic is used (see defaultCost):
//   sizeof(Key) + sizeof(Value) plus, for types exposing size(),
//   size() * sizeof(value_type) when a value_type exists, else
//   size(). The heuristic is conservative for std::string (the SSO
//   buffer is counted even for short strings) and is NOT exact for
//   custom types whose size() does not mean "elements". For any
//   workload where bytesUsed() must track real memory, supply a
//   cost function, for example:
//     [](const std::string &k, const std::string &v) {
//         return k.size() + v.size() + 64;  // payload + overhead
//     }
//     [](const std::string &k, const std::vector<char> &v) {
//         return k.size() + v.capacity() + 64;
//     }
//   The cost function receives both key and value and must be pure,
//   fast, and safe to call concurrently from multiple threads (for
//   the sharded cache, different shards may invoke it in parallel).
//   It must not throw and must not call back into the same cache.
//   In put() it is invoked before the lock is taken (on the caller
//   owned key/value copies); in withValueMutable() it is invoked
//   under the lock to re-charge the mutated entry, so the
//   must-not-reenter rule applies in all paths. Returning the same
//   cost for every entry (for example 1) turns maxBytes into a
//   second entry counter; returning 0 makes an entry free with
//   respect to the byte budget (the entry budget still applies).
//
// Expiry model:
//   The clock is std::chrono::steady_clock (monotonic, unaffected
//   by wall-clock adjustments). A TTL of 0 milliseconds means no
//   expiry. Per-entry TTL resolution in put(): an explicit
//   std::optional TTL overrides the cache-wide defaultTTL; an
//   explicit 0 disables expiry for that entry even when a default
//   TTL is set; std::nullopt (the default argument) means "use
//   defaultTTL". Negative TTLs are treated as 0 (no expiry).
//   Deadlines saturate at steady_clock::time_point::max() instead
//   of overflowing. An entry is expired when now >= deadline.
//   Expiry is lazy: get/peek/contains/withValue check only the
//   addressed entry; put/resize first purge expired entries (only
//   when over budget and the earliest-deadline hint says something
//   may have expired) before evicting live LRU entries, so expired
//   entries are always reclaimed before live ones are evicted.
//   purgeExpired() forces a full sweep and can be called
//   periodically by the owner if idle expired entries must be
//   reclaimed without traffic.
//
// Threading model:
//   One std::mutex guards all container state. get() mutates LRU
//   order (when touchOnGet is set), statistics, and lazy expiry,
//   so a shared mutex buys nothing here and is not used. Reads
//   therefore serialize against each other; use LruCacheSharded
//   when a single mutex becomes the bottleneck. Cost functions and
//   value copy constructors run as documented above; value copies
//   in get()/peek() happen under the lock (use withValue() to avoid
//   the copy). Callbacks passed to withValue* run under the lock
//   and must be short, must not block, and must not call any method
//   on the same cache instance (std::mutex is not recursive; doing
//   so deadlocks). References handed to callbacks are valid only
//   for the duration of the callback.
//   Logical constness: get/peek/contains/withValue/purgeExpired
//   are const because recency, statistics, and lazy expiry are
//   internal cache state, but they may physically erase expired
//   entries. put/erase/clear/resize and withValueMutable are
//   non-const logical mutations.
//
// Value semantics and exceptions:
//   put() copies (or moves, for the && overloads) the value into
//   the cache. get()/peek() return std::optional<Value> by value,
//   i.e. one copy of Value; for large values prefer withValue().
//   peek() is noexcept as specified: it requires a Value whose
//   copy constructor does not throw (arithmetic types, string_view,
//   shared_ptr, and similar). For a throwing-copy Value such as a
//   long std::string, bad_alloc inside peek() terminates the
//   program; use get() or withValue() there instead. If a Value
//   assignment throws during an update put(), bytesUsed() still
//   charges the previous cost until the entry is overwritten or
//   removed; the cache remains structurally valid (basic guarantee).
//   Callback exceptions from withValue* propagate to the caller
//   after the lock is released by stack unwinding;
//   withValueMutable additionally re-charges the entry cost on a
//   best-effort basis before rethrowing.
//
// Statistics:
//   hits/misses count get/peek/withValue* lookups (peek counts as a
//   lookup for statistics but never changes recency). contains()
//   and touch() count neither hits nor misses. puts counts every
//   put attempt including rejected oversized entries; insertions
//   counts only newly stored keys (not updates); evictions counts
//   entries removed to satisfy bounds by resize/put enforcement;
//   expirations counts entries removed because their deadline had
//   passed; erases counts successful explicit erase() calls;
//   rejectedOversized counts put/withValueMutable results whose
//   entry cost exceeded the byte budget and was therefore not
//   retained. clear() removes all entries without touching any
//   counter (it is neither eviction nor expiry); resetStats()
//   zeroes the cumulative counters. stats() loads the atomic
//   counters with relaxed ordering and reads entries/bytesUsed
//   under the lock, so the entry/byte gauges are coherent with
//   each other while the cumulative counters are individually
//   atomic but not transactional across fields. For the sharded
//   cache, stats() sums shards one lock at a time; the snapshot
//   may skew across shards under concurrent traffic.
//
// Sharded cache:
//   LruCacheSharded pins each key to one of N shards (N rounded up
//   to a power of two, clamped to [1, 65536]) selected by
//   hash(key) & (N - 1). There is no global lock and no cross-shard
//   promotion: eviction is shard-local LRU. The total budget is
//   split by ceiling division per shard (each shard receives
//   ceil(total / N), at least 1 when total > 0), so the aggregate
//   retained entries/bytes may exceed the nominal total by less
//   than N entries / N bytes-units in the worst case, and a hot
//   shard can evict while other shards still have room. This is
//   the standard sharded-cache trade-off and is documented here
//   rather than hidden. resize() on the sharded cache re-slices
//   and applies shard-by-shard; it is not globally atomic.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace drogon
{
namespace utils
{

template <typename Key, typename Value, typename Hash = std::hash<Key>,
          typename KeyEq = std::equal_to<Key>>
class LruCache
{
  public:
    using key_type = Key;
    using value_type = Value;
    using hasher = Hash;
    using key_equal = KeyEq;
    using Clock = std::chrono::steady_clock;
    using CostFn = std::function<std::size_t(const Key &, const Value &)>;

    // Public bound 0 means unlimited. See the file header comment.
    struct Bounds
    {
        std::size_t maxEntries{0};
        std::size_t maxBytes{0};
    };

    struct Options
    {
        std::size_t maxEntries{0};
        std::size_t maxBytes{0};
        std::chrono::milliseconds defaultTTL{0};
        bool touchOnGet{true};
        CostFn costFn{};
    };

    struct Stats
    {
        std::uint64_t hits{0};
        std::uint64_t misses{0};
        std::uint64_t puts{0};
        std::uint64_t insertions{0};
        std::uint64_t erases{0};
        std::uint64_t evictions{0};
        std::uint64_t expirations{0};
        std::uint64_t rejectedOversized{0};
        std::size_t entries{0};
        std::size_t bytesUsed{0};
        std::size_t maxEntries{0};
        std::size_t maxBytes{0};

        double hitRate() const
        {
            const std::uint64_t total = hits + misses;
            return total == 0
                       ? 0.0
                       : static_cast<double>(hits) /
                             static_cast<double>(total);
        }
    };

    LruCache() = default;

    explicit LruCache(Options options)
        : bounds_{normalizeBound(options.maxEntries),
                  normalizeBound(options.maxBytes)},
          defaultTTL_{options.defaultTTL < std::chrono::milliseconds{0}
                          ? std::chrono::milliseconds{0}
                          : options.defaultTTL},
          touchOnGet_{options.touchOnGet},
          costFn_{std::move(options.costFn)}
    {
        if (bounds_.maxEntries != unlimitedBound() &&
            bounds_.maxEntries <= (std::size_t{1} << 20))
        {
            index_.reserve(bounds_.maxEntries);
        }
    }

    LruCache(std::size_t maxEntries,
             std::size_t maxBytes,
             std::chrono::milliseconds defaultTTL =
                 std::chrono::milliseconds{0},
             bool touchOnGet = true,
             CostFn costFn = {})
        : LruCache(Options{maxEntries,
                           maxBytes,
                           defaultTTL,
                           touchOnGet,
                           std::move(costFn)})
    {
    }

    // The cache owns a mutex and atomic state; copying or moving a
    // live cache would break the index/list iterator coupling.
    LruCache(const LruCache &) = delete;
    LruCache(LruCache &&) = delete;
    LruCache &operator=(const LruCache &) = delete;
    LruCache &operator=(LruCache &&) = delete;

    // ---- put -----------------------------------------------------
    // Stores a copy of value under key, or replaces the existing
    // entry and promotes it to most-recently-used. ttl resolution:
    // explicit optional value wins, explicit 0 means never expire,
    // nullopt means use the cache defaultTTL. Returns true when the
    // entry is retained after bound enforcement. Returns false only
    // when the entry cost alone exceeds maxBytes (the entry is then
    // not retained, an existing entry under the same key is removed,
    // and rejectedOversized is incremented). If the previous entry
    // under key had already expired, it is removed as an expiration
    // and the put counts as a fresh insertion.
    bool put(const Key &key,
             const Value &value,
             std::optional<std::chrono::milliseconds> ttl = std::nullopt)
    {
        return putImpl(key, value, ttl);
    }

    bool put(const Key &key,
             Value &&value,
             std::optional<std::chrono::milliseconds> ttl = std::nullopt)
    {
        return putImpl(key, std::move(value), ttl);
    }

    bool put(Key &&key,
             Value &&value,
             std::optional<std::chrono::milliseconds> ttl = std::nullopt)
    {
        return putImpl(std::move(key), std::move(value), ttl);
    }

    bool put(Key &&key,
             const Value &value,
             std::optional<std::chrono::milliseconds> ttl = std::nullopt)
    {
        return putImpl(std::move(key), value, ttl);
    }

    // ---- get / peek ----------------------------------------------
    // get() returns a copy of the value. On a hit it promotes the
    // entry to most-recently-used when touchOnGet is set. On an
    // expired entry it removes the entry, counts an expiration and
    // a miss, and returns std::nullopt.
    std::optional<Value> get(const Key &key) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = Clock::now();
        auto it = findLiveLocked(key, now);
        if (it == lru_.end())
        {
            misses_.fetch_add(1, std::memory_order_relaxed);
            return std::nullopt;
        }
        hits_.fetch_add(1, std::memory_order_relaxed);
        if (touchOnGet_.load(std::memory_order_relaxed))
        {
            promoteLocked(it);
        }
        return it->value;
    }

    // peek() is the no-touch read: it never changes recency, but it
    // still observes (and lazily removes) expiry and counts toward
    // hit/miss statistics. It is noexcept; see the file header for
    // the nothrow precondition on Value copying (and, in practice,
    // on Key hashing and mutex locking).
    std::optional<Value> peek(const Key &key) const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = Clock::now();
        auto it = findLiveLocked(key, now);
        if (it == lru_.end())
        {
            misses_.fetch_add(1, std::memory_order_relaxed);
            return std::nullopt;
        }
        hits_.fetch_add(1, std::memory_order_relaxed);
        // Deliberately no promotion: this is the peek contract.
        return it->value;
    }

    // ---- withValue (zero-copy read under lock) -------------------
    // If key is present and live, invokes fn(const Value &) exactly
    // once while holding mutex_ and returns true; otherwise invokes
    // nothing, counts a miss (plus an expiration when the entry was
    // dead), and returns false. fn must be short, must not block,
    // must not call any method on this cache instance, and must not
    // retain the reference beyond the call. A hit promotes the
    // entry when touchOnGet is set. Exceptions from fn propagate
    // after the lock is released by unwinding.
    template <typename Fn>
    bool withValue(const Key &key, Fn &&fn) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = Clock::now();
        auto it = findLiveLocked(key, now);
        if (it == lru_.end())
        {
            misses_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        hits_.fetch_add(1, std::memory_order_relaxed);
        if (touchOnGet_.load(std::memory_order_relaxed))
        {
            promoteLocked(it);
        }
        std::invoke(std::forward<Fn>(fn), std::as_const(it->value));
        return true;
    }

    // Mutable variant of withValue(). fn receives Value & under the
    // lock under the same contract as withValue(). After fn returns
    // normally the entry cost is recomputed with the cost function
    // (or the default heuristic), bytesUsed is adjusted, and bounds
    // are enforced; if the mutated entry alone now exceeds maxBytes
    // it is removed and this returns false even though fn ran. If
    // fn throws, the cost is re-charged on a best-effort basis and
    // the exception is rethrown. The return value reports whether
    // the entry is still retained after the call.
    template <typename Fn>
    bool withValueMutable(const Key &key, Fn &&fn)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = Clock::now();
        auto it = findLiveLocked(key, now);
        if (it == lru_.end())
        {
            misses_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        hits_.fetch_add(1, std::memory_order_relaxed);
        if (touchOnGet_.load(std::memory_order_relaxed))
        {
            promoteLocked(it);
        }
        try
        {
            std::invoke(std::forward<Fn>(fn), it->value);
        }
        catch (...)
        {
            try
            {
                const std::size_t charged =
                    computeCost(it->key, it->value);
                bytesUsed_ = saturatingAdd(bytesUsed_ - it->cost, charged);
                it->cost = charged;
            }
            catch (...)
            {
                // Best effort only: keep the previous charge.
            }
            throw;
        }
        const std::size_t charged = computeCost(it->key, it->value);
        bytesUsed_ = saturatingAdd(bytesUsed_ - it->cost, charged);
        it->cost = charged;
        if (bounds_.maxBytes != unlimitedBound() &&
            charged > bounds_.maxBytes)
        {
            bytesUsed_ -= charged;
            index_.erase(it->key);
            lru_.erase(it);
            rejectedOversized_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        enforceBoundsLocked(Clock::now());
        return index_.find(key) != index_.end();
    }

    // ---- presence / recency --------------------------------------
    // contains() reports live presence (an expired entry is removed
    // and counted as an expiration). It changes no recency and
    // counts neither hit nor miss.
    bool contains(const Key &key) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return findLiveLocked(key, Clock::now()) != lru_.end();
    }

    // touch() promotes a live entry to most-recently-used regardless
    // of the touchOnGet setting, without copying the value. It
    // counts neither hit nor miss; an expired entry is removed as
    // an expiration and touch() returns false.
    bool touch(const Key &key) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = findLiveLocked(key, Clock::now());
        if (it == lru_.end())
        {
            return false;
        }
        promoteLocked(it);
        return true;
    }

    // erase() removes a live entry and returns true. Erasing an
    // absent key returns false. Erasing an expired key removes it
    // as an expiration and returns false (the entry was already
    // logically absent).
    bool erase(const Key &key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = findLiveLocked(key, Clock::now());
        if (it == lru_.end())
        {
            return false;
        }
        eraseEntryLocked(it);
        erases_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // ---- maintenance ---------------------------------------------
    // purgeExpired() sweeps the whole cache, removes every entry
    // whose deadline has passed, counts them as expirations, and
    // returns how many were removed. It is a no-op returning 0
    // when no entry carries a deadline (the hint proves this
    // without scanning). Worst case O(entries).
    std::size_t purgeExpired() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return purgeExpiredLocked(Clock::now());
    }

    // clear() removes all entries. It counts neither evictions nor
    // expirations and does not reset cumulative statistics.
    void clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lru_.clear();
        index_.clear();
        bytesUsed_ = 0;
        earliestExpiryHint_.reset();
    }

    // resize() installs new bounds (0 = unlimited) and enforces
    // them immediately: expired entries are purged first when due,
    // then live LRU entries are evicted until both budgets hold.
    void resize(std::size_t maxEntries, std::size_t maxBytes)
    {
        resize(Bounds{maxEntries, maxBytes});
    }

    void resize(const Bounds &bounds)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bounds_.maxEntries = normalizeBound(bounds.maxEntries);
        bounds_.maxBytes = normalizeBound(bounds.maxBytes);
        enforceBoundsLocked(Clock::now());
    }

    void setTouchOnGet(bool touch)
    {
        touchOnGet_.store(touch, std::memory_order_relaxed);
    }

    bool touchOnGet() const
    {
        return touchOnGet_.load(std::memory_order_relaxed);
    }

    // ---- observers ------------------------------------------------
    // size() is the physical entry count. Expired entries that have
    // not been accessed or purged yet are included until reclaimed;
    // call purgeExpired() first when an exact live count matters.
    std::size_t size() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return index_.size();
    }

    std::size_t bytesUsed() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return bytesUsed_;
    }

    bool empty() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return index_.empty();
    }

    Bounds bounds() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return Bounds{reportBound(bounds_.maxEntries),
                      reportBound(bounds_.maxBytes)};
    }

    Stats stats() const
    {
        Stats snapshot;
        snapshot.hits = hits_.load(std::memory_order_relaxed);
        snapshot.misses = misses_.load(std::memory_order_relaxed);
        snapshot.puts = puts_.load(std::memory_order_relaxed);
        snapshot.insertions = insertions_.load(std::memory_order_relaxed);
        snapshot.erases = erases_.load(std::memory_order_relaxed);
        snapshot.evictions = evictions_.load(std::memory_order_relaxed);
        snapshot.expirations = expirations_.load(std::memory_order_relaxed);
        snapshot.rejectedOversized =
            rejectedOversized_.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot.entries = index_.size();
        snapshot.bytesUsed = bytesUsed_;
        snapshot.maxEntries = reportBound(bounds_.maxEntries);
        snapshot.maxBytes = reportBound(bounds_.maxBytes);
        return snapshot;
    }

    // resetStats() zeroes the cumulative atomic counters. Gauges
    // (entries, bytesUsed) are unaffected. Callers that need a
    // transactional reset should quiesce traffic first; a
    // concurrent increment racing the store may be lost, which is
    // acceptable for diagnostics counters.
    void resetStats() const
    {
        hits_.store(0, std::memory_order_relaxed);
        misses_.store(0, std::memory_order_relaxed);
        puts_.store(0, std::memory_order_relaxed);
        insertions_.store(0, std::memory_order_relaxed);
        erases_.store(0, std::memory_order_relaxed);
        evictions_.store(0, std::memory_order_relaxed);
        expirations_.store(0, std::memory_order_relaxed);
        rejectedOversized_.store(0, std::memory_order_relaxed);
    }

    // Default cost heuristic. See the file header "Cost model".
    // Guaranteed at least 1 so a non-empty cache reports bytes.
    static std::size_t defaultCost(const Key &key, const Value &value)
    {
        std::size_t cost = sizeof(Key) + sizeof(Value);
        cost = saturatingAdd(cost, sizedBytes(value));
        cost = saturatingAdd(cost, sizedBytes(key));
        return cost == 0 ? std::size_t{1} : cost;
    }

  private:
    struct Entry
    {
        Key key;
        Value value;
        std::size_t cost{0};
        std::optional<Clock::time_point> deadline{};
    };

    using LruList = std::list<Entry>;
    using LruIterator = typename LruList::iterator;
    using IndexMap =
        std::unordered_map<Key, LruIterator, Hash, KeyEq>;

    struct InternalBounds
    {
        std::size_t maxEntries{(std::numeric_limits<std::size_t>::max)()};
        std::size_t maxBytes{(std::numeric_limits<std::size_t>::max)()};
    };

    static constexpr std::size_t unlimitedBound()
    {
        return (std::numeric_limits<std::size_t>::max)();
    }

    static std::size_t normalizeBound(std::size_t publicBound)
    {
        return publicBound == 0 ? unlimitedBound() : publicBound;
    }

    static std::size_t reportBound(std::size_t internalBound)
    {
        return internalBound == unlimitedBound() ? 0 : internalBound;
    }

    static std::size_t saturatingAdd(std::size_t a, std::size_t b)
    {
        return (unlimitedBound() - a < b) ? unlimitedBound() : a + b;
    }

    static std::size_t saturatingMul(std::size_t a, std::size_t b)
    {
        if (a != 0 && b > unlimitedBound() / a)
        {
            return unlimitedBound();
        }
        return a * b;
    }

    template <typename T>
    static std::size_t sizedBytes(const T &value)
    {
        if constexpr (requires { value.size(); })
        {
            const auto count = static_cast<std::size_t>(value.size());
            if constexpr (requires { typename T::value_type; })
            {
                return saturatingMul(count, sizeof(typename T::value_type));
            }
            else
            {
                return count;
            }
        }
        else
        {
            return 0;
        }
    }

    std::size_t computeCost(const Key &key, const Value &value) const
    {
        if (costFn_)
        {
            return costFn_(key, value);
        }
        return defaultCost(key, value);
    }

    std::optional<Clock::time_point> computeDeadline(
        Clock::time_point now,
        std::optional<std::chrono::milliseconds> ttl) const
    {
        const std::chrono::milliseconds effective =
            ttl.has_value() ? *ttl : defaultTTL_;
        if (effective <= std::chrono::milliseconds{0})
        {
            return std::nullopt;
        }
        const auto maxAdditional = Clock::time_point::max() - now;
        if (effective > maxAdditional)
        {
            return Clock::time_point::max();
        }
        return now + effective;
    }

    static bool isExpired(const Entry &entry, Clock::time_point now)
    {
        return entry.deadline.has_value() && now >= *entry.deadline;
    }

    void noteDeadlineLocked(const Entry &entry) const
    {
        if (!entry.deadline.has_value())
        {
            return;
        }
        if (!earliestExpiryHint_.has_value() ||
            *entry.deadline < *earliestExpiryHint_)
        {
            earliestExpiryHint_ = entry.deadline;
        }
    }

    void promoteLocked(LruIterator it) const
    {
        if (it != lru_.begin())
        {
            lru_.splice(lru_.begin(), lru_, it);
        }
    }

    // Removes the list node and its index entry and uncharges its
    // cost. Caller accounts the reason (eviction/expiration/erase).
    void eraseEntryLocked(LruIterator it) const
    {
        bytesUsed_ -= it->cost;
        index_.erase(it->key);
        lru_.erase(it);
    }

    bool overBoundsLocked() const
    {
        if (bounds_.maxEntries != unlimitedBound() &&
            index_.size() > bounds_.maxEntries)
        {
            return true;
        }
        if (bounds_.maxBytes != unlimitedBound() &&
            bytesUsed_ > bounds_.maxBytes)
        {
            return true;
        }
        return false;
    }

    // Full sweep. The hint allows an O(1) early exit both when no
    // deadline exists and when nothing can have expired yet.
    std::size_t purgeExpiredLocked(Clock::time_point now) const
    {
        if (!earliestExpiryHint_.has_value() ||
            now < *earliestExpiryHint_)
        {
            return 0;
        }
        std::size_t purged = 0;
        std::optional<Clock::time_point> minSurvivor{};
        for (auto it = lru_.begin(); it != lru_.end();)
        {
            if (isExpired(*it, now))
            {
                bytesUsed_ -= it->cost;
                index_.erase(it->key);
                it = lru_.erase(it);
                ++purged;
            }
            else
            {
                if (it->deadline.has_value() &&
                    (!minSurvivor.has_value() ||
                     *it->deadline < *minSurvivor))
                {
                    minSurvivor = it->deadline;
                }
                ++it;
            }
        }
        earliestExpiryHint_ = minSurvivor;
        if (purged != 0)
        {
            expirations_.fetch_add(purged, std::memory_order_relaxed);
        }
        return purged;
    }

    // Expired entries are reclaimed before live LRU entries are
    // evicted. Terminates because every iteration removes one node
    // and the new-entry oversized case is rejected before insert,
    // so the surviving most-recent entry always fits an emptying
    // cache within both finite budgets taken one at a time.
    void enforceBoundsLocked(Clock::time_point now) const
    {
        if (!overBoundsLocked())
        {
            return;
        }
        purgeExpiredLocked(now);
        while (overBoundsLocked() && !lru_.empty())
        {
            auto victim = std::prev(lru_.end());
            eraseEntryLocked(victim);
            evictions_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Finds key and returns its iterator when live. When the entry
    // exists but is expired, removes it, counts one expiration,
    // and returns lru_.end(). Caller counts hit/miss as needed.
    LruIterator findLiveLocked(const Key &key, Clock::time_point now) const
    {
        auto found = index_.find(key);
        if (found == index_.end())
        {
            return lru_.end();
        }
        LruIterator it = found->second;
        if (isExpired(*it, now))
        {
            eraseEntryLocked(it);
            expirations_.fetch_add(1, std::memory_order_relaxed);
            return lru_.end();
        }
        return it;
    }

    bool putImpl(Key key,
                 Value value,
                 std::optional<std::chrono::milliseconds> ttl)
    {
        // Charge before taking the lock: key/value here are the
        // caller-owned by-value copies, so costFn_ users do not
        // extend lock hold time on this path.
        const std::size_t charged = computeCost(key, value);

        std::lock_guard<std::mutex> lock(mutex_);
        puts_.fetch_add(1, std::memory_order_relaxed);
        const Clock::time_point now = Clock::now();
        const auto deadline = computeDeadline(now, ttl);

        auto found = index_.find(key);
        if (found != index_.end() && isExpired(*found->second, now))
        {
            eraseEntryLocked(found->second);
            expirations_.fetch_add(1, std::memory_order_relaxed);
            found = index_.end();
        }

        if (found != index_.end())
        {
            // Update in place: replace value, re-charge, refresh
            // deadline, promote to most-recently-used.
            LruIterator it = found->second;
            const std::size_t previousCost = it->cost;
            it->value = std::move(value);
            it->cost = charged;
            it->deadline = deadline;
            bytesUsed_ =
                saturatingAdd(bytesUsed_ - previousCost, charged);
            noteDeadlineLocked(*it);
            if (bounds_.maxBytes != unlimitedBound() &&
                charged > bounds_.maxBytes)
            {
                bytesUsed_ -= charged;
                index_.erase(it->key);
                lru_.erase(it);
                rejectedOversized_.fetch_add(
                    1, std::memory_order_relaxed);
                return false;
            }
            promoteLocked(it);
            enforceBoundsLocked(now);
            return index_.find(key) != index_.end();
        }

        if (bounds_.maxBytes != unlimitedBound() &&
            charged > bounds_.maxBytes)
        {
            rejectedOversized_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        insertions_.fetch_add(1, std::memory_order_relaxed);
        Entry entry;
        entry.key = key;
        entry.value = std::move(value);
        entry.cost = charged;
        entry.deadline = deadline;
        lru_.push_front(std::move(entry));
        bytesUsed_ = saturatingAdd(bytesUsed_, charged);
        if (lru_.front().deadline.has_value())
        {
            noteDeadlineLocked(lru_.front());
        }
        try
        {
            index_.emplace(key, lru_.begin());
        }
        catch (...)
        {
            // Roll back the list node so the index/list/bytes
            // invariants survive a hash-table allocation failure.
            bytesUsed_ -= lru_.front().cost;
            lru_.pop_front();
            throw;
        }
        enforceBoundsLocked(now);
        return index_.find(key) != index_.end();
    }

    mutable std::mutex mutex_{};
    mutable LruList lru_{};
    mutable IndexMap index_{};
    mutable std::size_t bytesUsed_{0};
    mutable std::optional<Clock::time_point> earliestExpiryHint_{};
    InternalBounds bounds_{};
    std::chrono::milliseconds defaultTTL_{0};
    std::atomic<bool> touchOnGet_{true};
    CostFn costFn_{};

    mutable std::atomic<std::uint64_t> hits_{0};
    mutable std::atomic<std::uint64_t> misses_{0};
    mutable std::atomic<std::uint64_t> puts_{0};
    mutable std::atomic<std::uint64_t> insertions_{0};
    mutable std::atomic<std::uint64_t> erases_{0};
    mutable std::atomic<std::uint64_t> evictions_{0};
    mutable std::atomic<std::uint64_t> expirations_{0};
    mutable std::atomic<std::uint64_t> rejectedOversized_{0};
};

// ---------------------------------------------------------------------
// Sharded variant: N independent LruCache shards selected by hash.
// No cross-shard promotion and no global lock. See the file header
// for the ceiling-division budget split and its approximation.
// ---------------------------------------------------------------------
template <typename Key, typename Value, typename Hash = std::hash<Key>,
          typename KeyEq = std::equal_to<Key>>
class LruCacheSharded
{
  public:
    using Cache = LruCache<Key, Value, Hash, KeyEq>;
    using key_type = Key;
    using value_type = Value;
    using hasher = Hash;
    using key_equal = KeyEq;
    using CostFn = typename Cache::CostFn;
    using Bounds = typename Cache::Bounds;
    using Stats = typename Cache::Stats;

    struct Options
    {
        std::size_t maxEntries{0};
        std::size_t maxBytes{0};
        std::chrono::milliseconds defaultTTL{0};
        bool touchOnGet{true};
        CostFn costFn{};
        std::size_t shards{16};
    };

    LruCacheSharded() : LruCacheSharded(Options{})
    {
    }

    explicit LruCacheSharded(Options options)
        : shardCount_(normalizeShardCount(options.shards)),
          shardMask_(shardCount_ - 1),
          totalMaxEntries_{options.maxEntries},
          totalMaxBytes_{options.maxBytes}
    {
        shards_.reserve(shardCount_);
        for (std::size_t i = 0; i < shardCount_; ++i)
        {
            typename Cache::Options shardOptions;
            shardOptions.maxEntries =
                sliceBound(options.maxEntries, shardCount_);
            shardOptions.maxBytes =
                sliceBound(options.maxBytes, shardCount_);
            shardOptions.defaultTTL = options.defaultTTL;
            shardOptions.touchOnGet = options.touchOnGet;
            shardOptions.costFn = options.costFn;
            shards_.push_back(
                std::make_unique<Cache>(std::move(shardOptions)));
        }
    }

    LruCacheSharded(std::size_t totalMaxEntries,
                    std::size_t totalMaxBytes,
                    std::size_t shards,
                    std::chrono::milliseconds defaultTTL =
                        std::chrono::milliseconds{0},
                    bool touchOnGet = true,
                    CostFn costFn = {})
        : LruCacheSharded(Options{totalMaxEntries,
                                   totalMaxBytes,
                                   defaultTTL,
                                   touchOnGet,
                                   std::move(costFn),
                                   shards})
    {
    }

    LruCacheSharded(const LruCacheSharded &) = delete;
    LruCacheSharded(LruCacheSharded &&) = delete;
    LruCacheSharded &operator=(const LruCacheSharded &) = delete;
    LruCacheSharded &operator=(LruCacheSharded &&) = delete;

    bool put(const Key &key,
             const Value &value,
             std::optional<std::chrono::milliseconds> ttl = std::nullopt)
    {
        return shardForCache(key).put(key, value, ttl);
    }

    bool put(const Key &key,
             Value &&value,
             std::optional<std::chrono::milliseconds> ttl = std::nullopt)
    {
        return shardForCache(key).put(key, std::move(value), ttl);
    }

    bool put(Key &&key,
             Value &&value,
             std::optional<std::chrono::milliseconds> ttl = std::nullopt)
    {
        Cache &shard = shardForCache(key);
        return shard.put(std::move(key), std::move(value), ttl);
    }

    bool put(Key &&key,
             const Value &value,
             std::optional<std::chrono::milliseconds> ttl = std::nullopt)
    {
        Cache &shard = shardForCache(key);
        return shard.put(std::move(key), value, ttl);
    }

    std::optional<Value> get(const Key &key) const
    {
        return shardForCache(key).get(key);
    }

    std::optional<Value> peek(const Key &key) const noexcept
    {
        return shardForCache(key).peek(key);
    }

    template <typename Fn>
    bool withValue(const Key &key, Fn &&fn) const
    {
        return shardForCache(key).withValue(key,
                                            std::forward<Fn>(fn));
    }

    template <typename Fn>
    bool withValueMutable(const Key &key, Fn &&fn)
    {
        return shardForCache(key).withValueMutable(
            key, std::forward<Fn>(fn));
    }

    bool contains(const Key &key) const
    {
        return shardForCache(key).contains(key);
    }

    bool touch(const Key &key) const
    {
        return shardForCache(key).touch(key);
    }

    bool erase(const Key &key)
    {
        return shardForCache(key).erase(key);
    }

    std::size_t purgeExpired() const
    {
        std::size_t total = 0;
        for (const auto &shard : shards_)
        {
            total += shard->purgeExpired();
        }
        return total;
    }

    void clear()
    {
        for (auto &shard : shards_)
        {
            shard->clear();
        }
    }

    void resize(std::size_t maxEntries, std::size_t maxBytes)
    {
        resize(Bounds{maxEntries, maxBytes});
    }

    // Re-slices the total budget across shards and enforces each
    // shard immediately. Not globally atomic: concurrent puts may
    // interleave between shard resizes, and enforcement is
    // shard-local by design.
    void resize(const Bounds &bounds)
    {
        totalMaxEntries_.store(bounds.maxEntries,
                               std::memory_order_relaxed);
        totalMaxBytes_.store(bounds.maxBytes, std::memory_order_relaxed);
        const std::size_t entriesSlice =
            sliceBound(bounds.maxEntries, shardCount_);
        const std::size_t bytesSlice =
            sliceBound(bounds.maxBytes, shardCount_);
        for (auto &shard : shards_)
        {
            shard->resize(entriesSlice, bytesSlice);
        }
    }

    void setTouchOnGet(bool touch)
    {
        for (auto &shard : shards_)
        {
            shard->setTouchOnGet(touch);
        }
    }

    bool touchOnGet() const
    {
        return shards_.empty()
                   ? true
                   : shards_.front()->touchOnGet();
    }

    std::size_t size() const
    {
        std::size_t total = 0;
        for (const auto &shard : shards_)
        {
            total += shard->size();
        }
        return total;
    }

    std::size_t bytesUsed() const
    {
        std::size_t total = 0;
        for (const auto &shard : shards_)
        {
            total += shard->bytesUsed();
        }
        return total;
    }

    bool empty() const
    {
        return size() == 0;
    }

    Bounds bounds() const
    {
        return Bounds{totalMaxEntries_.load(std::memory_order_relaxed),
                      totalMaxBytes_.load(std::memory_order_relaxed)};
    }

    Stats stats() const
    {
        Stats aggregate;
        aggregate.maxEntries =
            totalMaxEntries_.load(std::memory_order_relaxed);
        aggregate.maxBytes =
            totalMaxBytes_.load(std::memory_order_relaxed);
        for (const auto &shard : shards_)
        {
            const Stats one = shard->stats();
            aggregate.hits += one.hits;
            aggregate.misses += one.misses;
            aggregate.puts += one.puts;
            aggregate.insertions += one.insertions;
            aggregate.erases += one.erases;
            aggregate.evictions += one.evictions;
            aggregate.expirations += one.expirations;
            aggregate.rejectedOversized += one.rejectedOversized;
            aggregate.entries += one.entries;
            aggregate.bytesUsed += one.bytesUsed;
        }
        return aggregate;
    }

    void resetStats() const
    {
        for (const auto &shard : shards_)
        {
            shard->resetStats();
        }
    }

    std::size_t shardCount() const
    {
        return shardCount_;
    }

    // Diagnostic/testing hook: the shard index that owns key.
    std::size_t shardFor(const Key &key) const
    {
        return Hash{}(key) & shardMask_;
    }

  private:
    static std::size_t normalizeShardCount(std::size_t requested)
    {
        constexpr std::size_t maxShards = std::size_t{1} << 16;
        if (requested <= 1)
        {
            return 1;
        }
        std::size_t count = 1;
        while (count < requested && count < maxShards)
        {
            count <<= 1;
        }
        return count;
    }

    // Ceiling division with a floor of 1 for any positive total,
    // so no shard receives a zero (unlimited-sentinel) slice.
    // Total 0 (unlimited) slices to 0 (unlimited) on every shard.
    static std::size_t sliceBound(std::size_t total, std::size_t shards)
    {
        if (total == 0 || shards == 0)
        {
            return 0;
        }
        const std::size_t perShard = (total + shards - 1) / shards;
        return perShard == 0 ? std::size_t{1} : perShard;
    }

    Cache &shardForCache(const Key &key)
    {
        return *shards_[shardFor(key)];
    }

    const Cache &shardForCache(const Key &key) const
    {
        return *shards_[shardFor(key)];
    }

    std::size_t shardCount_{1};
    std::size_t shardMask_{0};
    std::atomic<std::size_t> totalMaxEntries_{0};
    std::atomic<std::size_t> totalMaxBytes_{0};
    std::vector<std::unique_ptr<Cache>> shards_{};
};

}  // namespace utils
}  // namespace drogon
