#pragma once

#include "DbConnection.h"
#include <drogon/orm/DbClient.h>
#include <ultrantor/net/EventLoopThreadPool.h>
#include <algorithm>
#include <chrono>
#include <optional>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <thread>
#include <unordered_set>

namespace drogon
{
namespace orm
{
class DbClientImpl : public DbClient,
                     public std::enable_shared_from_this<DbClientImpl>
{
  public:
    DbClientImpl(const std::string &connInfo,
                 size_t connNum,
#if LIBPQ_SUPPORTS_BATCH_MODE
                 ClientType type,
                 bool autoBatch,
                 const std::vector<std::string> &initializationQueries = {});
#else
                 ClientType type,
                 const std::vector<std::string> &initializationQueries = {});
#endif
    ~DbClientImpl() noexcept override;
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

    void init();
    void closeAll() override;

  private:
    size_t numberOfConnections_;
    ultrantor::EventLoopThreadPool loops_;
    std::shared_ptr<SharedMutex> sharedMutexPtr_;
    std::vector<std::string> initializationQueries_;
    double timeout_{-1.0};
    double reconnectInterval_{1.0};
#if LIBPQ_SUPPORTS_BATCH_MODE
    bool autoBatch_{false};
#endif
    DbConnectionPtr newConnection(ultrantor::EventLoop *loop);

    void makeTrans(
        const DbConnectionPtr &conn,
        std::function<void(const std::shared_ptr<Transaction> &)> &&callback,
        TransactionType transType = TransactionType::Deferred);

    mutable std::mutex connectionsMutex_;
    std::unordered_set<DbConnectionPtr> connections_;
    bool closed_{false};
    std::vector<DbConnectionPtr> readyConnections_;
    std::vector<DbConnectionPtr> busyConnections_;
    size_t failedSqliteConnections_{0};

    using TransCallbackEntry =
        std::pair<std::shared_ptr<std::function<void(
                      const std::shared_ptr<Transaction> &)>>,
                  TransactionType>;
    std::deque<TransCallbackEntry> transCallbacks_;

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

    void handleNewTask(const DbConnectionPtr &connPtr);
    void execSqlWithTimeout(
        const char *sql,
        size_t sqlLength,
        size_t paraNum,
        std::vector<const char *> &&parameters,
        std::vector<int> &&length,
        std::vector<int> &&format,
        ResultCallback &&rcb,
        std::function<void(const std::exception_ptr &)> &&exceptCallback,
        std::chrono::duration<double> timeoutDuration,
        Deadline deadline);
};

}
}
