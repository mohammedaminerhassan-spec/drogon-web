#pragma once

#include <drogon/exports.h>
#include <drogon/nosql/ClickHouseException.h>
#include <drogon/nosql/ClickHouseResult.h>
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
struct [[nodiscard]] ClickHouseAwaiter
    : public CallbackAwaiter<ClickHouseResult>
{
    using ClickHouseFunction =
        std::function<void(ClickHouseResultCallback &&,
                           ClickHouseExceptionCallback &&)>;

    explicit ClickHouseAwaiter(ClickHouseFunction &&function)
        : function_(std::move(function))
    {
    }

    void await_suspend(std::coroutine_handle<> handle)
    {
        function_(
            [handle, this](const ClickHouseResult &result) {
                this->setValue(result);
                handle.resume();
            },
            [handle, this](const ClickHouseException &e) {
                LOG_ERROR << e.what();
                this->setException(std::make_exception_ptr(e));
                handle.resume();
            });
    }

  private:
    ClickHouseFunction function_;
};
}
#endif

struct ClickHouseOptions
{
    std::string username;
    std::string password;
    std::string database;
    double timeout{30.0};
    std::map<std::string, std::string> settings;
    size_t maxRows{100000};
    size_t maxBytes{64 * 1024 * 1024};
    size_t poolSize{8};
    // Per-client in-flight operation bound; 0 = only the shared bounded
    // executor queue bounds this client (the B4-2 behavior).
    size_t maxInFlight{0};
    bool validateCert{true};
    ultrantor::EventLoop *loop{nullptr};
};
using ClickHouseRowCallback = std::function<void(const JsonValue &row)>;
class DROGON_EXPORT ClickHouseClient
{
  public:
    static constexpr size_t kDefaultMaxRows = 100000;
    static constexpr size_t kDefaultMaxBytes = 64 * 1024 * 1024;
    static std::shared_ptr<ClickHouseClient> newClickHouseClient(
        const std::string &baseUrl,
        const ClickHouseOptions &options = {});

    virtual void ping(ClickHouseResultCallback &&resultCallback,
                      ClickHouseExceptionCallback &&exceptionCallback) = 0;
    virtual void insertRows(const std::string &table,
                            const std::vector<JsonValue> &rows,
                            ClickHouseResultCallback &&resultCallback,
                            ClickHouseExceptionCallback &&exceptionCallback) = 0;
    virtual void select(const std::string &query,
                        ClickHouseResultCallback &&resultCallback,
                        ClickHouseExceptionCallback &&exceptionCallback,
                        size_t maxRows = kDefaultMaxRows) = 0;
    virtual void selectStream(const std::string &query,
                              ClickHouseRowCallback &&rowCallback,
                              ClickHouseResultCallback &&resultCallback,
                              ClickHouseExceptionCallback &&exceptionCallback,
                              size_t maxRows = kDefaultMaxRows) = 0;
    virtual void exec(const std::string &query,
                      ClickHouseResultCallback &&resultCallback,
                      ClickHouseExceptionCallback &&exceptionCallback) = 0;

    virtual ~ClickHouseClient() = default;
    ClickHouseResult pingSync()
    {
        return syncCall([this](ClickHouseResultCallback &&cb,
                               ClickHouseExceptionCallback &&ecb) {
            ping(std::move(cb), std::move(ecb));
        });
    }
    ClickHouseResult insertRowsSync(const std::string &table,
                                    const std::vector<JsonValue> &rows)
    {
        return syncCall([this, &table, &rows](
                            ClickHouseResultCallback &&cb,
                            ClickHouseExceptionCallback &&ecb) {
            insertRows(table, rows, std::move(cb), std::move(ecb));
        });
    }
    ClickHouseResult selectSync(const std::string &query,
                                size_t maxRows = kDefaultMaxRows)
    {
        return syncCall([this, &query, maxRows](
                            ClickHouseResultCallback &&cb,
                            ClickHouseExceptionCallback &&ecb) {
            select(query, std::move(cb), std::move(ecb), maxRows);
        });
    }
    ClickHouseResult selectStreamSync(
        const std::string &query,
        ClickHouseRowCallback &&rowCallback,
        size_t maxRows = kDefaultMaxRows)
    {
        std::promise<ClickHouseResult> prom;
        auto future = prom.get_future();
        selectStream(query,
                     std::move(rowCallback),
                     [&prom](const ClickHouseResult &result) {
                         prom.set_value(result);
                     },
                     [&prom](const ClickHouseException &err) {
                         prom.set_exception(std::make_exception_ptr(err));
                     },
                     maxRows);
        return future.get();
    }
    ClickHouseResult execSync(const std::string &query)
    {
        return syncCall([this, &query](ClickHouseResultCallback &&cb,
                                       ClickHouseExceptionCallback &&ecb) {
            exec(query, std::move(cb), std::move(ecb));
        });
    }

#ifdef __cpp_impl_coroutine
    internal::ClickHouseAwaiter pingCoro()
    {
        return internal::ClickHouseAwaiter(
            [this](ClickHouseResultCallback &&cb,
                   ClickHouseExceptionCallback &&ecb) {
                ping(std::move(cb), std::move(ecb));
            });
    }
    internal::ClickHouseAwaiter insertRowsCoro(
        const std::string &table, const std::vector<JsonValue> &rows)
    {
        return internal::ClickHouseAwaiter(
            [this, table, rows](ClickHouseResultCallback &&cb,
                                ClickHouseExceptionCallback &&ecb) {
                insertRows(table, rows, std::move(cb), std::move(ecb));
            });
    }
    internal::ClickHouseAwaiter selectCoro(const std::string &query,
                                           size_t maxRows = kDefaultMaxRows)
    {
        return internal::ClickHouseAwaiter(
            [this, query, maxRows](ClickHouseResultCallback &&cb,
                                   ClickHouseExceptionCallback &&ecb) {
                select(query, std::move(cb), std::move(ecb), maxRows);
            });
    }
    internal::ClickHouseAwaiter execCoro(const std::string &query)
    {
        return internal::ClickHouseAwaiter(
            [this, query](ClickHouseResultCallback &&cb,
                          ClickHouseExceptionCallback &&ecb) {
                exec(query, std::move(cb), std::move(ecb));
            });
    }
#endif

  private:
    template <typename F>
    static ClickHouseResult syncCall(F &&call)
    {
        std::promise<ClickHouseResult> prom;
        auto future = prom.get_future();
        call(
            [&prom](const ClickHouseResult &result) {
                prom.set_value(result);
            },
            [&prom](const ClickHouseException &err) {
                prom.set_exception(std::make_exception_ptr(err));
            });
        return future.get();
    }
};

using ClickHouseClientPtr = std::shared_ptr<ClickHouseClient>;
}
}
