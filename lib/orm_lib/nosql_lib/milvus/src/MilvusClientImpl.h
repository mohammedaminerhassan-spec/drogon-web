#pragma once

#include <drogon/HttpClient.h>
#include <drogon/nosql/MilvusClient.h>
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
class MilvusClientImpl final
    : public MilvusClient,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<MilvusClientImpl>
{
  public:
    MilvusClientImpl(std::string baseUrl, MilvusOptions options);
    ~MilvusClientImpl() override;

    void ping(MilvusResultCallback &&resultCallback,
              MilvusExceptionCallback &&exceptionCallback) override;
    void createCollection(const std::string &collection,
                          const JsonValue &schema,
                          MilvusResultCallback &&resultCallback,
                          MilvusExceptionCallback &&exceptionCallback) override;
    void describeCollection(const std::string &collection,
                            MilvusResultCallback &&resultCallback,
                            MilvusExceptionCallback &&exceptionCallback) override;
    void dropCollection(const std::string &collection,
                        MilvusResultCallback &&resultCallback,
                        MilvusExceptionCallback &&exceptionCallback) override;
    void listCollections(MilvusResultCallback &&resultCallback,
                         MilvusExceptionCallback &&exceptionCallback) override;
    void insertEntities(const std::string &collection,
                        const JsonValue &rows,
                        const std::string &partitionName,
                        MilvusResultCallback &&resultCallback,
                        MilvusExceptionCallback &&exceptionCallback) override;
    void upsertEntities(const std::string &collection,
                        const JsonValue &rows,
                        const std::string &partitionName,
                        MilvusResultCallback &&resultCallback,
                        MilvusExceptionCallback &&exceptionCallback) override;
    void queryEntities(const std::string &collection,
                       const JsonValue &filter,
                       const std::vector<std::string> &outputFields,
                       int64_t limit,
                       MilvusResultCallback &&resultCallback,
                       MilvusExceptionCallback &&exceptionCallback) override;
    void searchEntities(const std::string &collection,
                        const JsonValue &params,
                        MilvusResultCallback &&resultCallback,
                        MilvusExceptionCallback &&exceptionCallback) override;
    void deleteEntities(const std::string &collection,
                        const JsonValue &filter,
                        MilvusResultCallback &&resultCallback,
                        MilvusExceptionCallback &&exceptionCallback) override;

  private:
    using Operation = std::function<MilvusResult()>;
    void runOp(MilvusResultCallback &&resultCallback,
               MilvusExceptionCallback &&exceptionCallback,
               const Operation &operation);
    void launch(MilvusResultCallback &&resultCallback,
                MilvusExceptionCallback &&exceptionCallback,
                Operation operation,
                size_t payloadBytes = 0);
    MilvusResult doPost(const std::string &path, const JsonValue &body);

    std::string baseUrl_;
    MilvusOptions options_;
    HttpClientPtr httpClient_;
    std::atomic<size_t> inFlightOps_{0};
};
}
}
