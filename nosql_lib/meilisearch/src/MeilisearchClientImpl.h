#pragma once

#include <drogon/HttpClient.h>
#include <drogon/nosql/MeilisearchClient.h>
#include <ultrantor/utils/NonCopyable.h>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{
class MeilisearchClientImpl final
    : public MeilisearchClient,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<MeilisearchClientImpl>
{
  public:
    MeilisearchClientImpl(std::string baseUrl, MeilisearchOptions options);
    ~MeilisearchClientImpl() override;

    void ping(MeilisearchResultCallback &&resultCallback,
              MeilisearchExceptionCallback &&exceptionCallback) override;
    void health(MeilisearchResultCallback &&resultCallback,
                MeilisearchExceptionCallback &&exceptionCallback) override;
    void createIndex(const std::string &uid,
                     const std::string &primaryKey,
                     MeilisearchResultCallback &&resultCallback,
                     MeilisearchExceptionCallback &&exceptionCallback) override;
    void getIndex(const std::string &uid,
                  MeilisearchResultCallback &&resultCallback,
                  MeilisearchExceptionCallback &&exceptionCallback) override;
    void deleteIndex(const std::string &uid,
                     MeilisearchResultCallback &&resultCallback,
                     MeilisearchExceptionCallback &&exceptionCallback) override;
    void indexDocuments(const std::string &uid,
                        const std::vector<JsonValue> &documents,
                        const std::string &primaryKey,
                        MeilisearchResultCallback &&resultCallback,
                        MeilisearchExceptionCallback &&exceptionCallback) override;
    void getDocument(const std::string &uid,
                     const std::string &id,
                     MeilisearchResultCallback &&resultCallback,
                     MeilisearchExceptionCallback &&exceptionCallback) override;
    void deleteDocument(const std::string &uid,
                        const std::string &id,
                        MeilisearchResultCallback &&resultCallback,
                        MeilisearchExceptionCallback &&exceptionCallback) override;
    void deleteDocuments(const std::string &uid,
                         const JsonValue &ids,
                         MeilisearchResultCallback &&resultCallback,
                         MeilisearchExceptionCallback &&exceptionCallback) override;
    void search(const std::string &uid,
                const JsonValue &query,
                MeilisearchResultCallback &&resultCallback,
                MeilisearchExceptionCallback &&exceptionCallback) override;

  private:
    using Operation = std::function<MeilisearchResult()>;
    void runOp(MeilisearchResultCallback &&resultCallback,
               MeilisearchExceptionCallback &&exceptionCallback,
               const Operation &operation);
    void launch(MeilisearchResultCallback &&resultCallback,
                MeilisearchExceptionCallback &&exceptionCallback,
                Operation operation,
                size_t payloadBytes = 0);
    MeilisearchResult doRequest(HttpMethod method,
                                const std::string &path,
                                const std::string &body);
    void appendQuery(HttpRequestPtr &req, const std::string &key,
                     const std::string &value) const;

    std::string baseUrl_;
    MeilisearchOptions options_;
    HttpClientPtr httpClient_;
    std::atomic<size_t> inFlightOps_{0};
};
}
}
