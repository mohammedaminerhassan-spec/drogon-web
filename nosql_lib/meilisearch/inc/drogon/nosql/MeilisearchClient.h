#pragma once

#include <drogon/exports.h>
#include <drogon/nosql/MeilisearchException.h>
#include <drogon/nosql/MeilisearchResult.h>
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
struct [[nodiscard]] MeilisearchAwaiter
    : public CallbackAwaiter<MeilisearchResult>
{
    using MeilisearchFunction =
        std::function<void(MeilisearchResultCallback &&,
                           MeilisearchExceptionCallback &&)>;

    explicit MeilisearchAwaiter(MeilisearchFunction &&function)
        : function_(std::move(function))
    {
    }

    void await_suspend(std::coroutine_handle<> handle)
    {
        function_(
            [handle, this](const MeilisearchResult &result) {
                this->setValue(result);
                handle.resume();
            },
            [handle, this](const MeilisearchException &e) {
                LOG_ERROR << e.what();
                this->setException(std::make_exception_ptr(e));
                handle.resume();
            });
    }

  private:
    MeilisearchFunction function_;
};
}
#endif
struct MeilisearchOptions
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
class DROGON_EXPORT MeilisearchClient
{
  public:
    static std::shared_ptr<MeilisearchClient> newMeilisearchClient(
        const std::string &baseUrl,
        const MeilisearchOptions &options = {});

    virtual void ping(MeilisearchResultCallback &&resultCallback,
                      MeilisearchExceptionCallback &&exceptionCallback) = 0;
    virtual void health(MeilisearchResultCallback &&resultCallback,
                        MeilisearchExceptionCallback &&exceptionCallback) = 0;
    virtual void createIndex(const std::string &uid,
                             const std::string &primaryKey,
                             MeilisearchResultCallback &&resultCallback,
                             MeilisearchExceptionCallback &&exceptionCallback) = 0;
    virtual void getIndex(const std::string &uid,
                          MeilisearchResultCallback &&resultCallback,
                          MeilisearchExceptionCallback &&exceptionCallback) = 0;
    virtual void deleteIndex(const std::string &uid,
                             MeilisearchResultCallback &&resultCallback,
                             MeilisearchExceptionCallback &&exceptionCallback) = 0;
    virtual void indexDocuments(const std::string &uid,
                                const std::vector<JsonValue> &documents,
                                const std::string &primaryKey,
                                MeilisearchResultCallback &&resultCallback,
                                MeilisearchExceptionCallback &&exceptionCallback) = 0;
    virtual void getDocument(const std::string &uid,
                             const std::string &id,
                             MeilisearchResultCallback &&resultCallback,
                             MeilisearchExceptionCallback &&exceptionCallback) = 0;
    virtual void deleteDocument(const std::string &uid,
                                const std::string &id,
                                MeilisearchResultCallback &&resultCallback,
                                MeilisearchExceptionCallback &&exceptionCallback) = 0;
    virtual void deleteDocuments(const std::string &uid,
                                 const JsonValue &ids,
                                 MeilisearchResultCallback &&resultCallback,
                                 MeilisearchExceptionCallback &&exceptionCallback) = 0;
    virtual void search(const std::string &uid,
                        const JsonValue &query,
                        MeilisearchResultCallback &&resultCallback,
                        MeilisearchExceptionCallback &&exceptionCallback) = 0;

    virtual ~MeilisearchClient() = default;

    MeilisearchResult pingSync()
    {
        return syncCall([this](MeilisearchResultCallback &&cb,
                               MeilisearchExceptionCallback &&ecb) {
            ping(std::move(cb), std::move(ecb));
        });
    }
    MeilisearchResult healthSync()
    {
        return syncCall([this](MeilisearchResultCallback &&cb,
                               MeilisearchExceptionCallback &&ecb) {
            health(std::move(cb), std::move(ecb));
        });
    }
    MeilisearchResult createIndexSync(const std::string &uid,
                                      const std::string &primaryKey = "")
    {
        return syncCall([this, &uid, &primaryKey](
                            MeilisearchResultCallback &&cb,
                            MeilisearchExceptionCallback &&ecb) {
            createIndex(uid, primaryKey, std::move(cb), std::move(ecb));
        });
    }
    MeilisearchResult getIndexSync(const std::string &uid)
    {
        return syncCall([this, &uid](MeilisearchResultCallback &&cb,
                                     MeilisearchExceptionCallback &&ecb) {
            getIndex(uid, std::move(cb), std::move(ecb));
        });
    }
    MeilisearchResult deleteIndexSync(const std::string &uid)
    {
        return syncCall([this, &uid](MeilisearchResultCallback &&cb,
                                     MeilisearchExceptionCallback &&ecb) {
            deleteIndex(uid, std::move(cb), std::move(ecb));
        });
    }
    MeilisearchResult indexDocumentsSync(const std::string &uid,
                                         const std::vector<JsonValue> &documents,
                                         const std::string &primaryKey = "")
    {
        return syncCall([this, &uid, &documents, &primaryKey](
                            MeilisearchResultCallback &&cb,
                            MeilisearchExceptionCallback &&ecb) {
            indexDocuments(uid, documents, primaryKey, std::move(cb),
                           std::move(ecb));
        });
    }
    MeilisearchResult getDocumentSync(const std::string &uid,
                                      const std::string &id)
    {
        return syncCall([this, &uid, &id](MeilisearchResultCallback &&cb,
                                          MeilisearchExceptionCallback &&ecb) {
            getDocument(uid, id, std::move(cb), std::move(ecb));
        });
    }
    MeilisearchResult deleteDocumentSync(const std::string &uid,
                                         const std::string &id)
    {
        return syncCall([this, &uid, &id](MeilisearchResultCallback &&cb,
                                          MeilisearchExceptionCallback &&ecb) {
            deleteDocument(uid, id, std::move(cb), std::move(ecb));
        });
    }
    MeilisearchResult deleteDocumentsSync(const std::string &uid,
                                          const JsonValue &ids)
    {
        return syncCall([this, &uid, &ids](MeilisearchResultCallback &&cb,
                                           MeilisearchExceptionCallback &&ecb) {
            deleteDocuments(uid, ids, std::move(cb), std::move(ecb));
        });
    }
    MeilisearchResult searchSync(const std::string &uid, const JsonValue &query)
    {
        return syncCall([this, &uid, &query](MeilisearchResultCallback &&cb,
                                             MeilisearchExceptionCallback &&ecb) {
            search(uid, query, std::move(cb), std::move(ecb));
        });
    }

#ifdef __cpp_impl_coroutine
    internal::MeilisearchAwaiter pingCoro()
    {
        return internal::MeilisearchAwaiter(
            [this](MeilisearchResultCallback &&cb,
                   MeilisearchExceptionCallback &&ecb) {
                ping(std::move(cb), std::move(ecb));
            });
    }
    internal::MeilisearchAwaiter searchCoro(const std::string &uid,
                                            const JsonValue &query)
    {
        return internal::MeilisearchAwaiter(
            [this, uid, query](MeilisearchResultCallback &&cb,
                               MeilisearchExceptionCallback &&ecb) {
                search(uid, query, std::move(cb), std::move(ecb));
            });
    }
    internal::MeilisearchAwaiter indexDocumentsCoro(
        const std::string &uid,
        const std::vector<JsonValue> &documents,
        const std::string &primaryKey = "")
    {
        return internal::MeilisearchAwaiter(
            [this, uid, documents, primaryKey](MeilisearchResultCallback &&cb,
                                               MeilisearchExceptionCallback &&ecb) {
                indexDocuments(uid, documents, primaryKey, std::move(cb),
                               std::move(ecb));
            });
    }
    internal::MeilisearchAwaiter getDocumentCoro(const std::string &uid,
                                                 const std::string &id)
    {
        return internal::MeilisearchAwaiter(
            [this, uid, id](MeilisearchResultCallback &&cb,
                            MeilisearchExceptionCallback &&ecb) {
                getDocument(uid, id, std::move(cb), std::move(ecb));
            });
    }
#endif

  private:
    template <typename F>
    static MeilisearchResult syncCall(F &&call)
    {
        std::promise<MeilisearchResult> prom;
        auto future = prom.get_future();
        call(
            [&prom](const MeilisearchResult &result) {
                prom.set_value(result);
            },
            [&prom](const MeilisearchException &err) {
                prom.set_exception(std::make_exception_ptr(err));
            });
        return future.get();
    }
};

using MeilisearchClientPtr = std::shared_ptr<MeilisearchClient>;
}
}
