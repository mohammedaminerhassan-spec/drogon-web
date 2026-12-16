#include <drogon/orm/QueryCache.h>

#include <drogon/nosql/RedisClient.h>
#include <drogon/utils/LruCache.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/crypto/blake3.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#if defined(__has_include)
#if __has_include(<drogon/security/MultiTenancy.h>)
#include <drogon/security/MultiTenancy.h>
#define DROGON_QUERYCACHE_HAS_TENANT_CONTEXT 1
#endif
#endif

namespace drogon
{
namespace orm
{
namespace
{

std::string tenantIdImpl()
{
#if defined(DROGON_QUERYCACHE_HAS_TENANT_CONTEXT)
    if (drogon::security::TenantContext::hasTenant())
    {
        const auto current = drogon::security::TenantContext::currentId();
        return std::string(current.data(), current.size());
    }
#endif
    return std::string{};
}

void invokeResultSafely(const QueryCacheCallback &callback,
                        const CachedQueryResult &result)
{
    if (!callback)
    {
        return;
    }
    try
    {
        callback(result);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "QueryCache result callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "QueryCache result callback threw unknown exception";
    }
}

void invokeExceptionSafely(const QueryCacheExceptionCallback &callback,
                           const std::exception_ptr &error)
{
    if (!callback)
    {
        return;
    }
    try
    {
        callback(error);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "QueryCache exception callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "QueryCache exception callback threw unknown exception";
    }
}

CachedQueryResult materializeResult(const Result &result)
{
    CachedQueryResult cached;
    cached.affectedRows = result.affectedRows();
    cached.insertId = result.insertId();
    const auto columnCount = result.columns();
    cached.columns.reserve(columnCount);
    for (Result::RowSizeType i = 0; i < columnCount; ++i)
    {
        const char *name = result.columnName(i);
        cached.columns.emplace_back(name ? name : "");
    }
    cached.rows.reserve(result.size());
    for (const auto &row : result)
    {
        std::vector<std::optional<std::string>> cells;
        cells.reserve(row.size());
        for (Row::SizeType i = 0; i < row.size(); ++i)
        {
            const Field field = row[i];
            if (field.isNull())
            {
                cells.emplace_back(std::nullopt);
            }
            else
            {
                cells.emplace_back(std::string(field.valueView()));
            }
        }
        cached.rows.push_back(std::move(cells));
    }
    return cached;
}

std::string serializeResult(const CachedQueryResult &result)
{
    JsonValue root(JsonValue::Type::Object);
    root.insertOrAssign("v", JsonValue(1));
    JsonValue columns(JsonValue::Type::Array);
    for (const auto &column : result.columns)
    {
        columns.append(JsonValue(column));
    }
    root.insertOrAssign("columns", std::move(columns));
    JsonValue rows(JsonValue::Type::Array);
    for (const auto &row : result.rows)
    {
        JsonValue cells(JsonValue::Type::Array);
        for (const auto &cell : row)
        {
            if (cell)
            {
                cells.append(JsonValue(*cell));
            }
            else
            {
                cells.append(JsonValue());
            }
        }
        rows.append(std::move(cells));
    }
    root.insertOrAssign("rows", std::move(rows));
    root.insertOrAssign("affectedRows",
                        JsonValue(static_cast<uint64_t>(result.affectedRows)));
    root.insertOrAssign("insertId",
                        JsonValue(static_cast<uint64_t>(result.insertId)));
    JsonValueWriteOptions options;
    options.emitUTF8 = true;
    return root.toJsonString(options);
}

std::optional<CachedQueryResult> deserializeResult(std::string_view payload)
{
    JsonValue root;
    if (!JsonValue::tryParse(payload, root) || !root.isObject() ||
        !root.isMember("v") || !root["v"].isIntegral() ||
        root["v"].asInt64() != 1 || !root.isMember("columns") ||
        !root["columns"].isArray() || !root.isMember("rows") ||
        !root["rows"].isArray())
    {
        return std::nullopt;
    }
    CachedQueryResult result;
    for (const auto &column : root["columns"])
    {
        if (!column.isString())
        {
            return std::nullopt;
        }
        result.columns.push_back(column.asString());
    }
    for (const auto &row : root["rows"])
    {
        if (!row.isArray())
        {
            return std::nullopt;
        }
        std::vector<std::optional<std::string>> cells;
        cells.reserve(row.size());
        for (const auto &cell : row)
        {
            if (cell.isNull())
            {
                cells.emplace_back(std::nullopt);
            }
            else if (cell.isString())
            {
                cells.emplace_back(cell.asString());
            }
            else
            {
                return std::nullopt;
            }
        }
        result.rows.push_back(std::move(cells));
    }
    if (root.isMember("affectedRows") && root["affectedRows"].isIntegral())
    {
        result.affectedRows =
            static_cast<size_t>(root["affectedRows"].asUInt64());
    }
    if (root.isMember("insertId") && root["insertId"].isIntegral())
    {
        result.insertId = root["insertId"].asUInt64();
    }
    return result;
}

bool isIdentChar(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$';
}

std::string_view stripLeadingComments(std::string_view sql)
{
    for (;;)
    {
        while (!sql.empty() &&
               (sql.front() == ' ' || sql.front() == '\t' ||
                sql.front() == '\r' || sql.front() == '\n' ||
                sql.front() == '\f'))
        {
            sql.remove_prefix(1);
        }
        if (sql.size() >= 2 && sql[0] == '-' && sql[1] == '-')
        {
            const size_t end = sql.find('\n');
            if (end == std::string_view::npos)
            {
                return {};
            }
            sql = sql.substr(end + 1);
            continue;
        }
        if (sql.size() >= 2 && sql[0] == '/' && sql[1] == '*')
        {
            const size_t end = sql.find("*/", 2);
            if (end == std::string_view::npos)
            {
                return {};
            }
            sql = sql.substr(end + 2);
            continue;
        }
        return sql;
    }
}

bool startsWithKeyword(std::string_view sql, std::string_view keyword)
{
    if (sql.size() < keyword.size())
    {
        return false;
    }
    for (size_t i = 0; i < keyword.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(sql[i])) != keyword[i])
        {
            return false;
        }
    }
    return sql.size() == keyword.size() ||
           !isIdentChar(sql[keyword.size()]);
}

bool containsWriteKeyword(std::string_view sql)
{
    static constexpr std::string_view kWrites[] = {
        "insert", "update", "delete", "merge",   "replace", "drop",
        "alter",  "truncate", "grant", "revoke",
    };
    bool inSingle = false;
    bool inDouble = false;
    for (size_t i = 0; i < sql.size();)
    {
        const char c = sql[i];
        if (inSingle)
        {
            if (c == '\'')
            {
                if (i + 1 < sql.size() && sql[i + 1] == '\'')
                {
                    i += 2;
                    continue;
                }
                inSingle = false;
            }
            ++i;
            continue;
        }
        if (inDouble)
        {
            if (c == '"')
            {
                inDouble = false;
            }
            ++i;
            continue;
        }
        if (c == '\'')
        {
            inSingle = true;
            ++i;
            continue;
        }
        if (c == '"')
        {
            inDouble = true;
            ++i;
            continue;
        }
        if (isIdentChar(c))
        {
            size_t j = i + 1;
            while (j < sql.size() && isIdentChar(sql[j]))
            {
                ++j;
            }
            const std::string_view word = sql.substr(i, j - i);
            for (const std::string_view keyword : kWrites)
            {
                if (keyword.size() != word.size())
                {
                    continue;
                }
                bool equal = true;
                for (size_t k = 0; k < word.size(); ++k)
                {
                    if (std::tolower(static_cast<unsigned char>(word[k])) !=
                        keyword[k])
                    {
                        equal = false;
                        break;
                    }
                }
                if (equal)
                {
                    return true;
                }
            }
            i = j;
            continue;
        }
        ++i;
    }
    return false;
}

std::string paramCanonicalText(const JsonValue &parameter, char &typeTag)
{
    switch (parameter.type())
    {
        case JsonValue::Type::Null:
            typeTag = 'N';
            return {};
        case JsonValue::Type::Bool:
            typeTag = 'B';
            return parameter.asBool() ? "1" : "0";
        case JsonValue::Type::Int:
            typeTag = 'I';
            return std::to_string(parameter.asInt64());
        case JsonValue::Type::UInt:
            typeTag = 'U';
            return std::to_string(parameter.asUInt64());
        case JsonValue::Type::Double:
        {
            typeTag = 'D';
            char buffer[64];
            const int len = std::snprintf(buffer, sizeof(buffer), "%.17g",
                                          parameter.asDouble());
            if (len < 0)
            {
                return {};
            }
            return std::string(buffer, static_cast<size_t>(len));
        }
        case JsonValue::Type::String:
            typeTag = 'S';
            return parameter.asString();
        case JsonValue::Type::Array:
            typeTag = 'A';
            return parameter.toJsonString();
        case JsonValue::Type::Object:
            typeTag = 'O';
            return parameter.toJsonString();
    }
    typeTag = '?';
    return {};
}

std::string redisKeyOf(const std::string &prefix, const std::string &key)
{
    return prefix + key;
}

std::string redisTagKeyOf(const std::string &prefix, const std::string &tag)
{
    return prefix + "tag:" + tag;
}

}

JsonValue CachedQueryResult::toJson() const
{
    JsonValue rowsValue(JsonValue::Type::Array);
    for (const auto &row : rows)
    {
        JsonValue rowValue(JsonValue::Type::Object);
        for (size_t i = 0; i < row.size() && i < columns.size(); ++i)
        {
            if (row[i])
            {
                rowValue.insertOrAssign(columns[i], JsonValue(*row[i]));
            }
            else
            {
                rowValue.insertOrAssign(columns[i], JsonValue());
            }
        }
        rowsValue.append(std::move(rowValue));
    }
    return rowsValue;
}

struct QueryCache::Impl
{
    using CachedPtr = std::shared_ptr<const CachedQueryResult>;

    // Issue-time snapshot of the invalidation epochs and the tenant
    // binding (M9/S1). A store issued before an invalidation, a clear(),
    // or a same-thread tenant change is dropped instead of resurrecting
    // stale rows or caching under the wrong tenant.
    struct StoreSnapshot
    {
        uint64_t keyEpoch{0};
        uint64_t clearEpoch{0};
        std::unordered_map<std::string, uint64_t> tagEpochs;
        bool hasTenant{false};
        uint64_t tenantGeneration{0};
        std::thread::id issueThread;
    };

    // Single-flight (O1): one in-flight DB query per cache key; concurrent
    // misses whose tag set is a subset of the record's coalesce onto it.
    struct InFlightQuery
    {
        std::vector<std::string> tags;
        std::chrono::milliseconds ttl;
        std::vector<std::pair<QueryCacheCallback, QueryCacheExceptionCallback>>
            waiters;
    };

    explicit Impl(QueryCacheOptions opts)
        : options(std::move(opts)),
          l1(typename utils::LruCache<std::string, CachedPtr>::Options{
              options.maxEntries,
              options.maxBytes,
              options.defaultTtl,
              true,
              [](const std::string &key, const CachedPtr &value) {
                  // Account for container overhead as well as payloads:
                  // the per-row vectors, the per-cell optional<string>
                  // slots and the heap buffers behind the column/cell
                  // strings. Counting only the string payloads let the L1
                  // run slightly above maxBytes.
                  size_t bytes = key.size() + sizeof(CachedQueryResult);
                  bytes += value->columns.capacity() * sizeof(std::string);
                  for (const auto &column : value->columns)
                  {
                      bytes += column.size() + column.capacity() + 1;
                  }
                  bytes += value->rows.capacity() *
                           sizeof(std::vector<std::optional<std::string>>);
                  for (const auto &row : value->rows)
                  {
                      bytes += row.capacity() *
                               sizeof(std::optional<std::string>);
                      for (const auto &cell : row)
                      {
                          if (cell)
                          {
                              bytes += cell->size() + cell->capacity() + 1;
                          }
                      }
                  }
                  return bytes == 0 ? size_t{1} : bytes;
              }})
    {
        // Keep the tag index bounded by L1 membership: erase the reverse
        // index when an entry leaves the cache. Lock order is L1 -> mutex;
        // no path holds mutex while calling into L1.
        l1.setEvictionCallback(
            [this](const std::string &key, const CachedPtr &) {
                std::lock_guard<std::mutex> lock(mutex);
                auto keyIt = keyToTags.find(key);
                if (keyIt == keyToTags.end())
                {
                    return;
                }
                for (const auto &tag : keyIt->second)
                {
                    auto tagIt = tagToKeys.find(tag);
                    if (tagIt != tagToKeys.end())
                    {
                        tagIt->second.erase(key);
                        if (tagIt->second.empty())
                        {
                            tagToKeys.erase(tagIt);
                        }
                    }
                }
                keyToTags.erase(keyIt);
            });
    }

    QueryCacheOptions options;
    utils::LruCache<std::string, CachedPtr> l1;
    nosql::RedisClientPtr redis;
    mutable std::mutex mutex;
    std::unordered_map<std::string, std::unordered_set<std::string>> tagToKeys;
    std::unordered_map<std::string, std::vector<std::string>> keyToTags;
    // Invalidation epochs (M9), guarded by mutex: bumped per key/tag on
    // invalidateKey()/invalidateTag(); stores captured before a bump are
    // dropped. clearCounter is bumped by clear(). The epoch maps grow with
    // the number of distinct invalidated keys/tags (small fixed-size
    // entries; keys are fixed-length hex digests).
    uint64_t invalidationCounter{0};
    uint64_t clearCounter{0};
    std::unordered_map<std::string, uint64_t> keyInvalidationEpochs;
    std::unordered_map<std::string, uint64_t> tagInvalidationEpochs;
    std::unordered_map<std::string, InFlightQuery> inFlight;
    std::atomic<uint64_t> l1Hits{0};
    std::atomic<uint64_t> l2Hits{0};
    std::atomic<uint64_t> misses{0};
    std::atomic<uint64_t> dbExecutions{0};
    std::atomic<uint64_t> puts{0};
    std::atomic<uint64_t> invalidations{0};
};

namespace
{

void recordEntryTags(const std::shared_ptr<QueryCache::Impl> &impl,
                     const std::string &key,
                     const std::vector<std::string> &tags)
{
    std::lock_guard<std::mutex> lock(impl->mutex);
    auto previous = impl->keyToTags.find(key);
    if (previous != impl->keyToTags.end())
    {
        for (const auto &oldTag : previous->second)
        {
            auto tagIt = impl->tagToKeys.find(oldTag);
            if (tagIt != impl->tagToKeys.end())
            {
                tagIt->second.erase(key);
                if (tagIt->second.empty())
                {
                    impl->tagToKeys.erase(tagIt);
                }
            }
        }
    }
    impl->keyToTags[key] = tags;
    for (const auto &tag : tags)
    {
        impl->tagToKeys[tag].insert(key);
    }
}

// Captures the issue-time snapshot used by the store paths. Callers must
// hold impl->mutex (the tenant reads are thread-local and lock-free).
QueryCache::Impl::StoreSnapshot captureStoreSnapshotLocked(
    const QueryCache::Impl &impl,
    const std::string &key,
    const std::vector<std::string> &tags)
{
    QueryCache::Impl::StoreSnapshot snapshot;
    auto keyIt = impl.keyInvalidationEpochs.find(key);
    snapshot.keyEpoch =
        keyIt == impl.keyInvalidationEpochs.end() ? 0 : keyIt->second;
    snapshot.clearEpoch = impl.clearCounter;
    for (const auto &tag : tags)
    {
        auto tagIt = impl.tagInvalidationEpochs.find(tag);
        snapshot.tagEpochs.emplace(
            tag, tagIt == impl.tagInvalidationEpochs.end() ? 0
                                                           : tagIt->second);
    }
#if defined(DROGON_QUERYCACHE_HAS_TENANT_CONTEXT)
    if (drogon::security::TenantContext::hasTenant())
    {
        snapshot.hasTenant = true;
        snapshot.tenantGeneration =
            drogon::security::TenantContext::currentGeneration();
    }
#endif
    snapshot.issueThread = std::this_thread::get_id();
    return snapshot;
}

// True when a store issued with `snapshot` may still write its key: no
// clear(), no invalidation of the key or of any captured tag, and (S1) no
// tenant-context change on the issuing thread since the query was issued.
// Fail-closed: a mismatch means "treat as uncached", never "use whatever
// tenant is installed now".
bool snapshotStoreAllowed(const std::shared_ptr<QueryCache::Impl> &impl,
                          const std::string &key,
                          const QueryCache::Impl::StoreSnapshot &snapshot)
{
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (snapshot.clearEpoch != impl->clearCounter)
        {
            return false;
        }
        auto keyIt = impl->keyInvalidationEpochs.find(key);
        const uint64_t currentKeyEpoch =
            keyIt == impl->keyInvalidationEpochs.end() ? 0 : keyIt->second;
        if (currentKeyEpoch != snapshot.keyEpoch)
        {
            return false;
        }
        for (const auto &entry : snapshot.tagEpochs)
        {
            auto tagIt = impl->tagInvalidationEpochs.find(entry.first);
            const uint64_t current =
                tagIt == impl->tagInvalidationEpochs.end() ? 0
                                                           : tagIt->second;
            if (current != entry.second)
            {
                return false;
            }
        }
    }
#if defined(DROGON_QUERYCACHE_HAS_TENANT_CONTEXT)
    // The generation counter is thread-local: only compare it when the
    // store runs on the thread that issued the query (the coroutine
    // suspension hazard MultiTenancy.h documents). Cross-thread stores
    // keep the issue-time tenant baked into the cache key.
    if (snapshot.hasTenant &&
        std::this_thread::get_id() == snapshot.issueThread &&
        drogon::security::TenantContext::currentGeneration() !=
            snapshot.tenantGeneration)
    {
        return false;
    }
#endif
    return true;
}

void redisSetEntryAsync(const std::shared_ptr<QueryCache::Impl> &impl,
                        const nosql::RedisClientPtr &redis,
                        const std::string &key,
                        const std::string &payload,
                        const std::vector<std::string> &tags,
                        int64_t ttlSeconds)
{
    const std::string redisKey = redisKeyOf(impl->options.keyPrefix, key);
    const std::string ttlText = std::to_string(ttlSeconds);
    redis->execCommandAsync(
        [](const nosql::RedisResult &) {},
        [](const nosql::RedisException &e) {
    LOG_WARN << "QueryCache: Redis cache operation failed: " << e.what();
},
        "SET %s %s EX %s",
        redisKey.c_str(),
        payload.c_str(),
        ttlText.c_str());
    // Tag sets need a TTL of their own: without one, members of expired
    // entries accumulate forever (unbounded Redis memory). The set outlives
    // its youngest member entry (2x TTL + margin) so invalidation can
    // always DEL members that may still be alive, and it expires once
    // stores to that tag stop. Every SADD refreshes it.
    const std::string tagTtlText =
        std::to_string(ttlSeconds * 2 + 60);
    for (const auto &tag : tags)
    {
        const std::string tagKey =
            redisTagKeyOf(impl->options.keyPrefix, tag);
        redis->execCommandAsync(
            [](const nosql::RedisResult &) {},
            [](const nosql::RedisException &e) {
    LOG_WARN << "QueryCache: Redis cache operation failed: " << e.what();
},
            "SADD %s %s",
            tagKey.c_str(),
            redisKey.c_str());
        redis->execCommandAsync(
            [](const nosql::RedisResult &) {},
            [](const nosql::RedisException &e) {
    LOG_WARN << "QueryCache: Redis cache operation failed: " << e.what();
},
            "EXPIRE %s %s",
            tagKey.c_str(),
            tagTtlText.c_str());
    }
}

void redisGetEntryAsync(const nosql::RedisClientPtr &redis,
                        const std::string &redisKey,
                        std::function<void(std::optional<std::string>)> done)
{
    redis->execCommandAsync(
        [done = std::move(done)](const nosql::RedisResult &result) mutable {
            if (result.isNil())
            {
                done(std::nullopt);
                return;
            }
            try
            {
                done(result.asString());
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "QueryCache: failed to read Redis cache entry "
                             "as string: "
                          << e.what();
                done(std::nullopt);
            }
            catch (...)
            {
                LOG_ERROR << "QueryCache: failed to read Redis cache entry "
                             "as string (unknown exception)";
                done(std::nullopt);
            }
        },
        [done = std::move(done)](const nosql::RedisException &e) mutable {
            LOG_ERROR << "QueryCache: Redis GET failed: " << e.what();
            done(std::nullopt);
        },
        "GET %s",
        redisKey.c_str());
}

void redisInvalidateTagAsync(const std::shared_ptr<QueryCache::Impl> &impl,
                             const nosql::RedisClientPtr &redis,
                             const std::string &tag)
{
    const std::string tagKey = redisTagKeyOf(impl->options.keyPrefix, tag);
    redis->execCommandAsync(
        [impl, redis, tagKey](const nosql::RedisResult &result) {
            std::vector<std::string> keys;
            try
            {
                if (!result.isNil())
                {
                    for (const auto &member : result.asArray())
                    {
                        keys.push_back(member.asString());
                    }
                }
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "QueryCache: failed to parse Redis tag members "
                             "for invalidation: "
                          << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "QueryCache: failed to parse Redis tag members "
                             "for invalidation (unknown exception)";
            }
            for (const auto &key : keys)
            {
                redis->execCommandAsync(
                    [](const nosql::RedisResult &) {},
                    [](const nosql::RedisException &e) {
    LOG_WARN << "QueryCache: Redis cache operation failed: " << e.what();
},
                    "DEL %s",
                    key.c_str());
            }
            redis->execCommandAsync(
                [](const nosql::RedisResult &) {},
                [](const nosql::RedisException &e) {
    LOG_WARN << "QueryCache: Redis cache operation failed: " << e.what();
},
                "DEL %s",
                tagKey.c_str());
            (void)impl;
        },
        [](const nosql::RedisException &e) {
    LOG_WARN << "QueryCache: Redis cache operation failed: " << e.what();
},
        "SMEMBERS %s",
        tagKey.c_str());
}

void storeEntry(const std::shared_ptr<QueryCache::Impl> &impl,
                const std::string &key,
                const QueryCache::Impl::CachedPtr &result,
                const std::vector<std::string> &tags,
                std::chrono::milliseconds ttl,
                const QueryCache::Impl::StoreSnapshot &snapshot)
{
    if (ttl.count() <= 0)
    {
        return;
    }
    if (!snapshotStoreAllowed(impl, key, snapshot))
    {
        // Invalidated, cleared, or tenant-changed while the query was in
        // flight: the result is still delivered to the caller, but it is
        // not cached (stale rows must not resurrect).
        return;
    }
    impl->l1.put(key, result, ttl);
    recordEntryTags(impl, key, tags);
    impl->puts.fetch_add(1, std::memory_order_relaxed);
    nosql::RedisClientPtr redis;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        redis = impl->redis;
    }
    if (redis)
    {
        int64_t ttlSeconds = ttl.count() / 1000;
        if (ttlSeconds <= 0)
        {
            ttlSeconds = 1;
        }
        redisSetEntryAsync(impl, redis, key, serializeResult(*result), tags,
                           ttlSeconds);
    }
}

std::chrono::milliseconds effectiveTtl(
    const std::shared_ptr<QueryCache::Impl> &impl,
    std::optional<std::chrono::milliseconds> ttl)
{
    if (ttl)
    {
        return *ttl;
    }
    return impl->options.defaultTtl;
}

// Delivers `result` to every callback coalesced onto the in-flight record
// for `key`, and removes the record (single-flight, O1). For the
// initiating request the record's waiters include its own callbacks; for a
// solo (non-coalesced) query the holder callbacks are used directly.
void completeInFlightQuery(
    const std::shared_ptr<QueryCache::Impl> &impl,
    const std::string &key,
    bool isInitiator,
    const std::shared_ptr<QueryCacheCallback> &resultCallbackHolder,
    const std::shared_ptr<QueryCacheExceptionCallback>
        &exceptionCallbackHolder,
    const QueryCache::Impl::CachedPtr &result)
{
    std::vector<std::pair<QueryCacheCallback, QueryCacheExceptionCallback>>
        waiters;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (isInitiator)
        {
            auto it = impl->inFlight.find(key);
            if (it != impl->inFlight.end())
            {
                waiters = std::move(it->second.waiters);
                impl->inFlight.erase(it);
            }
        }
    }
    if (waiters.empty())
    {
        waiters.emplace_back(*resultCallbackHolder,
                             *exceptionCallbackHolder);
    }
    for (auto &waiter : waiters)
    {
        invokeResultSafely(waiter.first, *result);
    }
}

// Error counterpart of completeInFlightQuery(): every coalesced waiter
// receives the exception and the in-flight record is removed.
void failInFlightQuery(
    const std::shared_ptr<QueryCache::Impl> &impl,
    const std::string &key,
    bool isInitiator,
    const std::shared_ptr<QueryCacheExceptionCallback>
        &exceptionCallbackHolder,
    const std::exception_ptr &error)
{
    std::vector<std::pair<QueryCacheCallback, QueryCacheExceptionCallback>>
        waiters;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (isInitiator)
        {
            auto it = impl->inFlight.find(key);
            if (it != impl->inFlight.end())
            {
                waiters = std::move(it->second.waiters);
                impl->inFlight.erase(it);
            }
        }
    }
    if (waiters.empty())
    {
        invokeExceptionSafely(*exceptionCallbackHolder, error);
        return;
    }
    for (auto &waiter : waiters)
    {
        invokeExceptionSafely(waiter.second, error);
    }
}

}

QueryCache::QueryCache(QueryCacheOptions options)
    : impl_(std::make_shared<Impl>(std::move(options)))
{
}

QueryCache::~QueryCache() = default;

void QueryCache::setRedisClient(nosql::RedisClientPtr client)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->redis = std::move(client);
}

bool QueryCache::hasRedisClient() const noexcept
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->redis != nullptr;
}

std::string QueryCache::currentTenantId()
{
    return tenantIdImpl();
}

bool QueryCache::isSelectOnlySql(std::string_view sql)
{
    const std::string_view body = stripLeadingComments(sql);
    if (!startsWithKeyword(body, "select") &&
        !startsWithKeyword(body, "with"))
    {
        return false;
    }
    const size_t semicolon = sql.find(';');
    if (semicolon != std::string_view::npos)
    {
        std::string_view rest = sql.substr(semicolon + 1);
        rest = stripLeadingComments(rest);
        if (!rest.empty())
        {
            return false;
        }
    }
    return !containsWriteKeyword(sql);
}

std::string QueryCache::makeCacheKey(
    std::string_view tenant,
    std::string_view sql,
    const std::vector<JsonValue> &parameters)
{
    ultrantor::Blake3 hasher;
    auto addField = [&hasher](char tag, std::string_view data) {
        const char header[9] = {tag,
                                static_cast<char>(data.size() & 0xff),
                                static_cast<char>((data.size() >> 8) & 0xff),
                                static_cast<char>((data.size() >> 16) & 0xff),
                                static_cast<char>((data.size() >> 24) & 0xff),
                                static_cast<char>((data.size() >> 32) & 0xff),
                                static_cast<char>((data.size() >> 40) & 0xff),
                                static_cast<char>((data.size() >> 48) & 0xff),
                                static_cast<char>((data.size() >> 56) & 0xff)};
        hasher.update(header, sizeof(header));
        if (!data.empty())
        {
            hasher.update(data.data(), data.size());
        }
    };
    addField('V', "1");
    addField('T', tenant);
    addField('S', sql);
    for (const auto &parameter : parameters)
    {
        char typeTag = '?';
        const std::string text = paramCanonicalText(parameter, typeTag);
        addField(typeTag, text);
    }
    const auto digest = hasher.digest();
    return drogon::utils::binaryStringToHex(digest.data(), digest.size(), true);
}

void QueryCache::execSelectAsync(DbClientPtr client,
                                 std::string sql,
                                 std::vector<JsonValue> parameters,
                                 std::vector<std::string> tags,
                                 QueryCacheCallback &&resultCallback,
                                 QueryCacheExceptionCallback &&exceptionCallback,
                                 std::optional<std::chrono::milliseconds> ttl)
{
    execSelectAsyncImpl(impl_, std::move(client), std::move(sql),
                        std::move(parameters), std::move(tags),
                        std::move(resultCallback),
                        std::move(exceptionCallback), ttl);
}

void QueryCache::execSelectAsyncImpl(
    std::shared_ptr<Impl> impl,
    DbClientPtr client,
    std::string sql,
    std::vector<JsonValue> parameters,
    std::vector<std::string> tags,
    QueryCacheCallback &&resultCallback,
    QueryCacheExceptionCallback &&exceptionCallback,
    std::optional<std::chrono::milliseconds> ttl)
{
    if (!client)
    {
        invokeExceptionSafely(
            exceptionCallback,
            std::make_exception_ptr(UsageError("QueryCache needs a DbClient")));
        return;
    }
    if (!isSelectOnlySql(sql))
    {
        invokeExceptionSafely(
            exceptionCallback,
            std::make_exception_ptr(
                UsageError("QueryCache accepts SELECT statements only")));
        return;
    }
    const std::chrono::milliseconds ttlValue = effectiveTtl(impl, ttl);
    const std::string key = makeCacheKey(currentTenantId(), sql, parameters);
    if (auto hit = impl->l1.get(key))
    {
        impl->l1Hits.fetch_add(1, std::memory_order_relaxed);
        // Zero-copy hit: shared entry is immutable, so fromCache/source
        // keep their store-time values on this path.
        invokeResultSafely(resultCallback, **hit);
        return;
    }
    auto resultCallbackHolder = std::make_shared<QueryCacheCallback>(
        std::move(resultCallback));
    auto exceptionCallbackHolder =
        std::make_shared<QueryCacheExceptionCallback>(
            std::move(exceptionCallback));

    // Single-flight (O1): coalesce concurrent misses on the same key into
    // one DB round trip. A joiner must carry a tag set that is a subset of
    // the in-flight record's tags (the stored entry is indexed under the
    // initiator's tags); otherwise the request runs its own independent
    // query (pre-coalescing behavior for that corner case).
    bool isInitiator = false;
    bool isJoiner = false;
    QueryCache::Impl::StoreSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        auto it = impl->inFlight.find(key);
        if (it != impl->inFlight.end())
        {
            bool subset = true;
            for (const auto &tag : tags)
            {
                if (std::find(it->second.tags.begin(),
                              it->second.tags.end(),
                              tag) == it->second.tags.end())
                {
                    subset = false;
                    break;
                }
            }
            if (subset)
            {
                it->second.waiters.emplace_back(*resultCallbackHolder,
                                                *exceptionCallbackHolder);
                isJoiner = true;
            }
            else
            {
                snapshot = captureStoreSnapshotLocked(*impl, key, tags);
            }
        }
        else
        {
            snapshot = captureStoreSnapshotLocked(*impl, key, tags);
            QueryCache::Impl::InFlightQuery record;
            record.tags = tags;
            record.ttl = ttlValue;
            record.waiters.emplace_back(*resultCallbackHolder,
                                        *exceptionCallbackHolder);
            impl->inFlight.emplace(key, std::move(record));
            isInitiator = true;
        }
    }
    if (isJoiner)
    {
        // The record owner completes this query (store + delivery).
        return;
    }
    auto runDb = [impl,
                  client,
                  sql = std::move(sql),
                  parameters = std::move(parameters),
                  tags = std::move(tags),
                  key,
                  ttlValue,
                  resultCallbackHolder,
                  exceptionCallbackHolder,
                  isInitiator,
                  snapshot]() mutable {
        impl->misses.fetch_add(1, std::memory_order_relaxed);
        impl->dbExecutions.fetch_add(1, std::memory_order_relaxed);
        auto binder = *client << sql;
        binder.reserveParameters(parameters.size());
        for (auto &parameter : parameters)
        {
            binder << parameter;
        }
        binder >> [impl,
                   key,
                   tags,
                   ttlValue,
                   resultCallbackHolder,
                   exceptionCallbackHolder,
                   isInitiator,
                   snapshot](const Result &result) {
            CachedQueryResult cached = materializeResult(result);
            cached.fromCache = false;
            cached.source = "db";
            auto shared =
                std::make_shared<const CachedQueryResult>(std::move(cached));
            storeEntry(impl, key, shared, tags, ttlValue, snapshot);
            completeInFlightQuery(impl,
                                  key,
                                  isInitiator,
                                  resultCallbackHolder,
                                  exceptionCallbackHolder,
                                  shared);
        };
        binder >> [impl,
                   key,
                   isInitiator,
                   exceptionCallbackHolder](const std::exception_ptr &error) {
            failInFlightQuery(impl,
                              key,
                              isInitiator,
                              exceptionCallbackHolder,
                              error);
        };
        binder.exec();
    };
    nosql::RedisClientPtr redis;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        redis = impl->redis;
    }
    if (!redis || ttlValue.count() <= 0)
    {
        runDb();
        return;
    }
    const std::string redisKey = redisKeyOf(impl->options.keyPrefix, key);
    redisGetEntryAsync(
        redis,
        redisKey,
        [impl,
         key,
         tags,
         ttlValue,
         runDb = std::move(runDb),
         resultCallbackHolder,
         exceptionCallbackHolder,
         snapshot,
         isInitiator](std::optional<std::string> payload) mutable {
            if (payload)
            {
                if (auto parsed = deserializeResult(*payload))
                {
                    if (snapshotStoreAllowed(impl, key, snapshot))
                    {
                        impl->l2Hits.fetch_add(1, std::memory_order_relaxed);
                        parsed->fromCache = true;
                        parsed->source = "l2";
                        auto shared =
                            std::make_shared<const CachedQueryResult>(
                                std::move(*parsed));
                        impl->l1.put(key, shared, ttlValue);
                        recordEntryTags(impl, key, tags);
                        completeInFlightQuery(impl,
                                              key,
                                              isInitiator,
                                              resultCallbackHolder,
                                              exceptionCallbackHolder,
                                              shared);
                        return;
                    }
                    // The snapshot went stale while the Redis round trip
                    // was in flight (invalidation/clear/tenant change):
                    // treat the L2 payload as uncached and hit the DB.
                }
            }
            runDb();
        });
}

CachedQueryResult QueryCache::execSelectSync(
    DbClientPtr client,
    const std::string &sql,
    const std::vector<JsonValue> &parameters,
    const std::vector<std::string> &tags,
    std::optional<std::chrono::milliseconds> ttl)
{
    if (!client)
    {
        throw UsageError("QueryCache needs a DbClient");
    }
    if (!isSelectOnlySql(sql))
    {
        throw UsageError("QueryCache accepts SELECT statements only");
    }
    auto impl = impl_;
    const std::chrono::milliseconds ttlValue = effectiveTtl(impl, ttl);
    const std::string key = makeCacheKey(currentTenantId(), sql, parameters);
    if (auto hit = impl->l1.get(key))
    {
        impl->l1Hits.fetch_add(1, std::memory_order_relaxed);
        CachedQueryResult out = **hit;
        out.fromCache = true;
        out.source = "l1";
        return out;
    }
    QueryCache::Impl::StoreSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        snapshot = captureStoreSnapshotLocked(*impl, key, tags);
    }
    nosql::RedisClientPtr redis;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        redis = impl->redis;
    }
    if (redis && ttlValue.count() > 0)
    {
        const std::string redisKey = redisKeyOf(impl->options.keyPrefix, key);
        try
        {
            auto payload = redis->execCommandSync(
                [](const nosql::RedisResult &result)
                    -> std::optional<std::string> {
                    if (result.isNil())
                    {
                        return std::nullopt;
                    }
                    return result.asString();
                },
                "GET %s",
                redisKey.c_str());
            if (payload)
            {
                if (auto parsed = deserializeResult(*payload))
                {
                    if (snapshotStoreAllowed(impl, key, snapshot))
                    {
                        impl->l2Hits.fetch_add(1,
                                               std::memory_order_relaxed);
                        parsed->fromCache = true;
                        parsed->source = "l2";
                        auto shared =
                            std::make_shared<const CachedQueryResult>(
                                std::move(*parsed));
                        impl->l1.put(key, shared, ttlValue);
                        recordEntryTags(impl, key, tags);
                        return *shared;
                    }
                    // Stale snapshot (invalidation/clear/tenant change
                    // during the blocking round trip): treat the L2
                    // payload as uncached and hit the database.
                }
            }
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "QueryCache: Redis L2 lookup failed for key "
                      << redisKey << ": " << e.what()
                      << " (falling back to database)";
        }
        catch (...)
        {
            LOG_ERROR << "QueryCache: Redis L2 lookup failed for key "
                      << redisKey << " (unknown exception, falling back "
                                  "to database)";
        }
    }
    impl->misses.fetch_add(1, std::memory_order_relaxed);
    impl->dbExecutions.fetch_add(1, std::memory_order_relaxed);
    Result result(nullptr);
    {
        auto binder = *client << sql;
        binder.reserveParameters(parameters.size());
        for (const auto &parameter : parameters)
        {
            binder << parameter;
        }
        binder << Mode::Blocking;
        binder >> [&result](const Result &r) { result = r; };
        binder.exec();
    }
    CachedQueryResult cached = materializeResult(result);
    cached.fromCache = false;
    cached.source = "db";
    auto shared =
        std::make_shared<const CachedQueryResult>(std::move(cached));
    storeEntry(impl, key, shared, tags, ttlValue, snapshot);
    return *shared;
}

size_t QueryCache::invalidateTag(const std::string &tag)
{
    auto impl = impl_;
    std::vector<std::string> keys;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        auto it = impl->tagToKeys.find(tag);
        if (it != impl->tagToKeys.end())
        {
            keys.assign(it->second.begin(), it->second.end());
            impl->tagToKeys.erase(it);
        }
        for (const auto &key : keys)
        {
            auto keyIt = impl->keyToTags.find(key);
            if (keyIt != impl->keyToTags.end())
            {
                auto &keyTags = keyIt->second;
                keyTags.erase(
                    std::remove(keyTags.begin(), keyTags.end(), tag),
                    keyTags.end());
                if (keyTags.empty())
                {
                    impl->keyToTags.erase(keyIt);
                }
            }
        }
        // Bump the invalidation epochs (M9): stores captured before this
        // invalidation (queries still in flight) are dropped instead of
        // resurrecting the just-invalidated rows.
        ++impl->invalidationCounter;
        impl->tagInvalidationEpochs[tag] = impl->invalidationCounter;
        for (const auto &key : keys)
        {
            impl->keyInvalidationEpochs[key] = impl->invalidationCounter;
        }
    }
    size_t removed = 0;
    for (const auto &key : keys)
    {
        if (impl->l1.erase(key))
        {
            ++removed;
        }
    }
    if (removed > 0)
    {
        impl->invalidations.fetch_add(removed, std::memory_order_relaxed);
    }
    nosql::RedisClientPtr redis;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        redis = impl->redis;
    }
    if (redis)
    {
        redisInvalidateTagAsync(impl, redis, tag);
    }
    return removed;
}

void QueryCache::invalidateKey(const std::string &cacheKey)
{
    auto impl = impl_;
    impl->l1.erase(cacheKey);
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        auto keyIt = impl->keyToTags.find(cacheKey);
        if (keyIt != impl->keyToTags.end())
        {
            for (const auto &tag : keyIt->second)
            {
                auto tagIt = impl->tagToKeys.find(tag);
                if (tagIt != impl->tagToKeys.end())
                {
                    tagIt->second.erase(cacheKey);
                    if (tagIt->second.empty())
                    {
                        impl->tagToKeys.erase(tagIt);
                    }
                }
            }
            impl->keyToTags.erase(keyIt);
        }
        // Bump the key's epoch (M9): an in-flight store captured for this
        // key before the invalidation is dropped.
        ++impl->invalidationCounter;
        impl->keyInvalidationEpochs[cacheKey] = impl->invalidationCounter;
    }
    impl->invalidations.fetch_add(1, std::memory_order_relaxed);
    nosql::RedisClientPtr redis;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        redis = impl->redis;
    }
    if (redis)
    {
        const std::string redisKey =
            redisKeyOf(impl->options.keyPrefix, cacheKey);
        redis->execCommandAsync(
            [](const nosql::RedisResult &) {},
            [](const nosql::RedisException &e) {
    LOG_WARN << "QueryCache: Redis cache operation failed: " << e.what();
},
            "DEL %s",
            redisKey.c_str());
    }
}

void QueryCache::clear()
{
    auto impl = impl_;
    std::vector<std::string> keys;
    std::vector<std::string> tags;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        // In-flight stores captured before this clear are dropped
        // (M9): snapshotStoreAllowed() compares the clear epoch.
        ++impl->clearCounter;
        keys.reserve(impl->keyToTags.size());
        for (const auto &entry : impl->keyToTags)
        {
            keys.push_back(entry.first);
        }
        tags.reserve(impl->tagToKeys.size());
        for (const auto &entry : impl->tagToKeys)
        {
            tags.push_back(entry.first);
        }
    }
    // l1.clear() invokes the eviction callback (which locks impl->mutex
    // per entry), so it must run without the lock held.
    impl->l1.clear();
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->tagToKeys.clear();
        impl->keyToTags.clear();
    }
    nosql::RedisClientPtr redis;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        redis = impl->redis;
    }
    if (redis)
    {
        // Also delete the L2 entries and tag sets: otherwise stale cached
        // rows resurrect from Redis after "clear" (M8). Keys whose L1
        // membership was already evicted before this call are not indexed
        // anymore and expire via their own Redis TTL instead.
        for (const auto &key : keys)
        {
            const std::string redisKey =
                redisKeyOf(impl->options.keyPrefix, key);
            redis->execCommandAsync(
                [](const nosql::RedisResult &) {},
                [](const nosql::RedisException &e) {
    LOG_WARN << "QueryCache: Redis cache operation failed: " << e.what();
},
                "DEL %s",
                redisKey.c_str());
        }
        for (const auto &tag : tags)
        {
            const std::string tagKey =
                redisTagKeyOf(impl->options.keyPrefix, tag);
            redis->execCommandAsync(
                [](const nosql::RedisResult &) {},
                [](const nosql::RedisException &e) {
    LOG_WARN << "QueryCache: Redis cache operation failed: " << e.what();
},
                "DEL %s",
                tagKey.c_str());
        }
    }
}

QueryCache::Stats QueryCache::stats() const
{
    Stats snapshot;
    snapshot.l1Hits = impl_->l1Hits.load(std::memory_order_relaxed);
    snapshot.l2Hits = impl_->l2Hits.load(std::memory_order_relaxed);
    snapshot.misses = impl_->misses.load(std::memory_order_relaxed);
    snapshot.dbExecutions = impl_->dbExecutions.load(std::memory_order_relaxed);
    snapshot.puts = impl_->puts.load(std::memory_order_relaxed);
    snapshot.invalidations = impl_->invalidations.load(std::memory_order_relaxed);
    return snapshot;
}

}
}
