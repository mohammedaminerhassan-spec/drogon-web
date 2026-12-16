#pragma once

#include <drogon/exports.h>
#include <drogon/nosql/ElasticsearchException.h>
#include <drogon/nosql/ElasticsearchResult.h>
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
struct [[nodiscard]] ElasticsearchAwaiter
    : public CallbackAwaiter<ElasticsearchResult>
{
    using ElasticsearchFunction =
        std::function<void(ElasticsearchResultCallback &&,
                           ElasticsearchExceptionCallback &&)>;

    explicit ElasticsearchAwaiter(ElasticsearchFunction &&function)
        : function_(std::move(function))
    {
    }

    void await_suspend(std::coroutine_handle<> handle)
    {
        function_(
            [handle, this](const ElasticsearchResult &result) {
                this->setValue(result);
                handle.resume();
            },
            [handle, this](const ElasticsearchException &e) {
                LOG_ERROR << e.what();
                this->setException(std::make_exception_ptr(e));
                handle.resume();
            });
    }

  private:
    ElasticsearchFunction function_;
};
}
#endif
struct ElasticsearchOptions
{
    std::string username;
    std::string password;
    std::string apiKey;
    std::string apiKeyHeader{"Authorization"};
    std::string apiKeyScheme{"ApiKey"};
    std::map<std::string, std::string> headers;
    double timeout{30.0};
    size_t maxResponseBytes{64 * 1024 * 1024};
    // Maximum REQUEST body size (bulk/bulkRaw ndjson). 0 (the default)
    // keeps the previous behavior of bounding the request with
    // maxResponseBytes (request/response caps were conflated); set it to
    // enforce an independent request cap (e.g. a large bulk body with a
    // small response cap, or vice versa).
    size_t maxRequestBytes{0};
    size_t poolSize{8};
    size_t maxInFlight{0};
    bool validateCert{true};
    ultrantor::EventLoop *loop{nullptr};
};
class DROGON_EXPORT ElasticsearchClient
{
  public:
    static std::shared_ptr<ElasticsearchClient> newElasticsearchClient(
        const std::string &baseUrl,
        const ElasticsearchOptions &options = {});

    virtual void ping(ElasticsearchResultCallback &&resultCallback,
                      ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void health(const std::string &index,
                        ElasticsearchResultCallback &&resultCallback,
                        ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void createIndex(const std::string &index,
                             const JsonValue &settings,
                             ElasticsearchResultCallback &&resultCallback,
                             ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void deleteIndex(const std::string &index,
                             ElasticsearchResultCallback &&resultCallback,
                             ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void indexExists(const std::string &index,
                             ElasticsearchResultCallback &&resultCallback,
                             ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void indexDocument(const std::string &index,
                               const std::string &id,
                               const JsonValue &document,
                               ElasticsearchResultCallback &&resultCallback,
                               ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void getDocument(const std::string &index,
                             const std::string &id,
                             ElasticsearchResultCallback &&resultCallback,
                             ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void updateDocument(const std::string &index,
                                const std::string &id,
                                const JsonValue &update,
                                ElasticsearchResultCallback &&resultCallback,
                                ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void deleteDocument(const std::string &index,
                                const std::string &id,
                                ElasticsearchResultCallback &&resultCallback,
                                ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void search(const std::string &index,
                        const JsonValue &query,
                        ElasticsearchResultCallback &&resultCallback,
                        ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void count(const std::string &index,
                       const JsonValue &query,
                       ElasticsearchResultCallback &&resultCallback,
                       ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void bulk(const std::string &index,
                      const std::vector<JsonValue> &operations,
                      ElasticsearchResultCallback &&resultCallback,
                      ElasticsearchExceptionCallback &&exceptionCallback) = 0;
    virtual void bulkRaw(const std::string &index,
                         std::string ndjsonBody,
                         ElasticsearchResultCallback &&resultCallback,
                         ElasticsearchExceptionCallback &&exceptionCallback) = 0;

    virtual ~ElasticsearchClient() = default;

    ElasticsearchResult pingSync()
    {
        return syncCall([this](ElasticsearchResultCallback &&cb,
                               ElasticsearchExceptionCallback &&ecb) {
            ping(std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult healthSync(const std::string &index = "")
    {
        return syncCall([this, &index](ElasticsearchResultCallback &&cb,
                                       ElasticsearchExceptionCallback &&ecb) {
            health(index, std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult createIndexSync(const std::string &index,
                                        const JsonValue &settings)
    {
        return syncCall([this, &index, &settings](
                            ElasticsearchResultCallback &&cb,
                            ElasticsearchExceptionCallback &&ecb) {
            createIndex(index, settings, std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult deleteIndexSync(const std::string &index)
    {
        return syncCall([this, &index](ElasticsearchResultCallback &&cb,
                                       ElasticsearchExceptionCallback &&ecb) {
            deleteIndex(index, std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult indexExistsSync(const std::string &index)
    {
        return syncCall([this, &index](ElasticsearchResultCallback &&cb,
                                       ElasticsearchExceptionCallback &&ecb) {
            indexExists(index, std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult indexDocumentSync(const std::string &index,
                                          const std::string &id,
                                          const JsonValue &document)
    {
        return syncCall([this, &index, &id, &document](
                            ElasticsearchResultCallback &&cb,
                            ElasticsearchExceptionCallback &&ecb) {
            indexDocument(index, id, document, std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult getDocumentSync(const std::string &index,
                                        const std::string &id)
    {
        return syncCall([this, &index, &id](
                            ElasticsearchResultCallback &&cb,
                            ElasticsearchExceptionCallback &&ecb) {
            getDocument(index, id, std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult updateDocumentSync(const std::string &index,
                                           const std::string &id,
                                           const JsonValue &update)
    {
        return syncCall([this, &index, &id, &update](
                            ElasticsearchResultCallback &&cb,
                            ElasticsearchExceptionCallback &&ecb) {
            updateDocument(index, id, update, std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult deleteDocumentSync(const std::string &index,
                                           const std::string &id)
    {
        return syncCall([this, &index, &id](
                            ElasticsearchResultCallback &&cb,
                            ElasticsearchExceptionCallback &&ecb) {
            deleteDocument(index, id, std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult searchSync(const std::string &index,
                                   const JsonValue &query)
    {
        return syncCall([this, &index, &query](
                            ElasticsearchResultCallback &&cb,
                            ElasticsearchExceptionCallback &&ecb) {
            search(index, query, std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult countSync(const std::string &index = "",
                                  const JsonValue &query = JsonValue())
    {
        return syncCall([this, &index, &query](
                            ElasticsearchResultCallback &&cb,
                            ElasticsearchExceptionCallback &&ecb) {
            count(index, query, std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult bulkSync(const std::string &index,
                                 const std::vector<JsonValue> &operations)
    {
        return syncCall([this, &index, &operations](
                            ElasticsearchResultCallback &&cb,
                            ElasticsearchExceptionCallback &&ecb) {
            bulk(index, operations, std::move(cb), std::move(ecb));
        });
    }
    ElasticsearchResult bulkRawSync(const std::string &index,
                                    const std::string &ndjsonBody)
    {
        return syncCall([this, &index, &ndjsonBody](
                            ElasticsearchResultCallback &&cb,
                            ElasticsearchExceptionCallback &&ecb) {
            bulkRaw(index, ndjsonBody, std::move(cb), std::move(ecb));
        });
    }

#ifdef __cpp_impl_coroutine
    internal::ElasticsearchAwaiter pingCoro()
    {
        return internal::ElasticsearchAwaiter(
            [this](ElasticsearchResultCallback &&cb,
                   ElasticsearchExceptionCallback &&ecb) {
                ping(std::move(cb), std::move(ecb));
            });
    }
    internal::ElasticsearchAwaiter healthCoro(const std::string &index = "")
    {
        return internal::ElasticsearchAwaiter(
            [this, index](ElasticsearchResultCallback &&cb,
                          ElasticsearchExceptionCallback &&ecb) {
                health(index, std::move(cb), std::move(ecb));
            });
    }
    internal::ElasticsearchAwaiter searchCoro(const std::string &index,
                                              const JsonValue &query)
    {
        return internal::ElasticsearchAwaiter(
            [this, index, query](ElasticsearchResultCallback &&cb,
                                 ElasticsearchExceptionCallback &&ecb) {
                search(index, query, std::move(cb), std::move(ecb));
            });
    }
    internal::ElasticsearchAwaiter indexDocumentCoro(const std::string &index,
                                                     const std::string &id,
                                                     const JsonValue &document)
    {
        return internal::ElasticsearchAwaiter(
            [this, index, id, document](ElasticsearchResultCallback &&cb,
                                        ElasticsearchExceptionCallback &&ecb) {
                indexDocument(index, id, document, std::move(cb),
                              std::move(ecb));
            });
    }
    internal::ElasticsearchAwaiter getDocumentCoro(const std::string &index,
                                                   const std::string &id)
    {
        return internal::ElasticsearchAwaiter(
            [this, index, id](ElasticsearchResultCallback &&cb,
                              ElasticsearchExceptionCallback &&ecb) {
                getDocument(index, id, std::move(cb), std::move(ecb));
            });
    }
    internal::ElasticsearchAwaiter bulkCoro(
        const std::string &index, const std::vector<JsonValue> &operations)
    {
        return internal::ElasticsearchAwaiter(
            [this, index, operations](ElasticsearchResultCallback &&cb,
                                      ElasticsearchExceptionCallback &&ecb) {
                bulk(index, operations, std::move(cb), std::move(ecb));
            });
    }
#endif

  private:
    template <typename F>
    static ElasticsearchResult syncCall(F &&call)
    {
        std::promise<ElasticsearchResult> prom;
        auto future = prom.get_future();
        call(
            [&prom](const ElasticsearchResult &result) {
                prom.set_value(result);
            },
            [&prom](const ElasticsearchException &err) {
                prom.set_exception(std::make_exception_ptr(err));
            });
        return future.get();
    }
};

using ElasticsearchClientPtr = std::shared_ptr<ElasticsearchClient>;
}
}
