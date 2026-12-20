#pragma once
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
    using EvictionFn = std::function<void(const Key &, const Value &)>;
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
            index_.reserve(bounds_.maxEntries < 1024 ? bounds_.maxEntries
                                                     : 1024);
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
    LruCache(const LruCache &) = delete;
    LruCache(LruCache &&) = delete;
    LruCache &operator=(const LruCache &) = delete;
    LruCache &operator=(LruCache &&) = delete;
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
    // Not noexcept: returns a copy of the stored Value, whose copy
    // constructor may throw (a noexcept violation would terminate).
    std::optional<Value> peek(const Key &key) const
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
        return it->value;
    }
    // Invokes fn with the stored value while holding the cache's internal
    // mutex (the reference is only valid for the duration of the call).
    // Re-entrancy contract: fn MUST NOT call back into this cache instance
    // (get/put/erase/... on the same object from fn would deadlock on the
    // non-recursive mutex).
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
    // Invokes fn with a mutable reference to the stored value while holding
    // the cache's internal mutex (the value's cost is recomputed and bounds
    // re-enforced afterwards). Re-entrancy contract: fn MUST NOT call back
    // into this cache instance (deadlock on the non-recursive mutex).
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
            }
            throw;
        }
        const std::size_t charged = computeCost(it->key, it->value);
        bytesUsed_ = saturatingAdd(bytesUsed_ - it->cost, charged);
        it->cost = charged;
        if (bounds_.maxBytes != unlimitedBound() &&
            charged > bounds_.maxBytes)
        {
            notifyEvictedLocked(*it);
            bytesUsed_ -= charged;
            index_.erase(it->key);
            lru_.erase(it);
            rejectedOversized_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        enforceBoundsLocked(Clock::now());
        return index_.find(key) != index_.end();
    }
    bool contains(const Key &key) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return findLiveLocked(key, Clock::now()) != lru_.end();
    }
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
    std::size_t purgeExpired() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return purgeExpiredLocked(Clock::now());
    }
    void clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &entry : lru_)
            notifyEvictedLocked(entry);
        lru_.clear();
        index_.clear();
        bytesUsed_ = 0;
        earliestExpiryHint_.reset();
    }
    // The eviction callback is invoked from cache operations (eviction,
    // expiry, erase, clear) while the cache's internal mutex is held, and
    // any exception it throws is swallowed. Re-entrancy contract: the
    // callback MUST NOT call back into this cache instance (deadlock on the
    // non-recursive mutex).
    void setEvictionCallback(EvictionFn fn)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        evictCb_ = std::move(fn);
    }
    EvictionFn evictionCallback() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return evictCb_;
    }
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
    void notifyEvictedLocked(const Entry &entry) const
    {
        if (!evictCb_)
            return;
        try
        {
            evictCb_(entry.key, entry.value);
        }
        catch (...)
        {
        }
    }
    void eraseEntryLocked(LruIterator it) const
    {
        notifyEvictedLocked(*it);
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
                notifyEvictedLocked(*it);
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
                notifyEvictedLocked(*it);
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
    mutable EvictionFn evictCb_{};

    mutable std::atomic<std::uint64_t> hits_{0};
    mutable std::atomic<std::uint64_t> misses_{0};
    mutable std::atomic<std::uint64_t> puts_{0};
    mutable std::atomic<std::uint64_t> insertions_{0};
    mutable std::atomic<std::uint64_t> erases_{0};
    mutable std::atomic<std::uint64_t> evictions_{0};
    mutable std::atomic<std::uint64_t> expirations_{0};
    mutable std::atomic<std::uint64_t> rejectedOversized_{0};
};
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
    using EvictionFn = typename Cache::EvictionFn;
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

    void setEvictionCallback(EvictionFn fn)
    {
        for (auto &shard : shards_)
            shard->setEvictionCallback(fn);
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
    // Slices a global bound across shards with ceiling division, so each
    // shard can admit up to ceil(total/shards) entries/bytes. Consequence:
    // the aggregate capacity can exceed the requested global bound by up to
    // (shards - 1) * perShard (and by a full shard when total < shards, due
    // to the minimum of 1). Callers that require a hard global ceiling must
    // account for sharding (exact remainder distribution is deliberately
    // not done here to keep resize() a cheap per-shard operation).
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

}
}
