#pragma once

#include <drogon/exports.h>
#include <drogon/JsonValue.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/Exception.h>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#ifdef __cpp_impl_coroutine
#include <drogon/utils/coroutine.h>
#endif

namespace drogon
{
namespace nosql
{
class RedisClient;
using RedisClientPtr = std::shared_ptr<RedisClient>;
}
namespace orm
{
struct CachedQueryResult
{
    std::vector<std::string> columns;
    std::vector<std::vector<std::optional<std::string>>> rows;
    size_t affectedRows{0};
    unsigned long long insertId{0};
    bool fromCache{false};
    std::string source;

    size_t size() const noexcept
    {
        return rows.size();
    }
    bool empty() const noexcept
    {
        return rows.empty();
    }
    JsonValue toJson() const;
};

struct QueryCacheOptions
{
    size_t maxEntries{1024};
    size_t maxBytes{16 * 1024 * 1024};
    std::chrono::milliseconds defaultTtl{60000};
    std::string keyPrefix{"drogon:querycache:"};
};

using QueryCacheCallback = std::function<void(const CachedQueryResult &)>;
using QueryCacheExceptionCallback =
    std::function<void(const std::exception_ptr &)>;

#ifdef __cpp_impl_coroutine
namespace internal
{
struct [[nodiscard]] QueryCacheAwaiter
    : public CallbackAwaiter<CachedQueryResult>
{
    using QueryCacheFunction =
        std::function<void(QueryCacheCallback &&,
                           QueryCacheExceptionCallback &&)>;
    explicit QueryCacheAwaiter(QueryCacheFunction &&function)
        : function_(std::move(function))
    {
    }
    void await_suspend(std::coroutine_handle<> handle)
    {
        function_(
            [handle, this](const CachedQueryResult &result) {
                this->setValue(result);
                handle.resume();
            },
            [handle, this](const std::exception_ptr &e) {
                this->setException(e);
                handle.resume();
            });
    }

  private:
    QueryCacheFunction function_;
};
}
#endif
class DROGON_EXPORT QueryCache
{
  public:
    struct Stats
    {
        uint64_t l1Hits{0};
        uint64_t l2Hits{0};
        uint64_t misses{0};
        uint64_t dbExecutions{0};
        uint64_t puts{0};
        uint64_t invalidations{0};
    };

    explicit QueryCache(QueryCacheOptions options = {});
    ~QueryCache();

    QueryCache(const QueryCache &) = delete;
    QueryCache &operator=(const QueryCache &) = delete;

    void setRedisClient(nosql::RedisClientPtr client);
    bool hasRedisClient() const noexcept;

    void execSelectAsync(DbClientPtr client,
                         std::string sql,
                         std::vector<JsonValue> parameters,
                         std::vector<std::string> tags,
                         QueryCacheCallback &&resultCallback,
                         QueryCacheExceptionCallback &&exceptionCallback,
                         std::optional<std::chrono::milliseconds> ttl =
                             std::nullopt);
    CachedQueryResult execSelectSync(
        DbClientPtr client,
        const std::string &sql,
        const std::vector<JsonValue> &parameters,
        const std::vector<std::string> &tags = {},
        std::optional<std::chrono::milliseconds> ttl = std::nullopt);

#ifdef __cpp_impl_coroutine
    internal::QueryCacheAwaiter execSelectCoro(
        DbClientPtr client,
        std::string sql,
        std::vector<JsonValue> parameters,
        std::vector<std::string> tags = {},
        std::optional<std::chrono::milliseconds> ttl = std::nullopt)
    {
        return internal::QueryCacheAwaiter(
            [this, client = std::move(client), sql = std::move(sql),
             parameters = std::move(parameters), tags = std::move(tags),
             ttl](QueryCacheCallback &&rcb,
                  QueryCacheExceptionCallback &&ecb) mutable {
                execSelectAsync(client, std::move(sql),
                                std::move(parameters), std::move(tags),
                                std::move(rcb), std::move(ecb), ttl);
            });
    }
#endif
    size_t invalidateTag(const std::string &tag);
    void invalidateKey(const std::string &cacheKey);
    void clear();

    Stats stats() const;

    static std::string makeCacheKey(std::string_view tenant,
                                    std::string_view sql,
                                    const std::vector<JsonValue> &parameters);
    static std::string currentTenantId();
    static bool isSelectOnlySql(std::string_view sql);

  public:
    struct Impl;
    std::shared_ptr<Impl> impl_;
    void execSelectAsyncImpl(std::shared_ptr<Impl> impl,
                             DbClientPtr client,
                             std::string sql,
                             std::vector<JsonValue> parameters,
                             std::vector<std::string> tags,
                             QueryCacheCallback &&resultCallback,
                             QueryCacheExceptionCallback &&exceptionCallback,
                             std::optional<std::chrono::milliseconds> ttl);
};

}
}
