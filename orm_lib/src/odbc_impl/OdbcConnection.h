#pragma once

#include "../DbConnection.h"
#include "OdbcResultImpl.h"
#include <drogon/orm/DbClient.h>
#include <ultrantor/net/EventLoopThread.h>
#include <ultrantor/utils/NonCopyable.h>
#include <deque>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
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
    OdbcConnection(ultrantor::EventLoop *loop,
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

    // Transaction-control classification of a whole SQL statement. Only
    // the exact statements "begin", "begin transaction" and "begin work"
    // (case-insensitive, optional trailing semicolon) are intercepted as
    // transaction control; anything else that merely starts with "begin"
    // (e.g. an Oracle PL/SQL anonymous block "BEGIN my_proc; END;") is
    // regular SQL and must reach the driver. Public for unit testing.
    enum class TransactionControl
    {
        None,
        Begin,
        Commit,
        Rollback
    };
    static TransactionControl classifyTransactionControl(
        std::string_view sql);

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
    // Connection-class failures (SQLSTATE 08xxx, e.g. 08003 "connection
    // does not exist") mean the connection is dead for good: mark it Bad
    // and fire the close callback so the pool reconnects instead of
    // failing every subsequent query forever.
    void noteConnectionLoss(SQLSMALLINT handleType, SQLHANDLE handle);
    void notifyIdle()
    {
        if (idleCb_)
        {
            idleCb_();
        }
    }
    struct StmtCacheEntry
    {
        std::shared_ptr<SQLHSTMT> stmt;
        std::list<std::string>::iterator lruIt;
        unsigned long paramCount{0};
        std::shared_ptr<const OdbcResultImpl::PreparedMeta> meta;
    };
    static constexpr size_t kMaxCachedStmts = 256;
    void clearStmtCache()
    {
        stmtCache_.clear();
        stmtCacheOrder_.clear();
    }
    ultrantor::EventLoopThread loopThread_;
    std::shared_ptr<EnvHolder> envHolder_;
    std::shared_ptr<DbcHolder> dbcHolder_;
    std::string connInfo_;
    ClientType type_{ClientType::Oracle};
    std::list<std::string> stmtCacheOrder_;
    std::unordered_map<std::string_view, StmtCacheEntry> stmtCache_;
};

}
}

#endif
