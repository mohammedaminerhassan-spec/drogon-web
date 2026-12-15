#pragma once

#include "DbConnection.h"
#include <drogon/orm/DbClient.h>
#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <list>

namespace drogon
{
namespace orm
{
class TransactionImpl : public Transaction,
                        public std::enable_shared_from_this<TransactionImpl>
{
  public:
    TransactionImpl(ClientType type,
                    const DbConnectionPtr &connPtr,
                    std::function<void(bool)> commitCallback,
                    std::function<void()> usedUpCallback,
                    TransactionType transType = TransactionType::Deferred);
    ~TransactionImpl() override;
    void commit() override;
    void rollback() override;

    void setCommitCallback(
        const std::function<void(bool)> &commitCallback) override
    {
        commitCallback_ = commitCallback;
    }

    bool hasAvailableConnections() const noexcept override
    {
        return connectionPtr_->status() == ConnectStatus::Ok;
    }

    void setTimeout(double timeout) override
    {
        timeout_ = timeout;
    }

    void setReconnectInterval(double) override
    {
    }

  private:
    DbConnectionPtr connectionPtr_;

    void execSql(const char *sql,
                 size_t sqlLength,
                 size_t paraNum,
                 std::vector<const char *> &&parameters,
                 std::vector<int> &&length,
                 std::vector<int> &&format,
                 ResultCallback &&rcb,
                 std::function<void(const std::exception_ptr &)>
                     &&exceptCallback) override
    {
        auto deadline = drogon::internal::currentQueryDeadline();
        if (loop_->isInLoopThread())
        {
            execSqlInLoop(std::string_view{sql, sqlLength},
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
            loop_->queueInLoop(
                [thisPtr = shared_from_this(),
                 sql = std::string_view{sql, sqlLength},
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

    void execSqlInLoop(
        std::string_view &&sql,
        size_t paraNum,
        std::vector<const char *> &&parameters,
        std::vector<int> &&length,
        std::vector<int> &&format,
        ResultCallback &&rcb,
        std::function<void(const std::exception_ptr &)> &&exceptCallback,
        Deadline deadline);
    void execSqlInLoopWithTimeout(
        std::string_view &&sql,
        size_t paraNum,
        std::vector<const char *> &&parameters,
        std::vector<int> &&length,
        std::vector<int> &&format,
        ResultCallback &&rcb,
        std::function<void(const std::exception_ptr &)> &&exceptCallback,
        std::chrono::duration<double> timeoutDuration,
        Deadline deadline);

    std::shared_ptr<Transaction> newTransaction(
        const std::function<void(bool)> &,
        TransactionType) noexcept(false) override
    {
        return shared_from_this();
    }

    void newTransactionAsync(
        const std::function<void(const std::shared_ptr<Transaction> &)>
            &callback,
        TransactionType) override
    {
        callback(shared_from_this());
    }

    void newTransactionAsync(
        Deadline,
        const std::function<void(const std::shared_ptr<Transaction> &)>
            &callback,
        TransactionType) override
    {
        callback(shared_from_this());
    }

    void setMaxQueuedBytes(size_t bytes) override
    {
        maxQueuedBytes_ = bytes;
        if (connectionPtr_)
        {
            connectionPtr_->setMaxQueuedBytes(bytes);
        }
    }

    std::function<void()> usedUpCallback_;
    bool isCommitedOrRolledback_{false};
    bool isWorking_{false};
    bool commitRequested_{false};
    bool rollbackRequested_{false};
    void doCommitExec();
    void execNewTask();
    void releaseConnection();
    void failBufferedCommands(const std::exception_ptr &ePtr);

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
        bool isRollbackCmd_{false};
        std::shared_ptr<TransactionImpl> thisPtr_;
    };

    using SqlCmdPtr = std::shared_ptr<SqlCmd>;
    std::deque<SqlCmdPtr> sqlCmdBuffer_;
    size_t queuedCmdBytes_{0};
    void addQueuedBytes(const SqlCmd &cmd)
    {
        queuedCmdBytes_ += sqlCmdApproxBytes(cmd.sql_, cmd.lengths_);
    }
    void subQueuedBytes(const SqlCmd &cmd)
    {
        const size_t cost = sqlCmdApproxBytes(cmd.sql_, cmd.lengths_);
        queuedCmdBytes_ = cost >= queuedCmdBytes_
                              ? 0
                              : queuedCmdBytes_ - cost;
    }
    bool queuedBytesExceeded(size_t cost) const noexcept
    {
        return maxQueuedBytes_ > 0 &&
               cost > maxQueuedBytes_ - (std::min)(queuedCmdBytes_,
                                                    maxQueuedBytes_);
    }
    friend class DbClientImpl;
    friend class DbClientLockFree;
    void doBegin();
    const char *beginSql() const noexcept;
    ultrantor::EventLoop *loop_;
    std::function<void(bool)> commitCallback_;
    std::shared_ptr<TransactionImpl> thisPtr_;
    double timeout_{-1.0};
    TransactionType transactionType_{TransactionType::Deferred};
};
}
}
