#pragma once

#include <drogon/exports.h>
#include <drogon/nosql/MongoException.h>
#include <drogon/nosql/MongoResult.h>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#ifdef __cpp_impl_coroutine
#include <drogon/utils/coroutine.h>
#include <trantor/utils/Logger.h>
#endif

namespace drogon
{
namespace nosql
{
#ifdef __cpp_impl_coroutine
namespace internal
{
// Mirrors RedisAwaiter: suspends until the operation's callback
// fires on the worker thread, then resumes the calling coroutine
// (on that worker thread). The implementation never invokes
// callbacks inline, so handle.resume() cannot re-enter
// await_suspend.
struct [[nodiscard]] MongoAwaiter : public CallbackAwaiter<MongoResult>
{
    using MongoFunction =
        std::function<void(MongoResultCallback &&, MongoExceptionCallback &&)>;

    explicit MongoAwaiter(MongoFunction &&function)
        : function_(std::move(function))
    {
    }

    void await_suspend(std::coroutine_handle<> handle)
    {
        function_(
            [handle, this](const MongoResult &result) {
                this->setValue(result);
                handle.resume();
            },
            [handle, this](const MongoException &e) {
                LOG_ERROR << e.what();
                this->setException(std::make_exception_ptr(e));
                handle.resume();
            });
    }

  private:
    MongoFunction function_;
};
}  // namespace internal
#endif
/**
 * @brief Async MongoDB client backed by libmongoc (system libmongoc-1.0).
 *
 * API conventions mirror RedisClient: a factory returning
 * shared_ptr<MongoClient>, result/exception callback pairs
 * (MongoResultCallback / MongoExceptionCallback), and sync wrappers
 * built on the async API like DbClient's blocking calls.
 *
 * Inputs are drogon Json::Value documents (objects; a null filter
 * means the empty {} filter). The implementation stringifies them and
 * converts with libbson bson_new_from_json(), and converts results
 * back with bson_as_relaxed_extended_json() + a jsoncpp reader.
 * Conversion limits follow from that round trip: numbers become
 * int64/double as JSON numbers, nested documents/arrays are fine,
 * but BSON-only types (ObjectId, dates, decimal128, binary, ...)
 * surface in Extended JSON wrapper form (e.g. {"$oid": "hex"}), and
 * update documents must be objects (pipeline/array updates are not
 * supported through this API).
 *
 * Threading: the underlying mongoc_client_pool_t is thread-safe;
 * each operation pops a client from the pool on its own worker
 * thread, drains eagerly, returns the client to the pool, and only
 * then invokes the callback. mongoc_client_t and cursors are never
 * shared across threads or operations. Callbacks therefore run on a
 * worker thread, NOT on a drogon event loop: hop back (e.g. via
 * app().getLoop()->queueInLoop(...)) before touching loop-bound
 * state, and callbacks must not throw. Argument validation also
 * happens on the worker thread, so callbacks are never invoked
 * inline on the calling thread (except a worker-thread creation
 * failure, which is reported through the exception callback
 * synchronously). A MongoClientPtr may be shared freely between
 * threads. Pool sizing and timeouts are URI options, e.g.
 * "mongodb://host:27017/?maxPoolSize=20&connectTimeoutMS=5000".
 *
 * Find results are eager and capped: find() drains at most maxDocs
 * documents (default kDefaultMaxDocs; 0 means unlimited -- avoid on
 * large collections) and returns them all in one MongoResult. There
 * is no streaming cursor API. The extended find() overload adds
 * server-side skip and sort (sort is a Json object such as
 * {"created_at": -1}); a null sort means no sorting.
 *
 * insertMany() is ordered (libmongoc/server default): documents are
 * inserted in order and the first error stops the batch. On failure
 * the exception callback fires and NO partial result is delivered,
 * but documents already inserted before the error stay inserted.
 * On success MongoResult::insertedIds() holds every _id in input
 * order. updateOne()/updateMany() accept an upsert flag; an
 * upserted document's _id is reported via MongoResult::upsertedId().
 *
 * Coroutine variants (pingCoro, insertOneCoro, findCoro, ...)
 * return internal::MongoAwaiter and are used with co_await; the
 * coroutine resumes on the worker thread when the callback fires.
 */
class DROGON_EXPORT MongoClient
{
  public:
    static constexpr size_t kDefaultMaxDocs = 1000;

    /**
     * @brief Create a client for the given MongoDB URI.
     *
     * @param connInfo URI such as "mongodb://user:pass@host:27017/db"
     * (pool sizing via URI options, see class documentation).
     * @return shared_ptr<MongoClient>
     * @throws MongoException on an invalid URI or if the connection
     * pool cannot be created. Server reachability is not checked
     * here; use ping() (libmongoc connects lazily).
     */
    static std::shared_ptr<MongoClient> newMongoClient(
        const std::string &connInfo);

    virtual void ping(MongoResultCallback &&resultCallback,
                      MongoExceptionCallback &&exceptionCallback) = 0;

    virtual void insertOne(const std::string &db,
                           const std::string &collection,
                           const Json::Value &document,
                           MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback) = 0;

    virtual void find(const std::string &db,
                      const std::string &collection,
                      const Json::Value &filter,
                      MongoResultCallback &&resultCallback,
                      MongoExceptionCallback &&exceptionCallback,
                      size_t maxDocs = kDefaultMaxDocs) = 0;

    virtual void findOne(const std::string &db,
                         const std::string &collection,
                         const Json::Value &filter,
                         MongoResultCallback &&resultCallback,
                         MongoExceptionCallback &&exceptionCallback) = 0;

    // Extended find: server-side skip + sort (null sort = unsorted).
    virtual void find(const std::string &db,
                      const std::string &collection,
                      const Json::Value &filter,
                      MongoResultCallback &&resultCallback,
                      MongoExceptionCallback &&exceptionCallback,
                      size_t maxDocs,
                      size_t skip,
                      const Json::Value &sort) = 0;

    virtual void insertMany(const std::string &db,
                            const std::string &collection,
                            const std::vector<Json::Value> &documents,
                            MongoResultCallback &&resultCallback,
                            MongoExceptionCallback &&exceptionCallback) = 0;

    virtual void updateOne(const std::string &db,
                           const std::string &collection,
                           const Json::Value &filter,
                           const Json::Value &update,
                           MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback,
                           bool upsert = false) = 0;

    virtual void updateMany(const std::string &db,
                            const std::string &collection,
                            const Json::Value &filter,
                            const Json::Value &update,
                            MongoResultCallback &&resultCallback,
                            MongoExceptionCallback &&exceptionCallback,
                            bool upsert = false) = 0;

    virtual void deleteOne(const std::string &db,
                           const std::string &collection,
                           const Json::Value &filter,
                           MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback) = 0;

    virtual void deleteMany(const std::string &db,
                            const std::string &collection,
                            const Json::Value &filter,
                            MongoResultCallback &&resultCallback,
                            MongoExceptionCallback &&exceptionCallback) = 0;

    virtual ~MongoClient() = default;

    // Blocking wrappers over the async API (DbClient execSqlSync
    // style). They block the calling thread until the worker thread
    // completes the operation and throw MongoException on failure.
    // Never call them from an event-loop thread.
    MongoResult pingSync()
    {
        return syncCall([this](MongoResultCallback &&cb,
                               MongoExceptionCallback &&ecb) {
            ping(std::move(cb), std::move(ecb));
        });
    }
    MongoResult insertOneSync(const std::string &db,
                              const std::string &collection,
                              const Json::Value &document)
    {
        return syncCall([this, &db, &collection, &document](
                            MongoResultCallback &&cb,
                            MongoExceptionCallback &&ecb) {
            insertOne(db, collection, document, std::move(cb),
                      std::move(ecb));
        });
    }
    MongoResult findSync(const std::string &db,
                         const std::string &collection,
                         const Json::Value &filter,
                         size_t maxDocs = kDefaultMaxDocs)
    {
        return syncCall([this, &db, &collection, &filter, maxDocs](
                            MongoResultCallback &&cb,
                            MongoExceptionCallback &&ecb) {
            find(db, collection, filter, std::move(cb), std::move(ecb),
                 maxDocs);
        });
    }
    MongoResult findOneSync(const std::string &db,
                            const std::string &collection,
                            const Json::Value &filter)
    {
        return syncCall([this, &db, &collection, &filter](
                            MongoResultCallback &&cb,
                            MongoExceptionCallback &&ecb) {
            findOne(db, collection, filter, std::move(cb), std::move(ecb));
        });
    }
    MongoResult findSync(const std::string &db,
                         const std::string &collection,
                         const Json::Value &filter,
                         size_t maxDocs,
                         size_t skip,
                         const Json::Value &sort)
    {
        return syncCall([this, &db, &collection, &filter, maxDocs, skip,
                         &sort](MongoResultCallback &&cb,
                                MongoExceptionCallback &&ecb) {
            find(db, collection, filter, std::move(cb), std::move(ecb),
                 maxDocs, skip, sort);
        });
    }
    MongoResult insertManySync(const std::string &db,
                               const std::string &collection,
                               const std::vector<Json::Value> &documents)
    {
        return syncCall([this, &db, &collection, &documents](
                            MongoResultCallback &&cb,
                            MongoExceptionCallback &&ecb) {
            insertMany(db, collection, documents, std::move(cb),
                       std::move(ecb));
        });
    }
    MongoResult updateOneSync(const std::string &db,
                              const std::string &collection,
                              const Json::Value &filter,
                              const Json::Value &update,
                              bool upsert = false)
    {
        return syncCall([this, &db, &collection, &filter, &update, upsert](
                            MongoResultCallback &&cb,
                            MongoExceptionCallback &&ecb) {
            updateOne(db, collection, filter, update, std::move(cb),
                      std::move(ecb), upsert);
        });
    }
    MongoResult updateManySync(const std::string &db,
                               const std::string &collection,
                               const Json::Value &filter,
                               const Json::Value &update,
                               bool upsert = false)
    {
        return syncCall([this, &db, &collection, &filter, &update, upsert](
                            MongoResultCallback &&cb,
                            MongoExceptionCallback &&ecb) {
            updateMany(db, collection, filter, update, std::move(cb),
                       std::move(ecb), upsert);
        });
    }
    MongoResult deleteOneSync(const std::string &db,
                              const std::string &collection,
                              const Json::Value &filter)
    {
        return syncCall([this, &db, &collection, &filter](
                            MongoResultCallback &&cb,
                            MongoExceptionCallback &&ecb) {
            deleteOne(db, collection, filter, std::move(cb),
                      std::move(ecb));
        });
    }
    MongoResult deleteManySync(const std::string &db,
                               const std::string &collection,
                               const Json::Value &filter)
    {
        return syncCall([this, &db, &collection, &filter](
                            MongoResultCallback &&cb,
                            MongoExceptionCallback &&ecb) {
            deleteMany(db, collection, filter, std::move(cb),
                       std::move(ecb));
        });
    }

#ifdef __cpp_impl_coroutine
    // Coroutine variants (DbClient execSqlCoro convention): the
    // awaiter suspends until the operation completes on its worker
    // thread, then resumes the coroutine there with the MongoResult,
    // or throws MongoException from co_await on failure. Arguments
    // are copied into the awaiter, so temporaries are safe to pass.
    internal::MongoAwaiter pingCoro()
    {
        return internal::MongoAwaiter(
            [this](MongoResultCallback &&cb, MongoExceptionCallback &&ecb) {
                ping(std::move(cb), std::move(ecb));
            });
    }
    internal::MongoAwaiter insertOneCoro(const std::string &db,
                                         const std::string &collection,
                                         const Json::Value &document)
    {
        return internal::MongoAwaiter(
            [this, db, collection, document](
                MongoResultCallback &&cb, MongoExceptionCallback &&ecb) {
                insertOne(db, collection, document, std::move(cb),
                          std::move(ecb));
            });
    }
    internal::MongoAwaiter insertManyCoro(
        const std::string &db,
        const std::string &collection,
        const std::vector<Json::Value> &documents)
    {
        return internal::MongoAwaiter(
            [this, db, collection, documents](
                MongoResultCallback &&cb, MongoExceptionCallback &&ecb) {
                insertMany(db, collection, documents, std::move(cb),
                           std::move(ecb));
            });
    }
    internal::MongoAwaiter findCoro(const std::string &db,
                                    const std::string &collection,
                                    const Json::Value &filter,
                                    size_t maxDocs = kDefaultMaxDocs)
    {
        return internal::MongoAwaiter(
            [this, db, collection, filter, maxDocs](
                MongoResultCallback &&cb, MongoExceptionCallback &&ecb) {
                find(db, collection, filter, std::move(cb), std::move(ecb),
                     maxDocs);
            });
    }
    internal::MongoAwaiter findCoro(const std::string &db,
                                    const std::string &collection,
                                    const Json::Value &filter,
                                    size_t maxDocs,
                                    size_t skip,
                                    const Json::Value &sort)
    {
        return internal::MongoAwaiter(
            [this, db, collection, filter, maxDocs, skip, sort](
                MongoResultCallback &&cb, MongoExceptionCallback &&ecb) {
                find(db, collection, filter, std::move(cb), std::move(ecb),
                     maxDocs, skip, sort);
            });
    }
    internal::MongoAwaiter findOneCoro(const std::string &db,
                                       const std::string &collection,
                                       const Json::Value &filter)
    {
        return internal::MongoAwaiter(
            [this, db, collection, filter](
                MongoResultCallback &&cb, MongoExceptionCallback &&ecb) {
                findOne(db, collection, filter, std::move(cb),
                        std::move(ecb));
            });
    }
    internal::MongoAwaiter updateOneCoro(const std::string &db,
                                         const std::string &collection,
                                         const Json::Value &filter,
                                         const Json::Value &update,
                                         bool upsert = false)
    {
        return internal::MongoAwaiter(
            [this, db, collection, filter, update, upsert](
                MongoResultCallback &&cb, MongoExceptionCallback &&ecb) {
                updateOne(db, collection, filter, update, std::move(cb),
                          std::move(ecb), upsert);
            });
    }
    internal::MongoAwaiter updateManyCoro(const std::string &db,
                                          const std::string &collection,
                                          const Json::Value &filter,
                                          const Json::Value &update,
                                          bool upsert = false)
    {
        return internal::MongoAwaiter(
            [this, db, collection, filter, update, upsert](
                MongoResultCallback &&cb, MongoExceptionCallback &&ecb) {
                updateMany(db, collection, filter, update, std::move(cb),
                           std::move(ecb), upsert);
            });
    }
    internal::MongoAwaiter deleteOneCoro(const std::string &db,
                                         const std::string &collection,
                                         const Json::Value &filter)
    {
        return internal::MongoAwaiter(
            [this, db, collection, filter](
                MongoResultCallback &&cb, MongoExceptionCallback &&ecb) {
                deleteOne(db, collection, filter, std::move(cb),
                          std::move(ecb));
            });
    }
    internal::MongoAwaiter deleteManyCoro(const std::string &db,
                                          const std::string &collection,
                                          const Json::Value &filter)
    {
        return internal::MongoAwaiter(
            [this, db, collection, filter](
                MongoResultCallback &&cb, MongoExceptionCallback &&ecb) {
                deleteMany(db, collection, filter, std::move(cb),
                           std::move(ecb));
            });
    }
#endif

  private:
    template <typename F>
    static MongoResult syncCall(F &&call)
    {
        std::promise<MongoResult> prom;
        auto future = prom.get_future();
        call(
            [&prom](const MongoResult &result) {
                prom.set_value(result);
            },
            [&prom](const MongoException &err) {
                prom.set_exception(std::make_exception_ptr(err));
            });
        return future.get();
    }
};

using MongoClientPtr = std::shared_ptr<MongoClient>;
}  // namespace nosql
}  // namespace drogon
