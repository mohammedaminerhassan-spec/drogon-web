#pragma once

#include <drogon/config.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/QueryDeadline.h>
#include <string_view>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/NonCopyable.h>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>

namespace drogon
{
namespace orm
{
#if __cplusplus >= 201703L | defined _WIN32
using SharedMutex = std::shared_mutex;
#else
using SharedMutex = std::shared_timed_mutex;
#endif

enum class ConnectStatus
{
    None = 0,
    Connecting,
    SettingCharacterSet,
    Ok,
    Bad
};

struct SqlCmd
{
    std::string_view sql_;
    size_t parametersNumber_;
    std::vector<const char *> parameters_;
    std::vector<int> lengths_;
    std::vector<int> formats_;
    QueryCallback callback_;
    ExceptPtrCallback exceptionCallback_;
    Deadline deadline_;
    bool completed_{false};
    std::string preparingStatement_;
#if LIBPQ_SUPPORTS_BATCH_MODE
    bool isChanging_{false};
    bool isMaintenance_{false};
    std::string maintenanceSql_;
#endif
    SqlCmd(std::string_view &&sql,
           size_t paraNum,
           std::vector<const char *> &&parameters,
           std::vector<int> &&length,
           std::vector<int> &&format,
           QueryCallback &&cb,
           ExceptPtrCallback &&exceptCb)
        : sql_(std::move(sql)),
          parametersNumber_(paraNum),
          parameters_(std::move(parameters)),
          lengths_(std::move(length)),
          formats_(std::move(format)),
          callback_(std::move(cb)),
          exceptionCallback_(std::move(exceptCb))
    {
    }
};

inline constexpr size_t kDefaultMaxQueuedBytes = 128 * 1024 * 1024;
inline constexpr size_t kMaxQueuedTransactions = 10000;

inline size_t sqlCmdApproxBytes(std::string_view sql,
                                const std::vector<int> &lengths) noexcept
{
    // Fixed per-command cost: SqlCmd object, two std::function callbacks
    // and vector bookkeeping. Per parameter: 32B slack covers typed
    // numeric payloads whose length is recorded as 0 (MySQL/SQLite/ODBC
    // binders) plus per-parameter bookkeeping; format tags in SqlCmd are
    // backend-specific, so a flat allowance is used instead of decoding
    // them. Positive lengths are the actual text/blob payload sizes.
    size_t bytes = sql.size() + 512 + lengths.size() * 32;
    for (const int len : lengths)
    {
        if (len > 0)
        {
            bytes += static_cast<size_t>(len);
        }
    }
    return bytes;
}

inline size_t sqlCmdApproxBytes(const SqlCmd &cmd) noexcept
{
    size_t bytes = sqlCmdApproxBytes(cmd.sql_, cmd.lengths_);
    bytes += cmd.parameters_.capacity() * sizeof(const char *);
    bytes += cmd.lengths_.capacity() * sizeof(int);
    bytes += cmd.formats_.capacity() * sizeof(int);
    bytes += cmd.preparingStatement_.capacity();
#if LIBPQ_SUPPORTS_BATCH_MODE
    bytes += cmd.maintenanceSql_.capacity();
#endif
    return bytes;
}

class DbConnection;
using DbConnectionPtr = std::shared_ptr<DbConnection>;

class DbConnection : public ultrantor::NonCopyable
{
  public:
    using DbConnectionCallback = std::function<void(const DbConnectionPtr &)>;

    explicit DbConnection(ultrantor::EventLoop *loop) : loop_(loop)
    {
    }

    virtual void init(){};

    void setOkCallback(const DbConnectionCallback &cb)
    {
        okCallback_ = cb;
    }

    void setCloseCallback(const DbConnectionCallback &cb)
    {
        closeCallback_ = cb;
    }

    void setIdleCallback(const std::function<void()> &cb)
    {
        idleCb_ = cb;
    }

    virtual void execSql(
        std::string_view &&sql,
        size_t paraNum,
        std::vector<const char *> &&parameters,
        std::vector<int> &&length,
        std::vector<int> &&format,
        ResultCallback &&rcb,
        std::function<void(const std::exception_ptr &)> &&exceptCallback) = 0;
    virtual void batchSql(
        std::deque<std::shared_ptr<SqlCmd>> &&sqlCommands) = 0;
    virtual void execSqlWithDeadline(
        std::string_view &&sql,
        size_t paraNum,
        std::vector<const char *> &&parameters,
        std::vector<int> &&length,
        std::vector<int> &&format,
        ResultCallback &&rcb,
        std::function<void(const std::exception_ptr &)> &&exceptCallback,
        Deadline deadline)
    {
        (void)deadline;
        execSql(std::move(sql),
                paraNum,
                std::move(parameters),
                std::move(length),
                std::move(format),
                std::move(rcb),
                std::move(exceptCallback));
    }

    virtual ~DbConnection()
    {
        LOG_TRACE << "Destruct DbConn " << this;
    }

    virtual void setMaxQueuedBytes(size_t)
    {
    }

    ConnectStatus status() const
    {
        return status_;
    }

    ultrantor::EventLoop *loop()
    {
        return loop_;
    }

    virtual void disconnect() = 0;

    bool isWorking() const
    {
        return isWorking_;
    }

  protected:
    QueryCallback callback_;
    ultrantor::EventLoop *loop_;
    std::function<void()> idleCb_;
    ConnectStatus status_{ConnectStatus::None};
    DbConnectionCallback closeCallback_{[](const DbConnectionPtr &) {}};
    DbConnectionCallback okCallback_{[](const DbConnectionPtr &) {}};
    std::function<void(const std::exception_ptr &)> exceptionCallback_;
    bool isWorking_{false};

    static std::map<std::string, std::string> parseConnString(
        const std::string &);
};

}
}
