#pragma once

#include <drogon/HttpClient.h>
#include <drogon/nosql/ClickHouseClient.h>
#include <trantor/utils/NonCopyable.h>
#include <functional>
#include <memory>
#include <string>

namespace drogon
{
namespace nosql
{
class ClickHouseClientImpl final
    : public ClickHouseClient,
      public trantor::NonCopyable,
      public std::enable_shared_from_this<ClickHouseClientImpl>
{
  public:
    ClickHouseClientImpl(std::string baseUrl, ClickHouseOptions options);
    ~ClickHouseClientImpl() override;

    void ping(ClickHouseResultCallback &&resultCallback,
              ClickHouseExceptionCallback &&exceptionCallback) override;
    void insertRows(const std::string &table,
                    const std::vector<Json::Value> &rows,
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
                Operation operation);
    ClickHouseResult doPing();
    ClickHouseResult doInsertRows(const std::string &table,
                                  const std::vector<Json::Value> &rows);
    ClickHouseResult doSelect(const std::string &query, size_t maxRows);
    ClickHouseResult doSelectStream(const std::string &query,
                                    ClickHouseRowCallback &&rowCallback,
                                    size_t maxRows);
    ClickHouseResult doExec(const std::string &query);
    std::pair<ReqResult, HttpResponsePtr> sendSync(
        const HttpRequestPtr &req, const HttpClientPtr &client);
    HttpRequestPtr makeRequest(
        HttpMethod method,
        const std::map<std::string, std::string> &extraParams) const;
    void applyCommonParams(
        std::map<std::string, std::string> &params) const;
    void configureClient(const HttpClientPtr &client) const;

    std::string baseUrl_;
    ClickHouseOptions options_;
    std::string authHeader_;
    HttpClientPtr httpClient_;
};
}
}
