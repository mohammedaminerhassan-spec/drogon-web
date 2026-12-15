#pragma once

#include <drogon/HttpClient.h>
#include <drogon/nosql/ElasticsearchClient.h>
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
class ElasticsearchClientImpl final
    : public ElasticsearchClient,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<ElasticsearchClientImpl>
{
  public:
    ElasticsearchClientImpl(std::string baseUrl, ElasticsearchOptions options);
    ~ElasticsearchClientImpl() override;

    void ping(ElasticsearchResultCallback &&resultCallback,
              ElasticsearchExceptionCallback &&exceptionCallback) override;
    void health(const std::string &index,
                ElasticsearchResultCallback &&resultCallback,
                ElasticsearchExceptionCallback &&exceptionCallback) override;
    void createIndex(const std::string &index,
                     const JsonValue &settings,
                     ElasticsearchResultCallback &&resultCallback,
                     ElasticsearchExceptionCallback &&exceptionCallback) override;
    void deleteIndex(const std::string &index,
                     ElasticsearchResultCallback &&resultCallback,
                     ElasticsearchExceptionCallback &&exceptionCallback) override;
    void indexExists(const std::string &index,
                     ElasticsearchResultCallback &&resultCallback,
                     ElasticsearchExceptionCallback &&exceptionCallback) override;
    void indexDocument(const std::string &index,
                       const std::string &id,
                       const JsonValue &document,
                       ElasticsearchResultCallback &&resultCallback,
                       ElasticsearchExceptionCallback &&exceptionCallback) override;
    void getDocument(const std::string &index,
                     const std::string &id,
                     ElasticsearchResultCallback &&resultCallback,
                     ElasticsearchExceptionCallback &&exceptionCallback) override;
    void updateDocument(const std::string &index,
                        const std::string &id,
                        const JsonValue &update,
                        ElasticsearchResultCallback &&resultCallback,
                        ElasticsearchExceptionCallback &&exceptionCallback) override;
    void deleteDocument(const std::string &index,
                        const std::string &id,
                        ElasticsearchResultCallback &&resultCallback,
                        ElasticsearchExceptionCallback &&exceptionCallback) override;
    void search(const std::string &index,
                const JsonValue &query,
                ElasticsearchResultCallback &&resultCallback,
                ElasticsearchExceptionCallback &&exceptionCallback) override;
    void count(const std::string &index,
               const JsonValue &query,
               ElasticsearchResultCallback &&resultCallback,
               ElasticsearchExceptionCallback &&exceptionCallback) override;
    void bulk(const std::string &index,
              const std::vector<JsonValue> &operations,
              ElasticsearchResultCallback &&resultCallback,
              ElasticsearchExceptionCallback &&exceptionCallback) override;
    void bulkRaw(const std::string &index,
                 std::string ndjsonBody,
                 ElasticsearchResultCallback &&resultCallback,
                 ElasticsearchExceptionCallback &&exceptionCallback) override;

  private:
    using Operation = std::function<ElasticsearchResult()>;
    void runOp(ElasticsearchResultCallback &&resultCallback,
               ElasticsearchExceptionCallback &&exceptionCallback,
               const Operation &operation);
    void launch(ElasticsearchResultCallback &&resultCallback,
                ElasticsearchExceptionCallback &&exceptionCallback,
                Operation operation,
                size_t payloadBytes = 0);
    ElasticsearchResult doRequest(HttpMethod method,
                                  const std::string &path,
                                  const std::string &body,
                                  const std::string &contentType);
    ElasticsearchResult doPing();
    ElasticsearchResult doHealth(const std::string &index);
    ElasticsearchResult doCreateIndex(const std::string &index,
                                      const JsonValue &settings);
    ElasticsearchResult doDeleteIndex(const std::string &index);
    ElasticsearchResult doIndexExists(const std::string &index);
    ElasticsearchResult doIndexDocument(const std::string &index,
                                        const std::string &id,
                                        const JsonValue &document);
    ElasticsearchResult doGetDocument(const std::string &index,
                                      const std::string &id);
    ElasticsearchResult doUpdateDocument(const std::string &index,
                                         const std::string &id,
                                         const JsonValue &update);
    ElasticsearchResult doDeleteDocument(const std::string &index,
                                         const std::string &id);
    ElasticsearchResult doSearch(const std::string &index,
                                 const JsonValue &query);
    ElasticsearchResult doCount(const std::string &index,
                                const JsonValue &query);
    ElasticsearchResult doBulk(const std::string &index,
                               const std::vector<JsonValue> &operations);
    ElasticsearchResult doBulkRaw(const std::string &index,
                                  std::string ndjsonBody);

    std::string baseUrl_;
    ElasticsearchOptions options_;
    std::string authHeaderName_;
    std::string authHeaderValue_;
    HttpClientPtr httpClient_;
    std::atomic<size_t> inFlightOps_{0};
};
}
}
