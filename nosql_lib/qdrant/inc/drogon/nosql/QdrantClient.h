#pragma once

#include <drogon/exports.h>
#include <drogon/nosql/QdrantException.h>
#include <drogon/nosql/QdrantResult.h>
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
struct [[nodiscard]] QdrantAwaiter : public CallbackAwaiter<QdrantResult>
{
    using QdrantFunction =
        std::function<void(QdrantResultCallback &&, QdrantExceptionCallback &&)>;

    explicit QdrantAwaiter(QdrantFunction &&function)
        : function_(std::move(function))
    {
    }

    void await_suspend(std::coroutine_handle<> handle)
    {
        function_(
            [handle, this](const QdrantResult &result) {
                this->setValue(result);
                handle.resume();
            },
            [handle, this](const QdrantException &e) {
                LOG_ERROR << e.what();
                this->setException(std::make_exception_ptr(e));
                handle.resume();
            });
    }

  private:
    QdrantFunction function_;
};
}
#endif
struct QdrantOptions
{
    std::string apiKey;
    std::string apiKeyHeader{"api-key"};
    std::string apiKeyScheme;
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
class DROGON_EXPORT QdrantClient
{
  public:
    static std::shared_ptr<QdrantClient> newQdrantClient(
        const std::string &baseUrl, const QdrantOptions &options = {});

    virtual void ping(QdrantResultCallback &&resultCallback,
                      QdrantExceptionCallback &&exceptionCallback) = 0;
    virtual void createCollection(const std::string &name,
                                  const JsonValue &config,
                                  QdrantResultCallback &&resultCallback,
                                  QdrantExceptionCallback &&exceptionCallback) = 0;
    virtual void deleteCollection(const std::string &name,
                                  QdrantResultCallback &&resultCallback,
                                  QdrantExceptionCallback &&exceptionCallback) = 0;
    virtual void getCollection(const std::string &name,
                               QdrantResultCallback &&resultCallback,
                               QdrantExceptionCallback &&exceptionCallback) = 0;
    virtual void upsertPoints(const std::string &collection,
                              const JsonValue &points,
                              QdrantResultCallback &&resultCallback,
                              QdrantExceptionCallback &&exceptionCallback) = 0;
    virtual void searchPoints(const std::string &collection,
                              const JsonValue &query,
                              QdrantResultCallback &&resultCallback,
                              QdrantExceptionCallback &&exceptionCallback) = 0;
    virtual void deletePoints(const std::string &collection,
                              const JsonValue &ids,
                              QdrantResultCallback &&resultCallback,
                              QdrantExceptionCallback &&exceptionCallback) = 0;
    virtual void scrollPoints(const std::string &collection,
                              const JsonValue &query,
                              QdrantResultCallback &&resultCallback,
                              QdrantExceptionCallback &&exceptionCallback) = 0;

    virtual ~QdrantClient() = default;

    QdrantResult pingSync()
    {
        return syncCall([this](QdrantResultCallback &&cb,
                               QdrantExceptionCallback &&ecb) {
            ping(std::move(cb), std::move(ecb));
        });
    }
    QdrantResult createCollectionSync(const std::string &name,
                                      const JsonValue &config)
    {
        return syncCall([this, &name, &config](QdrantResultCallback &&cb,
                                               QdrantExceptionCallback &&ecb) {
            createCollection(name, config, std::move(cb), std::move(ecb));
        });
    }
    QdrantResult deleteCollectionSync(const std::string &name)
    {
        return syncCall([this, &name](QdrantResultCallback &&cb,
                                      QdrantExceptionCallback &&ecb) {
            deleteCollection(name, std::move(cb), std::move(ecb));
        });
    }
    QdrantResult getCollectionSync(const std::string &name)
    {
        return syncCall([this, &name](QdrantResultCallback &&cb,
                                      QdrantExceptionCallback &&ecb) {
            getCollection(name, std::move(cb), std::move(ecb));
        });
    }
    QdrantResult upsertPointsSync(const std::string &collection,
                                  const JsonValue &points)
    {
        return syncCall([this, &collection, &points](
                            QdrantResultCallback &&cb,
                            QdrantExceptionCallback &&ecb) {
            upsertPoints(collection, points, std::move(cb), std::move(ecb));
        });
    }
    QdrantResult searchPointsSync(const std::string &collection,
                                  const JsonValue &query)
    {
        return syncCall([this, &collection, &query](
                            QdrantResultCallback &&cb,
                            QdrantExceptionCallback &&ecb) {
            searchPoints(collection, query, std::move(cb), std::move(ecb));
        });
    }
    QdrantResult deletePointsSync(const std::string &collection,
                                  const JsonValue &ids)
    {
        return syncCall([this, &collection, &ids](QdrantResultCallback &&cb,
                                                  QdrantExceptionCallback &&ecb) {
            deletePoints(collection, ids, std::move(cb), std::move(ecb));
        });
    }
    QdrantResult scrollPointsSync(const std::string &collection,
                                  const JsonValue &query)
    {
        return syncCall([this, &collection, &query](
                            QdrantResultCallback &&cb,
                            QdrantExceptionCallback &&ecb) {
            scrollPoints(collection, query, std::move(cb), std::move(ecb));
        });
    }

#ifdef __cpp_impl_coroutine
    internal::QdrantAwaiter pingCoro()
    {
        return internal::QdrantAwaiter(
            [this](QdrantResultCallback &&cb, QdrantExceptionCallback &&ecb) {
                ping(std::move(cb), std::move(ecb));
            });
    }
    internal::QdrantAwaiter searchPointsCoro(const std::string &collection,
                                             const JsonValue &query)
    {
        return internal::QdrantAwaiter(
            [this, collection, query](QdrantResultCallback &&cb,
                                      QdrantExceptionCallback &&ecb) {
                searchPoints(collection, query, std::move(cb), std::move(ecb));
            });
    }
    internal::QdrantAwaiter upsertPointsCoro(const std::string &collection,
                                             const JsonValue &points)
    {
        return internal::QdrantAwaiter(
            [this, collection, points](QdrantResultCallback &&cb,
                                       QdrantExceptionCallback &&ecb) {
                upsertPoints(collection, points, std::move(cb), std::move(ecb));
            });
    }
#endif

  private:
    template <typename F>
    static QdrantResult syncCall(F &&call)
    {
        std::promise<QdrantResult> prom;
        auto future = prom.get_future();
        call(
            [&prom](const QdrantResult &result) { prom.set_value(result); },
            [&prom](const QdrantException &err) {
                prom.set_exception(std::make_exception_ptr(err));
            });
        return future.get();
    }
};

using QdrantClientPtr = std::shared_ptr<QdrantClient>;
}
}
