#pragma once

#include <drogon/HttpClient.h>
#include <drogon/nosql/ClickHouseClient.h>
#include <ultrantor/utils/NonCopyable.h>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace drogon
{
namespace nosql
{
class ClickHouseClientImpl final
    : public ClickHouseClient,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<ClickHouseClientImpl>
{
  public:
    ClickHouseClientImpl(std::string baseUrl, ClickHouseOptions options);
    ~ClickHouseClientImpl() override;

    void ping(ClickHouseResultCallback &&resultCallback,
              ClickHouseExceptionCallback &&exceptionCallback) override;
    void insertRows(const std::string &table,
                    const std::vector<JsonValue> &rows,
                    ClickHouseResultCallback &&resultCallback,
                    ClickHouseExceptionCallback &&exceptionCallback) override;
    void select(const std::string &query,
                ClickHouseResultCallback &&resultCallback,
                ClickHouseExceptionCallback &&exceptionCallback,
                size_t maxRows) override;
    void selectStream(const std::string &query,
                      ClickHouseRowCallback &&rowCallback,
                      ClickHouseResultCallback &&resultCallback,
                      ClickHouseExceptionCallback &&exceptionCallback,
                      size_t maxRows) override;
    void exec(const std::string &query,
              ClickHouseResultCallback &&resultCallback,
              ClickHouseExceptionCallback &&exceptionCallback) override;

  private:
    using Operation = std::function<ClickHouseResult()>;
    void runOp(ClickHouseResultCallback &&resultCallback,
               ClickHouseExceptionCallback &&exceptionCallback,
               const Operation &operation);
    void launch(ClickHouseResultCallback &&resultCallback,
                ClickHouseExceptionCallback &&exceptionCallback,
                Operation operation,
                size_t payloadBytes = 0);
    ClickHouseResult doPing();
    ClickHouseResult doInsertRows(const std::string &table,
                                  const std::vector<JsonValue> &rows);
    ClickHouseResult doSelect(std::string query, size_t maxRows);
    ClickHouseResult doSelectStream(std::string query,
                                    ClickHouseRowCallback &&rowCallback,
                                    size_t maxRows);
    ClickHouseResult doExec(std::string query);
    std::pair<ReqResult, HttpResponsePtr> sendSync(
        const HttpRequestPtr &req, const HttpClientPtr &client);
    HttpRequestPtr makeRequest(
        HttpMethod method,
        const std::map<std::string, std::string> &extraParams) const;
    void configureClient(const HttpClientPtr &client) const;
    HttpClientPtr acquireStreamClient();
    void releaseStreamClient(HttpClientPtr client);

    std::string baseUrl_;
    ClickHouseOptions options_;
    std::string authHeader_;
    HttpClientPtr httpClient_;
    std::mutex streamPoolMutex_;
    std::vector<HttpClientPtr> streamClientPool_;
    std::atomic<size_t> inFlightOps_{0};
};
}
}
