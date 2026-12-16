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
#include <ultrantor/utils/Logger.h>
#endif

namespace drogon
{
namespace nosql
{
#ifdef __cpp_impl_coroutine
namespace internal
{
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
}
#endif
using MongoRowCallback = std::function<void(const JsonValue &row)>;

class DROGON_EXPORT MongoClient
{
  public:
    static constexpr size_t kDefaultMaxDocs = 1000;
    static constexpr size_t kHardMaxDocs = 100000;
    static std::shared_ptr<MongoClient> newMongoClient(
        const std::string &connInfo);

    virtual void ping(MongoResultCallback &&resultCallback,
                      MongoExceptionCallback &&exceptionCallback) = 0;

    virtual void insertOne(const std::string &db,
                           const std::string &collection,
                           const JsonValue &document,
                           MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback) = 0;

    virtual void find(const std::string &db,
                      const std::string &collection,
                      const JsonValue &filter,
                      MongoResultCallback &&resultCallback,
                      MongoExceptionCallback &&exceptionCallback,
                      size_t maxDocs = kDefaultMaxDocs) = 0;

    virtual void findOne(const std::string &db,
                         const std::string &collection,
                         const JsonValue &filter,
                         MongoResultCallback &&resultCallback,
                         MongoExceptionCallback &&exceptionCallback) = 0;
    virtual void find(const std::string &db,
                      const std::string &collection,
                      const JsonValue &filter,
                      MongoResultCallback &&resultCallback,
                      MongoExceptionCallback &&exceptionCallback,
                      size_t maxDocs,
                      size_t skip,
                      const JsonValue &sort) = 0;

    virtual void insertMany(const std::string &db,
                            const std::string &collection,
                            const std::vector<JsonValue> &documents,
                            MongoResultCallback &&resultCallback,
                            MongoExceptionCallback &&exceptionCallback) = 0;

    virtual void updateOne(const std::string &db,
                           const std::string &collection,
                           const JsonValue &filter,
                           const JsonValue &update,
                           MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback,
                           bool upsert = false) = 0;

    virtual void updateMany(const std::string &db,
                            const std::string &collection,
                            const JsonValue &filter,
                            const JsonValue &update,
                            MongoResultCallback &&resultCallback,
                            MongoExceptionCallback &&exceptionCallback,
                            bool upsert = false) = 0;

    virtual void deleteOne(const std::string &db,
                           const std::string &collection,
                           const JsonValue &filter,
                           MongoResultCallback &&resultCallback,
                           MongoExceptionCallback &&exceptionCallback) = 0;

    virtual void deleteMany(const std::string &db,
                            const std::string &collection,
                            const JsonValue &filter,
                            MongoResultCallback &&resultCallback,
                            MongoExceptionCallback &&exceptionCallback) = 0;

    // Stream find results without materializing the whole result set:
    // rowCallback fires per document (on a worker thread) as the cursor
    // advances, then resultCallback fires once with an ok MongoResult
    // whose matchedCount is the number of rows delivered. maxDocs/skip/
    // sort follow find() semantics (0 maxDocs = no client cap). A throwing
    // rowCallback aborts the stream with kInternalError. The default
    // implementation materializes via find() and replays the rows;
    // MongoClientImpl overrides it with a true cursor stream.
    virtual void findStream(const std::string &db,
                            const std::string &collection,
                            const JsonValue &filter,
                            size_t maxDocs,
                            size_t skip,
                            const JsonValue &sort,
                            MongoRowCallback &&rowCallback,
                            MongoResultCallback &&resultCallback,
                            MongoExceptionCallback &&exceptionCallback)
    {
        find(db,
             collection,
             filter,
             [rowCallback = std::move(rowCallback),
              resultCallback = std::move(resultCallback)](
                 const MongoResult &result) mutable {
                 if (rowCallback)
                 {
                     for (const auto &doc : result.documents())
                     {
                         rowCallback(doc);
                     }
                 }
                 if (resultCallback)
                 {
                     resultCallback(result);
                 }
             },
             std::move(exceptionCallback),
             maxDocs,
             skip,
             sort);
    }

    // Per-client in-flight bound on top of the shared executor queue;
    // 0 (default) means only the shared queue bounds this client.
    virtual void setMaxInFlight(size_t /*maxInFlight*/)
    {
    }

    virtual ~MongoClient() = default;
    MongoResult pingSync()
    {
        return syncCall([this](MongoResultCallback &&cb,
                               MongoExceptionCallback &&ecb) {
            ping(std::move(cb), std::move(ecb));
        });
    }
    MongoResult insertOneSync(const std::string &db,
                              const std::string &collection,
                              const JsonValue &document)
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
                         const JsonValue &filter,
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
                            const JsonValue &filter)
    {
        return syncCall([this, &db, &collection, &filter](
                            MongoResultCallback &&cb,
                            MongoExceptionCallback &&ecb) {
            findOne(db, collection, filter, std::move(cb), std::move(ecb));
        });
    }
    MongoResult findSync(const std::string &db,
                         const std::string &collection,
                         const JsonValue &filter,
                         size_t maxDocs,
                         size_t skip,
                         const JsonValue &sort)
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
                               const std::vector<JsonValue> &documents)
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
                              const JsonValue &filter,
                              const JsonValue &update,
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
                               const JsonValue &filter,
                               const JsonValue &update,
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
                              const JsonValue &filter)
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
                               const JsonValue &filter)
    {
        return syncCall([this, &db, &collection, &filter](
                            MongoResultCallback &&cb,
                            MongoExceptionCallback &&ecb) {
            deleteMany(db, collection, filter, std::move(cb),
                       std::move(ecb));
        });
    }

#ifdef __cpp_impl_coroutine
    internal::MongoAwaiter pingCoro()
    {
        return internal::MongoAwaiter(
            [this](MongoResultCallback &&cb, MongoExceptionCallback &&ecb) {
                ping(std::move(cb), std::move(ecb));
            });
    }
    internal::MongoAwaiter insertOneCoro(const std::string &db,
                                         const std::string &collection,
                                         const JsonValue &document)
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
        const std::vector<JsonValue> &documents)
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
                                    const JsonValue &filter,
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
                                    const JsonValue &filter,
                                    size_t maxDocs,
                                    size_t skip,
                                    const JsonValue &sort)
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
                                       const JsonValue &filter)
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
                                         const JsonValue &filter,
                                         const JsonValue &update,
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
                                          const JsonValue &filter,
                                          const JsonValue &update,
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
                                         const JsonValue &filter)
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
                                          const JsonValue &filter)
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
}
}
