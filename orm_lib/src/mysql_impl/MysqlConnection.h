#pragma once

#include "../DbConnection.h"
#include "MysqlResultImpl.h"
#include <drogon/orm/DbClient.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/Channel.h>
#include <ultrantor/utils/NonCopyable.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <list>
#include <memory>
#include <thread>
#include <unordered_map>
#include <mysql.h>
#include <string>

namespace drogon
{
namespace orm
{
class MysqlConnection;
using MysqlConnectionPtr = std::shared_ptr<MysqlConnection>;

class MysqlConnection : public DbConnection,
                        public std::enable_shared_from_this<MysqlConnection>
{
  public:
    MysqlConnection(ultrantor::EventLoop *loop, const std::string &connInfo);

    void init() override;

    ~MysqlConnection()
    {
        // The deadline-kill thread (if any) is detached and captures only
        // copies of the connection parameters plus the shared in-flight
        // flag; there is nothing to join here, and joining on the event
        // loop thread would stall it for up to the kill connect timeout.
        if (stmtPtr_ && !stmtFromCache_)
        {
            mysql_stmt_close(stmtPtr_);
            stmtPtr_ = nullptr;
        }
        closeAllCachedStmts();
    }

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
                             Deadline deadline) override
    {
        if (loop_->isInLoopThread())
        {
            execSqlInLoop(std::move(sql),
                          paraNum,
                          std::move(parameters),
                          std::move(length),
                          std::move(format),
                          std::move(rcb),
                          std::move(exceptCallback),
                          deadline);
        }
        else
        {
            auto thisPtr = shared_from_this();
            loop_->queueInLoop(
                [thisPtr,
                 sql = std::move(sql),
                 paraNum,
                 parameters = std::move(parameters),
                 length = std::move(length),
                 format = std::move(format),
                 rcb = std::move(rcb),
                 exceptCallback = std::move(exceptCallback),
                 deadline]() mutable {
                    thisPtr->execSqlInLoop(std::move(sql),
                                           paraNum,
                                           std::move(parameters),
                                           std::move(length),
                                           std::move(format),
                                           std::move(rcb),
                                           std::move(exceptCallback),
                                           deadline);
                });
        }
    }

    void batchSql(std::deque<std::shared_ptr<SqlCmd>> &&) override
    {
        LOG_FATAL << "The mysql library does not support batch mode";
        exit(1);
    }

    void disconnect() override;

  private:
    class MysqlEnv
    {
      public:
        MysqlEnv()
        {
            mysql_library_init(0, nullptr, nullptr);
        }

        ~MysqlEnv()
        {
            mysql_library_end();
        }
    };

    class MysqlThreadEnv
    {
      public:
        MysqlThreadEnv()
        {
            mysql_thread_init();
        }

        ~MysqlThreadEnv()
        {
            mysql_thread_end();
        }
    };

    void execSqlInLoop(
        std::string_view &&sql,
        size_t paraNum,
        std::vector<const char *> &&parameters,
        std::vector<int> &&length,
        std::vector<int> &&format,
        ResultCallback &&rcb,
        std::function<void(const std::exception_ptr &)> &&exceptCallback,
        Deadline deadline);
    void startSetCharacterSet();
    void continueSetCharacterSet(int status);
    std::unique_ptr<ultrantor::Channel> channelPtr_;
    std::shared_ptr<MYSQL> mysqlPtr_;
    std::string characterSet_;
    void handleTimeout();
    void handleCmd(int status);
    void handleClosed();
    void handleEvent();
    void setChannel();
    void getResult(MYSQL_RES *res);
    void startQuery();
    void startStoreResult(bool queueInLoop);
    int waitStatus_;
    // Client-side auto-reconnect is deliberately disabled: a transparent
    // reconnect silently loses session state (open transactions, temp
    // tables, session variables) and masks failures that the framework's
    // own closeCallback-driven reconnect handles safely.
    unsigned int reconnect_{0};
    enum class ExecStatus
    {
        None = 0,
        RealQuery,
        StoreResult,
        NextResult,
        StmtPrepare,
        StmtExecute,
        StmtStoreResult,
        StmtClose
    };
    ExecStatus execStatus_{ExecStatus::None};
    uint64_t deadlineGeneration_{0};
    bool deadlineCancelled_{false};
    void clearDeadlineState()
    {
        deadlineCancelled_ = false;
        ++deadlineGeneration_;
    }
    void armDeadlineCancelTimer(Deadline deadline)
    {
        deadlineCancelled_ = false;
        if (deadline.isNone())
        {
            ++deadlineGeneration_;
            return;
        }
        auto remaining = drogon::internal::deadlineRemaining(deadline);
        if (!remaining)
        {
            ++deadlineGeneration_;
            return;
        }
        auto generation = ++deadlineGeneration_;
        std::weak_ptr<MysqlConnection> weakThis = weak_from_this();
        loop_->runAfter(
            remaining->count(),
            [weakThis, generation]() {
                auto thisPtr = weakThis.lock();
                if (!thisPtr || thisPtr->deadlineGeneration_ != generation ||
                    !thisPtr->isWorking_ || thisPtr->deadlineCancelled_ ||
                    !thisPtr->mysqlPtr_ ||
                    thisPtr->status_ != ConnectStatus::Ok)
                {
                    return;
                }
                const auto phase = thisPtr->execStatus_;
                if (phase == ExecStatus::None ||
                    phase == ExecStatus::StmtClose)
                {
                    return;
                }
                thisPtr->deadlineCancelled_ = true;
#ifdef LIBMARIADB
                mariadb_cancel(thisPtr->mysqlPtr_.get());
#else
                thisPtr->cancelCurrentQueryViaKill();
#endif
            });
    }

    void cancelCurrentQueryViaKill();
    // Bounded in-flight token for the detached kill thread: at most one
    // KILL QUERY thread may run per connection at a time; the thread
    // resets the flag when it finishes.
    std::shared_ptr<std::atomic<bool>> killInFlight_{
        std::make_shared<std::atomic<bool>>(false)};
    void outputError();
    void startStmtPrepare();
    void onStmtPrepared(int err);
    void startStmtExecute();
    void onStmtExecuted(int err);
    void startStmtStoreResult();
    void onStmtStored(int err);
    void finishStmtResult();
    void startStmtClose();
    void finishStmtClose();
    void failStmtExecution(std::string message = {});
    void resetStmtState();
    struct CachedStmt
    {
        MYSQL_STMT *stmt{nullptr};
        unsigned long paramCount{0};
        std::shared_ptr<const MysqlResultImpl::PreparedMeta> meta;
        // Position in stmtCacheOrder_ (front = least recently used);
        // list iterators stay valid across pushes/erases elsewhere.
        // Always assigned on cache insert; never read while unset.
        std::list<std::string>::iterator lruIt{};
    };
    static constexpr size_t kMaxCachedStmts = 64;
    bool insertStmtCache(const std::string &key,
                         MYSQL_STMT *stmt,
                         unsigned long paramCount);
    void eraseStmtCacheEntry(const std::string &key);
    void purgeStmtCacheOnStmtGone();
    void closeAllCachedStmts();
    static bool isStmtGoneError(unsigned int errorNo);
    // True LRU order (L4): hits move the key to the back, eviction pops
    // the front. A std::deque cannot back this because hits would need
    // stable iterators into the order container.
    std::list<std::string> stmtCacheOrder_;
    std::unordered_map<std::string_view, CachedStmt> stmtCache_;
    std::vector<size_t> placeholderPositions_;
    size_t quotedQuestionMarks_{0};
    std::vector<int> compactFormats_;
    bool stmtFromCache_{false};
    std::string activeStmtCacheKey_;
    unsigned long stmtCacheParamCount_{0};
    std::shared_ptr<const MysqlResultImpl::PreparedMeta> activeStmtMeta_;
    MYSQL_STMT *stmtPtr_{nullptr};
    my_bool stmtCloseRet_{0};
    bool stmtServerGone_{false};
    std::string preparedSql_;
    std::vector<const char *> stmtParamPtrs_;
    std::vector<unsigned long> stmtParamLengths_;
    std::vector<my_bool> stmtParamIsNull_;
    std::vector<my_bool> stmtParamError_;
    std::vector<MYSQL_BIND> stmtBinds_;
    std::string sql_;
    std::string host_, user_, passwd_, dbname_, port_;
};

}
}
