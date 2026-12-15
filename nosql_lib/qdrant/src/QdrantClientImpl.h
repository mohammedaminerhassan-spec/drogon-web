#pragma once

#include <drogon/HttpClient.h>
#include <drogon/nosql/QdrantClient.h>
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
class QdrantClientImpl final
    : public QdrantClient,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<QdrantClientImpl>
{
  public:
    QdrantClientImpl(std::string baseUrl, QdrantOptions options);
    ~QdrantClientImpl() override;

    void ping(QdrantResultCallback &&resultCallback,
              QdrantExceptionCallback &&exceptionCallback) override;
    void createCollection(const std::string &name,
                          const JsonValue &config,
                          QdrantResultCallback &&resultCallback,
                          QdrantExceptionCallback &&exceptionCallback) override;
    void deleteCollection(const std::string &name,
                          QdrantResultCallback &&resultCallback,
                          QdrantExceptionCallback &&exceptionCallback) override;
    void getCollection(const std::string &name,
                       QdrantResultCallback &&resultCallback,
                       QdrantExceptionCallback &&exceptionCallback) override;
    void upsertPoints(const std::string &collection,
                      const JsonValue &points,
                      QdrantResultCallback &&resultCallback,
                      QdrantExceptionCallback &&exceptionCallback) override;
    void searchPoints(const std::string &collection,
                      const JsonValue &query,
                      QdrantResultCallback &&resultCallback,
                      QdrantExceptionCallback &&exceptionCallback) override;
    void deletePoints(const std::string &collection,
                      const JsonValue &ids,
                      QdrantResultCallback &&resultCallback,
                      QdrantExceptionCallback &&exceptionCallback) override;
    void scrollPoints(const std::string &collection,
                      const JsonValue &query,
                      QdrantResultCallback &&resultCallback,
                      QdrantExceptionCallback &&exceptionCallback) override;

  private:
    using Operation = std::function<QdrantResult()>;
    void runOp(QdrantResultCallback &&resultCallback,
               QdrantExceptionCallback &&exceptionCallback,
               const Operation &operation);
    void launch(QdrantResultCallback &&resultCallback,
                QdrantExceptionCallback &&exceptionCallback,
                Operation operation,
                size_t payloadBytes = 0);
    QdrantResult doRequest(
        HttpMethod method,
        const std::string &path,
        const std::string &body,
        const std::vector<std::pair<std::string, std::string>> &query = {});

    std::string baseUrl_;
    QdrantOptions options_;
    HttpClientPtr httpClient_;
    std::atomic<size_t> inFlightOps_{0};
};
}
}
