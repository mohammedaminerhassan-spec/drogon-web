#pragma once

#include "DbConnection.h"
#include <drogon/orm/DbClient.h>
#include <ultrantor/net/EventLoopThreadPool.h>
#include <algorithm>
#include <chrono>
#include <optional>
#include <deque>
#include <functional>
#include <memory>
#include <queue>
#include <string>
#include <thread>
#include <unordered_set>
#include <list>

namespace drogon
{
namespace orm
{
class DbClientLockFree : public DbClient,
                         public std::enable_shared_from_this<DbClientLockFree>
{
  public:
    DbClientLockFree(const std::string &connInfo,
                     ultrantor::EventLoop *loop,
                     ClientType type,
#if LIBPQ_SUPPORTS_BATCH_MODE
                     size_t connectionNumberPerLoop,
                     bool autoBatch);
#else
                     size_t connectionNumberPerLoop);
#endif

    ~DbClientLockFree() noexcept override;
    void execSql(const char *sql,
                 size_t sqlLength,
                 size_t paraNum,
                 std::vector<const char *> &&parameters,
                 std::vector<int> &&length,
                 std::vector<int> &&format,
                 ResultCallback &&rcb,
                 std::function<void(const std::exception_ptr &)>
                     &&exceptCallback) override;
    std::shared_ptr<Transaction> newTransaction(
        const std::function<void(bool)> &commitCallback =
            std::function<void(bool)>(),
        TransactionType transType =
            TransactionType::Deferred) noexcept(false) override;
    void newTransactionAsync(
        const std::function<void(const std::shared_ptr<Transaction> &)>
            &callback,
        TransactionType transType = TransactionType::Deferred) override;
    void newTransactionAsync(
        Deadline deadline,
        const std::function<void(const std::shared_ptr<Transaction> &)>
            &callback,
        TransactionType transType = TransactionType::Deferred) override;
    void setMaxQueuedBytes(size_t bytes) override;
    bool hasAvailableConnections() const noexcept override;

    void setTimeout(double timeout) override
    {
        timeout_ = timeout;
    }

    void setReconnectInterval(double interval) override
    {
        reconnectInterval_ = interval;
    }

    void closeAll() override;

  private:
    std::string connectionInfo_;
    ultrantor::EventLoop *loop_;
    DbConnectionPtr newConnection();
    const size_t numberOfConnections_;
    // Set by closeAll() (on the loop thread): stops reconnect timers and
    // late-arriving connections from repopulating the pool.
    bool closed_{false};
    std::vector<DbConnectionPtr> connections_;
    std::vector<DbConnectionPtr> connectionHolders_;
    std::unordered_set<DbConnectionPtr> transSet_;
    std::deque<std::shared_ptr<SqlCmd>> sqlCmdBuffer_;
    size_t queuedCmdBytes_{0};
    void addQueuedBytes(const SqlCmd &cmd)
    {
        queuedCmdBytes_ += sqlCmdApproxBytes(cmd);
    }
    void subQueuedBytes(const SqlCmd &cmd)
    {
        const size_t cost = sqlCmdApproxBytes(cmd);
        queuedCmdBytes_ =
            cost >= queuedCmdBytes_ ? 0 : queuedCmdBytes_ - cost;
    }
    bool queuedBytesExceeded(size_t cost) const noexcept
    {
        return maxQueuedBytes_ > 0 &&
               cost > maxQueuedBytes_ -
                          (std::min)(queuedCmdBytes_, maxQueuedBytes_);
    }
    void newTransactionAsyncImpl(
        const std::function<void(const std::shared_ptr<Transaction> &)>
            &callback,
        TransactionType transType,
        std::optional<std::chrono::duration<double>> waitTimeout);

    using TransCallbackEntry =
        std::pair<std::shared_ptr<std::function<void(
                      const std::shared_ptr<Transaction> &)>>,
                  TransactionType>;
    std::deque<TransCallbackEntry> transCallbacks_;

    double timeout_{-1.0};
    double reconnectInterval_{1.0};

    void makeTrans(
        const DbConnectionPtr &conn,
        std::function<void(const std::shared_ptr<Transaction> &)> &&callback,
        TransactionType transType = TransactionType::Deferred);
    void execSqlWithTimeout(
        const char *sql,
        size_t sqlLength,
        size_t paraNum,
        std::vector<const char *> &&parameters,
        std::vector<int> &&length,
        std::vector<int> &&format,
        ResultCallback &&rcb,
        std::function<void(const std::exception_ptr &)> &&ecb,
        std::chrono::duration<double> timeoutDuration,
        Deadline deadline);
    void handleNewTask(const DbConnectionPtr &conn);
#if LIBPQ_SUPPORTS_BATCH_MODE
    size_t connectionPos_{0};
    bool autoBatch_{false};
#endif
};

}
}
