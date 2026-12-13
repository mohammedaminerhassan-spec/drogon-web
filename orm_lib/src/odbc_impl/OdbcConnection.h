#pragma once

#include "../DbConnection.h"
#include "OdbcResultImpl.h"
#include <drogon/orm/DbClient.h>
#include <trantor/net/EventLoopThread.h>
#include <trantor/utils/NonCopyable.h>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#if defined(DROGON_USE_ODBC)

#include <sql.h>
#include <sqlext.h>

namespace drogon
{
namespace orm
{
class OdbcConnection;
using OdbcConnectionPtr = std::shared_ptr<OdbcConnection>;

class OdbcConnection : public DbConnection,
                       public std::enable_shared_from_this<OdbcConnection>
{
  public:
    OdbcConnection(trantor::EventLoop *loop,
                   const std::string &connInfo,
                   ClientType type);

    void init() override;

    void execSql(std::string_view &&sql,
                 size_t paraNum,
                 std::vector<const char *> &&parameters,
                 std::vector<int> &&length,
                 std::vector<int> &&format,
                 ResultCallback &&rcb,
                 std::function<void(const std::exception_ptr &)>
                     &&exceptCallback) override
    {
        execSqlWithDeadline(std::move(sql),
                            paraNum,
                            std::move(parameters),
                            std::move(length),
                            std::move(format),
                            std::move(rcb),
                            std::move(exceptCallback),
                            Deadline::none());
    }

    void execSqlWithDeadline(std::string_view &&sql,
                             size_t paraNum,
                             std::vector<const char *> &&parameters,
                             std::vector<int> &&length,
                             std::vector<int> &&format,
                             ResultCallback &&rcb,
                             std::function<void(const std::exception_ptr &)>
                                 &&exceptCallback,
                             Deadline deadline) override;

    void batchSql(std::deque<std::shared_ptr<SqlCmd>> &&sqlCommands) override;

    void disconnect() override;

  private:
    struct EnvHolder
    {
        SQLHENV env{SQL_NULL_HANDLE};
        ~EnvHolder();
    };
    struct DbcHolder
    {
        SQLHDBC dbc{SQL_NULL_HANDLE};
        std::shared_ptr<EnvHolder> env;
        ~DbcHolder();
    };

    static std::shared_ptr<EnvHolder> sharedEnv();
    void connectInLoop();
    void execSqlInQueue(
        std::string_view &&sql,
        size_t paraNum,
        std::vector<const char *> &&parameters,
        std::vector<int> &&length,
        std::vector<int> &&format,
        ResultCallback &&rcb,
        std::function<void(const std::exception_ptr &)> &&exceptCallback,
        Deadline deadline,
        bool notifyIdle = true);
    bool handleTransactionControl(
        std::string_view sql,
        const ResultCallback &rcb,
        const std::function<void(const std::exception_ptr &)> &exceptCallback);
    std::exception_ptr makeError(SQLSMALLINT handleType,
                                 SQLHANDLE handle,
                                 std::string_view sql) const;
    void notifyIdle()
    {
        if (idleCb_)
        {
            idleCb_();
        }
    }
    trantor::EventLoopThread loopThread_;
    std::shared_ptr<EnvHolder> envHolder_;
    std::shared_ptr<DbcHolder> dbcHolder_;
    std::string connInfo_;
    ClientType type_{ClientType::Oracle};
};

}
}

#endif
