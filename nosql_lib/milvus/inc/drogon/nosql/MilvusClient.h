#pragma once

#include <drogon/exports.h>
#include <drogon/nosql/MilvusException.h>
#include <drogon/nosql/MilvusResult.h>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#ifdef __cpp_impl_coroutine
#include <drogon/utils/coroutine.h>
#include <ultrantor/utils/Logger.h>
#endif

namespace ultrantor
{
class EventLoop;
}

namespace drogon
{
namespace nosql
{
#ifdef __cpp_impl_coroutine
namespace internal
{
struct [[nodiscard]] MilvusAwaiter : public CallbackAwaiter<MilvusResult>
{
    using MilvusFunction =
        std::function<void(MilvusResultCallback &&, MilvusExceptionCallback &&)>;

    explicit MilvusAwaiter(MilvusFunction &&function)
        : function_(std::move(function))
    {
    }

    void await_suspend(std::coroutine_handle<> handle)
    {
        function_(
            [handle, this](const MilvusResult &result) {
                this->setValue(result);
                handle.resume();
            },
            [handle, this](const MilvusException &e) {
                LOG_ERROR << e.what();
                this->setException(std::make_exception_ptr(e));
                handle.resume();
            });
    }

  private:
    MilvusFunction function_;
};
}
#endif
struct MilvusOptions
{
    std::string apiKey;
    std::string apiKeyHeader{"Authorization"};
    std::string apiKeyScheme{"Bearer"};
    std::map<std::string, std::string> headers;
    double timeout{30.0};
    size_t maxResponseBytes{64 * 1024 * 1024};
    size_t poolSize{8};
    // Per-client in-flight operation bound; 0 = only the shared bounded
    // executor queue bounds this client (the B4-2 behavior).
    size_t maxInFlight{0};
    bool validateCert{true};
    ultrantor::EventLoop *loop{nullptr};
};
class DROGON_EXPORT MilvusClient
{
  public:
    static std::shared_ptr<MilvusClient> newMilvusClient(
        const std::string &baseUrl, const MilvusOptions &options = {});

    virtual void ping(MilvusResultCallback &&resultCallback,
                      MilvusExceptionCallback &&exceptionCallback) = 0;
    virtual void createCollection(const std::string &collection,
                                  const JsonValue &schema,
                                  MilvusResultCallback &&resultCallback,
                                  MilvusExceptionCallback &&exceptionCallback) = 0;
    virtual void describeCollection(const std::string &collection,
                                    MilvusResultCallback &&resultCallback,
                                    MilvusExceptionCallback &&exceptionCallback) = 0;
    virtual void dropCollection(const std::string &collection,
                                MilvusResultCallback &&resultCallback,
                                MilvusExceptionCallback &&exceptionCallback) = 0;
    virtual void listCollections(MilvusResultCallback &&resultCallback,
                                 MilvusExceptionCallback &&exceptionCallback) = 0;
    virtual void insertEntities(const std::string &collection,
                                const JsonValue &rows,
                                const std::string &partitionName,
                                MilvusResultCallback &&resultCallback,
                                MilvusExceptionCallback &&exceptionCallback) = 0;
    virtual void upsertEntities(const std::string &collection,
                                const JsonValue &rows,
                                const std::string &partitionName,
                                MilvusResultCallback &&resultCallback,
                                MilvusExceptionCallback &&exceptionCallback) = 0;
    virtual void queryEntities(const std::string &collection,
                               const JsonValue &filter,
                               const std::vector<std::string> &outputFields,
                               int64_t limit,
                               MilvusResultCallback &&resultCallback,
                               MilvusExceptionCallback &&exceptionCallback) = 0;
    virtual void searchEntities(const std::string &collection,
                                const JsonValue &params,
                                MilvusResultCallback &&resultCallback,
                                MilvusExceptionCallback &&exceptionCallback) = 0;
    virtual void deleteEntities(const std::string &collection,
                                const JsonValue &filter,
                                MilvusResultCallback &&resultCallback,
                                MilvusExceptionCallback &&exceptionCallback) = 0;

    virtual ~MilvusClient() = default;

    MilvusResult pingSync()
    {
        return syncCall([this](MilvusResultCallback &&cb,
                               MilvusExceptionCallback &&ecb) {
            ping(std::move(cb), std::move(ecb));
        });
    }
    MilvusResult createCollectionSync(const std::string &collection,
                                      const JsonValue &schema)
    {
        return syncCall([this, &collection, &schema](
                            MilvusResultCallback &&cb,
                            MilvusExceptionCallback &&ecb) {
            createCollection(collection, schema, std::move(cb), std::move(ecb));
        });
    }
    MilvusResult describeCollectionSync(const std::string &collection)
    {
        return syncCall([this, &collection](MilvusResultCallback &&cb,
                                            MilvusExceptionCallback &&ecb) {
            describeCollection(collection, std::move(cb), std::move(ecb));
        });
    }
    MilvusResult dropCollectionSync(const std::string &collection)
    {
        return syncCall([this, &collection](MilvusResultCallback &&cb,
                                            MilvusExceptionCallback &&ecb) {
            dropCollection(collection, std::move(cb), std::move(ecb));
        });
    }
    MilvusResult listCollectionsSync()
    {
        return syncCall([this](MilvusResultCallback &&cb,
                               MilvusExceptionCallback &&ecb) {
            listCollections(std::move(cb), std::move(ecb));
        });
    }
    MilvusResult insertEntitiesSync(const std::string &collection,
                                    const JsonValue &rows,
                                    const std::string &partitionName = "")
    {
        return syncCall([this, &collection, &rows, &partitionName](
                            MilvusResultCallback &&cb,
                            MilvusExceptionCallback &&ecb) {
            insertEntities(collection, rows, partitionName, std::move(cb),
                           std::move(ecb));
        });
    }
    MilvusResult upsertEntitiesSync(const std::string &collection,
                                    const JsonValue &rows,
                                    const std::string &partitionName = "")
    {
        return syncCall([this, &collection, &rows, &partitionName](
                            MilvusResultCallback &&cb,
                            MilvusExceptionCallback &&ecb) {
            upsertEntities(collection, rows, partitionName, std::move(cb),
                           std::move(ecb));
        });
    }
    MilvusResult queryEntitiesSync(const std::string &collection,
                                   const JsonValue &filter,
                                   const std::vector<std::string> &outputFields,
                                   int64_t limit = 0)
    {
        return syncCall([this, &collection, &filter, &outputFields, limit](
                            MilvusResultCallback &&cb,
                            MilvusExceptionCallback &&ecb) {
            queryEntities(collection, filter, outputFields, limit,
                          std::move(cb), std::move(ecb));
        });
    }
    MilvusResult searchEntitiesSync(const std::string &collection,
                                    const JsonValue &params)
    {
        return syncCall([this, &collection, &params](
                            MilvusResultCallback &&cb,
                            MilvusExceptionCallback &&ecb) {
            searchEntities(collection, params, std::move(cb), std::move(ecb));
        });
    }
    MilvusResult deleteEntitiesSync(const std::string &collection,
                                    const JsonValue &filter)
    {
        return syncCall([this, &collection, &filter](
                            MilvusResultCallback &&cb,
                            MilvusExceptionCallback &&ecb) {
            deleteEntities(collection, filter, std::move(cb), std::move(ecb));
        });
    }

#ifdef __cpp_impl_coroutine
    internal::MilvusAwaiter pingCoro()
    {
        return internal::MilvusAwaiter(
            [this](MilvusResultCallback &&cb, MilvusExceptionCallback &&ecb) {
                ping(std::move(cb), std::move(ecb));
            });
    }
    internal::MilvusAwaiter searchEntitiesCoro(const std::string &collection,
                                               const JsonValue &params)
    {
        return internal::MilvusAwaiter(
            [this, collection, params](MilvusResultCallback &&cb,
                                       MilvusExceptionCallback &&ecb) {
                searchEntities(collection, params, std::move(cb),
                               std::move(ecb));
            });
    }
    internal::MilvusAwaiter insertEntitiesCoro(const std::string &collection,
                                               const JsonValue &rows,
                                               const std::string &partitionName = "")
    {
        return internal::MilvusAwaiter(
            [this, collection, rows, partitionName](MilvusResultCallback &&cb,
                                                    MilvusExceptionCallback &&ecb) {
                insertEntities(collection, rows, partitionName, std::move(cb),
                               std::move(ecb));
            });
    }
#endif

  private:
    template <typename F>
    static MilvusResult syncCall(F &&call)
    {
        std::promise<MilvusResult> prom;
        auto future = prom.get_future();
        call(
            [&prom](const MilvusResult &result) { prom.set_value(result); },
            [&prom](const MilvusException &err) {
                prom.set_exception(std::make_exception_ptr(err));
            });
        return future.get();
    }
};

using MilvusClientPtr = std::shared_ptr<MilvusClient>;
}
}
