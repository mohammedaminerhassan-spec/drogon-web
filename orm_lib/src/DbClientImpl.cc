#include "DbClientImpl.h"
#include "DbConnection.h"
#include "../../lib/src/TaskTimeoutFlag.h"
#include <drogon/config.h>
#include <string_view>
#if USE_POSTGRESQL
#include "postgresql_impl/PgConnection.h"
#endif
#if USE_MYSQL
#include "mysql_impl/MysqlConnection.h"
#endif
#if USE_SQLITE3
#include "sqlite3_impl/Sqlite3Connection.h"
#endif
#if defined(DROGON_USE_ODBC)
#include "odbc_impl/OdbcConnection.h"
#endif
#include "TransactionImpl.h"
#include <drogon/plugins/SqlTimingHook.h>
#include <algorithm>
#include <drogon/drogon.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/Exception.h>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdio.h>
#ifndef _WIN32
#include <sys/select.h>
#include <unistd.h>
#endif
#include <thread>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/Channel.h>
#include <unordered_set>
#include <vector>

using namespace drogon;
using namespace drogon::orm;

namespace
{
void eraseConnection(std::vector<DbConnectionPtr> &pool,
                     const DbConnectionPtr &conn)
{
    pool.erase(std::remove(pool.begin(), pool.end(), conn), pool.end());
}

const char *sqlTimingClientName(ClientType type)
{
    switch (type)
    {
        case ClientType::PostgreSQL:
            return "postgresql";
        case ClientType::Mysql:
            return "mysql";
        case ClientType::Sqlite3:
            return "sqlite3";
        case ClientType::Oracle:
            return "oracle";
        case ClientType::Mssql:
            return "mssql";
    }
    return "unknown";
}

void recordSqlTiming(
    const char *clientName,
    std::string_view statement,
    std::chrono::steady_clock::time_point start,
    bool ok)
{
    try
    {
        drogon::plugin::sqlTimingHook().record(
            clientName,
            statement,
            std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(
                std::chrono::steady_clock::now() - start),
            ok);
    }
    catch (...)
    {
    }
}
}

DbClientImpl::DbClientImpl(
    const std::string &connInfo,
    size_t connNum,
#if LIBPQ_SUPPORTS_BATCH_MODE
    ClientType type,
    bool autoBatch,
    const std::vector<std::string> &initializationQueries)
#else
    ClientType type,
    const std::vector<std::string> &initializationQueries)
#endif
    // Initializer order matches the DbClientImpl member declaration
    // order (numberOfConnections_ -> loops_ -> initializationQueries_
    // -> autoBatch_); -Wreorder.
    : numberOfConnections_(connNum),
      loops_(type == ClientType::Sqlite3 || type == ClientType::Oracle ||
                     type == ClientType::Mssql
                 ? 1
                 : (connNum < std::thread::hardware_concurrency()
                        ? connNum
                        : std::thread::hardware_concurrency()),
             "DbLoop"),
      initializationQueries_(initializationQueries)
#if LIBPQ_SUPPORTS_BATCH_MODE
      ,
      autoBatch_(autoBatch)
#endif
{
    type_ = type;
    connectionInfo_ = connInfo;
    LOG_TRACE << "type=" << (int)type;
    assert(connNum > 0);
}

void DbClientImpl::init()
{
    readyConnections_.reserve(numberOfConnections_);
    busyConnections_.reserve(numberOfConnections_);
    connections_.reserve(numberOfConnections_);
    loops_.start();
    if (type_ == ClientType::PostgreSQL || type_ == ClientType::Mysql)
    {
        for (size_t i = 0; i < numberOfConnections_; ++i)
        {
            auto loop = loops_.getNextLoop();
            std::weak_ptr<DbClientImpl> weakThis = shared_from_this();
            loop->runInLoop([weakThis, loop]() {
                if (auto thisPtr = weakThis.lock())
                {
                    thisPtr->newConnection(loop);
                }
            });
        }
    }
    else if (type_ == ClientType::Sqlite3)
    {
        sharedMutexPtr_ = std::make_shared<SharedMutex>();
        assert(sharedMutexPtr_);

        for (size_t i = 0; i < numberOfConnections_; ++i)
        {
            newConnection(nullptr);
        }
    }
    else if (type_ == ClientType::Oracle || type_ == ClientType::Mssql)
    {
        for (size_t i = 0; i < numberOfConnections_; ++i)
        {
            newConnection(nullptr);
        }
    }
}

DbClientImpl::~DbClientImpl() noexcept
{
    closeAll();
}

void DbClientImpl::closeAll()
{
    decltype(connections_) connections;
    decltype(readyConnections_) readyConnections;
    decltype(busyConnections_) busyConnections;
    std::deque<std::shared_ptr<SqlCmd>> commands;
    std::deque<TransCallbackEntry> transactions;
    {
        std::lock_guard<std::mutex> lock(connectionsMutex_);
        closed_ = true;
        connections.swap(connections_);
        readyConnections.swap(readyConnections_);
        busyConnections.swap(busyConnections_);
        // Drain the queued work as well: otherwise callbacks for queued
        // commands and transaction waiters are silently dropped and their
        // coroutine/promise waiters hang forever at shutdown. Invoking
        // these callbacks also claims any pending per-command/per-
        // transaction timeout flag (first-claim-wins), so no callback
        // runs twice.
        commands.swap(sqlCmdBuffer_);
        queuedCmdBytes_ = 0;
        transactions.swap(transCallbacks_);
    }
    const auto error = std::make_exception_ptr(BrokenConnection());
    for (const auto &command : commands)
    {
        if (command->exceptionCallback_)
        {
            try
            {
                command->exceptionCallback_(error);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "Queued command callback threw during "
                             "closeAll: "
                          << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "Queued command callback threw an unknown "
                             "exception during closeAll";
            }
        }
    }
    for (const auto &transaction : transactions)
    {
        if (transaction.first && *transaction.first)
        {
            try
            {
                (*transaction.first)(nullptr);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "Transaction waiter callback threw during "
                             "closeAll: "
                          << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "Transaction waiter callback threw an unknown "
                             "exception during closeAll";
            }
        }
    }
    for (auto const &conn : connections)
    {
        conn->disconnect();
    }
}

void DbClientImpl::execSql(
    const char *sql,
    size_t sqlLength,
    size_t paraNum,
    std::vector<const char *> &&parameters,
    std::vector<int> &&length,
    std::vector<int> &&format,
    ResultCallback &&rcb,
    std::function<void(const std::exception_ptr &)> &&exceptCallback)
{
    assert(paraNum == parameters.size());
    assert(paraNum == length.size());
    assert(paraNum == format.size());
    assert(rcb);
    {
        bool timingEnabled = true;
        auto &timingRegistry = drogon::plugin::sqlTimingHook();
        (void)timingRegistry;
        if constexpr (requires(drogon::plugin::SqlTimingHookRegistry &registry) {
                          registry.hasSink();
                      })
        {
            timingEnabled = static_cast<bool>(timingRegistry.hasSink());
        }
        if (timingEnabled)
        {
            const auto timingStart = std::chrono::steady_clock::now();
            const char *timingClientName = sqlTimingClientName(type_);
            const std::string_view timingStatement{sql, sqlLength};
            auto timedResultCallback =
                [orig = std::move(rcb), timingStart, timingClientName,
                 timingStatement](const Result &result) {
                    recordSqlTiming(timingClientName,
                                    timingStatement,
                                    timingStart,
                                    true);
                    orig(result);
                };
            auto timedExceptCallback =
                [orig = std::move(exceptCallback), timingStart,
                 timingClientName,
                 timingStatement](const std::exception_ptr &err) {
                    recordSqlTiming(timingClientName,
                                    timingStatement,
                                    timingStart,
                                    false);
                    orig(err);
                };
            rcb = std::move(timedResultCallback);
            exceptCallback = std::move(timedExceptCallback);
        }
    }
    auto deadline = drogon::internal::currentQueryDeadline();
    if (drogon::internal::deadlineExpired(deadline))
    {
        exceptCallback(std::make_exception_ptr(TimeoutError(
            "SQL execution deadline exceeded before dispatch")));
        return;
    }
    std::optional<std::chrono::duration<double>> effectiveTimeout =
        drogon::internal::deadlineRemaining(deadline);
    if (timeout_ > 0.0)
    {
        auto clientTimeout = std::chrono::duration<double>(timeout_);
        if (!effectiveTimeout ||
            clientTimeout < *effectiveTimeout)
        {
            effectiveTimeout = clientTimeout;
        }
    }
    if (effectiveTimeout)
    {
        execSqlWithTimeout(sql,
                           sqlLength,
                           paraNum,
                           std::move(parameters),
                           std::move(length),
                           std::move(format),
                           std::move(rcb),
                           std::move(exceptCallback),
                           *effectiveTimeout,
                           deadline);
        return;
    }
    DbConnectionPtr conn;
    bool busy = false;
    bool unavailable = false;
    {
        std::lock_guard<std::mutex> guard(connectionsMutex_);

        if (failedSqliteConnections_ == numberOfConnections_)
        {
            unavailable = true;
        }
        else if (readyConnections_.size() == 0)
        {
            const size_t cost = sqlCmdApproxBytes(
                std::string_view{sql, sqlLength}, length);
            if (sqlCmdBuffer_.size() > 200000 || queuedBytesExceeded(cost))
            {
                busy = true;
            }
            else
            {
                std::shared_ptr<SqlCmd> cmd =
                    std::make_shared<SqlCmd>(std::string_view{sql, sqlLength},
                                             paraNum,
                                             std::move(parameters),
                                             std::move(length),
                                             std::move(format),
                                             std::move(rcb),
                                             std::move(exceptCallback));
                addQueuedBytes(*cmd);
                sqlCmdBuffer_.push_back(std::move(cmd));
            }
        }
        else
        {
            conn = readyConnections_.back();
            readyConnections_.pop_back();
            busyConnections_.push_back(conn);
        }
    }
    if (conn)
    {
        conn->execSql({sql, sqlLength},
                      paraNum,
                      std::move(parameters),
                      std::move(length),
                      std::move(format),
                      std::move(rcb),
                      std::move(exceptCallback));
        return;
    }
    if (unavailable)
    {
        exceptCallback(std::make_exception_ptr(
            BrokenConnection("No usable SQLite connections remain")));
        return;
    }
    if (busy)
    {
        auto exceptPtr =
            std::make_exception_ptr(Failure("Too many queries in buffer"));
        exceptCallback(exceptPtr);
        return;
    }
}

void DbClientImpl::newTransactionAsync(
    const std::function<void(const std::shared_ptr<Transaction> &)> &callback,
    TransactionType transType)
{
    std::optional<std::chrono::duration<double>> waitTimeout;
    if (timeout_ > 0.0)
    {
        waitTimeout = std::chrono::duration<double>(timeout_);
    }
    newTransactionAsyncImpl(callback, transType, waitTimeout);
}

void DbClientImpl::newTransactionAsync(
    Deadline deadline,
    const std::function<void(const std::shared_ptr<Transaction> &)> &callback,
    TransactionType transType)
{
    if (drogon::internal::deadlineExpired(deadline))
    {
        callback(nullptr);
        return;
    }
    std::optional<std::chrono::duration<double>> waitTimeout =
        drogon::internal::deadlineRemaining(deadline);
    if (timeout_ > 0.0)
    {
        auto clientTimeout = std::chrono::duration<double>(timeout_);
        if (!waitTimeout || clientTimeout < *waitTimeout)
        {
            waitTimeout = clientTimeout;
        }
    }
    newTransactionAsyncImpl(callback, transType, waitTimeout);
}

void DbClientImpl::setMaxQueuedBytes(size_t bytes)
{
    maxQueuedBytes_ = bytes;
    std::lock_guard<std::mutex> lock(connectionsMutex_);
    for (const auto &conn : connections_)
    {
        conn->setMaxQueuedBytes(bytes);
    }
}

void DbClientImpl::newTransactionAsyncImpl(
    const std::function<void(const std::shared_ptr<Transaction> &)> &callback,
    TransactionType transType,
    std::optional<std::chrono::duration<double>> waitTimeout)
{
    DbConnectionPtr conn;
    bool unavailable = false;
    bool queueFull = false;
    {
        std::lock_guard<std::mutex> lock(connectionsMutex_);
        if (failedSqliteConnections_ == numberOfConnections_)
        {
            unavailable = true;
        }
        else if (!readyConnections_.empty())
        {
            conn = readyConnections_.back();
            readyConnections_.pop_back();
            busyConnections_.push_back(conn);
        }
        else if (transCallbacks_.size() >= kMaxQueuedTransactions)
        {
            queueFull = true;
        }
        else
        {
            auto callbackPtr = std::make_shared<
                std::function<void(const std::shared_ptr<Transaction> &)>>(
                callback);
            if (waitTimeout)
            {
                auto newCallbackPtr =
                    std::make_shared<std::weak_ptr<std::function<void(
                        const std::shared_ptr<Transaction> &)>>>();
                std::weak_ptr<DbClientImpl> weakThis = shared_from_this();
                auto timeoutFlagPtr = std::make_shared<TaskTimeoutFlag>(
                    loops_.getNextLoop(),
                    *waitTimeout,
                    [newCallbackPtr, callbackPtr, weakThis]() {
                        auto cbPtr = (*newCallbackPtr).lock();
                        auto thisPtr = weakThis.lock();
                        if (cbPtr && thisPtr)
                        {
                            std::lock_guard<std::mutex> lock(
                                thisPtr->connectionsMutex_);
                            for (auto iter = thisPtr->transCallbacks_.begin();
                                 iter != thisPtr->transCallbacks_.end();
                                 ++iter)
                            {
                                if (cbPtr == iter->first)
                                {
                                    thisPtr->transCallbacks_.erase(iter);
                                    break;
                                }
                            }
                        }
                        (*callbackPtr)(nullptr);
                    });
                callbackPtr = std::make_shared<
                    std::function<void(const std::shared_ptr<Transaction> &)>>(
                    [callbackPtr, timeoutFlagPtr](
                        const std::shared_ptr<Transaction> &trans) {
                        if (timeoutFlagPtr->done())
                            return;
                        (*callbackPtr)(trans);
                    });
                (*newCallbackPtr) = callbackPtr;
                timeoutFlagPtr->runTimer();
            }
            transCallbacks_.push_back({callbackPtr, transType});
        }
    }
    if (unavailable || queueFull)
    {
        callback(nullptr);
        return;
    }
    if (conn)
    {
        makeTrans(conn,
                  std::function<void(const std::shared_ptr<Transaction> &)>(
                      callback),
                  transType);
    }
}

void DbClientImpl::makeTrans(
    const DbConnectionPtr &conn,
    std::function<void(const std::shared_ptr<Transaction> &)> &&callback,
    TransactionType transType)
{
    std::weak_ptr<DbClientImpl> weakThis = shared_from_this();
    auto trans = std::make_shared<TransactionImpl>(
        type_,
        conn,
        std::function<void(bool)>(),
        [weakThis, conn]() {
            auto thisPtr = weakThis.lock();
            if (!thisPtr)
                return;
            if (conn->status() == ConnectStatus::Bad)
            {
                return;
            }
            {
                std::lock_guard<std::mutex> guard(thisPtr->connectionsMutex_);
                if (thisPtr->connections_.find(conn) ==
                    thisPtr->connections_.end())
                {
                    assert(std::find(thisPtr->busyConnections_.begin(),
                                     thisPtr->busyConnections_.end(),
                                     conn) ==
                               thisPtr->busyConnections_.end() &&
                           std::find(thisPtr->readyConnections_.begin(),
                                     thisPtr->readyConnections_.end(),
                                     conn) ==
                               thisPtr->readyConnections_.end());

                    return;
                }
            }
            conn->loop()->queueInLoop([weakThis, conn]() {
                auto thisPtr = weakThis.lock();
                if (!thisPtr)
                    return;
                std::weak_ptr<DbConnection> weakConn = conn;
                conn->setIdleCallback([weakThis, weakConn]() {
                    auto thisPtr = weakThis.lock();
                    if (!thisPtr)
                        return;
                    auto connPtr = weakConn.lock();
                    if (!connPtr)
                        return;
                    thisPtr->handleNewTask(connPtr);
                });
                thisPtr->handleNewTask(conn);
            });
        },
        transType);
    trans->doBegin();
    trans->setMaxQueuedBytes(maxQueuedBytes_);
    if (timeout_ > 0.0)
    {
        trans->setTimeout(timeout_);
    }
    conn->loop()->queueInLoop(
        [callback = std::move(callback), trans]() { callback(trans); });
}

std::shared_ptr<Transaction> DbClientImpl::newTransaction(
    const std::function<void(bool)> &commitCallback,
    TransactionType transType) noexcept(false)
{
    std::promise<std::shared_ptr<Transaction>> pro;
    auto f = pro.get_future();
    newTransactionAsync(
        drogon::internal::currentQueryDeadline(),
        [&pro](const std::shared_ptr<Transaction> &trans) {
            pro.set_value(trans);
        },
        transType);
    auto trans = f.get();
    if (!trans)
    {
        bool noUsableConnection = false;
        {
            std::lock_guard<std::mutex> lock(connectionsMutex_);
            noUsableConnection =
                (failedSqliteConnections_ == numberOfConnections_);
        }
        if (noUsableConnection)
            throw BrokenConnection("No usable SQLite connections remain");
        throw TimeoutError("Timeout, no connection available for transaction");
    }
    trans->setCommitCallback(commitCallback);
    return trans;
}

void DbClientImpl::handleNewTask(const DbConnectionPtr &connPtr)
{
    std::function<void(const std::shared_ptr<Transaction> &)> transCallback;
    TransactionType transType{TransactionType::Deferred};
    std::shared_ptr<SqlCmd> cmd;
    for (;;)
    {
        transCallback = nullptr;
        cmd = nullptr;
        {
            std::lock_guard<std::mutex> guard(connectionsMutex_);
            if (!transCallbacks_.empty())
            {
                auto &entry = transCallbacks_.front();
                transCallback = std::move(*entry.first);
                transType = entry.second;
                transCallbacks_.pop_front();
            }
            else if (!sqlCmdBuffer_.empty())
            {
                cmd = std::move(sqlCmdBuffer_.front());
                sqlCmdBuffer_.pop_front();
                subQueuedBytes(*cmd);
            }
            else
            {
                eraseConnection(busyConnections_, connPtr);
                readyConnections_.push_back(connPtr);
            }
        }
        if (transCallback)
        {
            makeTrans(connPtr, std::move(transCallback), transType);
            return;
        }
        if (!cmd)
        {
            return;
        }
        if (drogon::internal::deadlineExpired(cmd->deadline_))
        {
            if (cmd->exceptionCallback_)
            {
                cmd->exceptionCallback_(std::make_exception_ptr(TimeoutError(
                    "SQL execution deadline exceeded while waiting for a "
                    "connection")));
            }
            continue;
        }
        break;
    }
    connPtr->execSqlWithDeadline(std::move(cmd->sql_),
                                 cmd->parametersNumber_,
                                 std::move(cmd->parameters_),
                                 std::move(cmd->lengths_),
                                 std::move(cmd->formats_),
                                 std::move(cmd->callback_),
                                 std::move(cmd->exceptionCallback_),
                                 cmd->deadline_);
}

DbConnectionPtr DbClientImpl::newConnection(ultrantor::EventLoop *loop)
{
    DbConnectionPtr connPtr;
    if (type_ == ClientType::PostgreSQL)
    {
#if USE_POSTGRESQL
#if LIBPQ_SUPPORTS_BATCH_MODE
        connPtr =
            std::make_shared<PgConnection>(loop, connectionInfo_, autoBatch_);
#else
        connPtr = std::make_shared<PgConnection>(loop, connectionInfo_, false);
#endif
#else
        return nullptr;
#endif
    }
    else if (type_ == ClientType::Mysql)
    {
#if USE_MYSQL
        connPtr = std::make_shared<MysqlConnection>(loop, connectionInfo_);
#else
        return nullptr;
#endif
    }
    else if (type_ == ClientType::Sqlite3)
    {
#if USE_SQLITE3
        connPtr = std::make_shared<Sqlite3Connection>(loop,
                                                      connectionInfo_,
                                                      sharedMutexPtr_,
                                                      initializationQueries_);
#else
        return nullptr;
#endif
    }
    else if (type_ == ClientType::Oracle || type_ == ClientType::Mssql)
    {
#if defined(DROGON_USE_ODBC)
        connPtr =
            std::make_shared<OdbcConnection>(loop, connectionInfo_, type_);
#else
        return nullptr;
#endif
    }
    else
    {
        return nullptr;
        (void)(loop);
    }
    connPtr->setMaxQueuedBytes(maxQueuedBytes_);
    std::weak_ptr<DbClientImpl> weakPtr = shared_from_this();
    connPtr->setCloseCallback([weakPtr](const DbConnectionPtr &closeConnPtr) {
        auto thisPtr = weakPtr.lock();
        if (!thisPtr)
            return;
        if (thisPtr->type_ == ClientType::Sqlite3)
        {
            decltype(sqlCmdBuffer_) commands;
            decltype(transCallbacks_) transactions;
            {
                std::lock_guard<std::mutex> guard(thisPtr->connectionsMutex_);
                if (thisPtr->connections_.find(closeConnPtr) ==
                    thisPtr->connections_.end())
                    return;
                eraseConnection(thisPtr->readyConnections_, closeConnPtr);
                eraseConnection(thisPtr->busyConnections_, closeConnPtr);
                ++thisPtr->failedSqliteConnections_;
                if (thisPtr->failedSqliteConnections_ ==
                    thisPtr->numberOfConnections_)
                {
                    commands.swap(thisPtr->sqlCmdBuffer_);
                    thisPtr->queuedCmdBytes_ = 0;
                    transactions.swap(thisPtr->transCallbacks_);
                }
            }
            closeConnPtr->disconnect();
            const auto error = std::make_exception_ptr(
                BrokenConnection("No usable SQLite connections remain"));
            for (const auto &command : commands)
                command->exceptionCallback_(error);
            for (const auto &transaction : transactions)
                (*transaction.first)(nullptr);
            return;
        }
        {
            std::lock_guard<std::mutex> guard(thisPtr->connectionsMutex_);
            eraseConnection(thisPtr->readyConnections_, closeConnPtr);
            eraseConnection(thisPtr->busyConnections_, closeConnPtr);
            assert(thisPtr->connections_.find(closeConnPtr) !=
                   thisPtr->connections_.end());
            thisPtr->connections_.erase(closeConnPtr);
        }
        auto loop = closeConnPtr->loop();
        if (thisPtr->type_ == ClientType::Oracle ||
            thisPtr->type_ == ClientType::Mssql)
        {
            loop = thisPtr->loops_.getNextLoop();
        }
        closeConnPtr->disconnect();
        loop->runAfter(thisPtr->reconnectInterval_,
                       [weakPtr, loop, closeConnPtr] {
                           auto thisPtr = weakPtr.lock();
                           if (!thisPtr)
                               return;

                           thisPtr->newConnection(loop);
                       });
    });
    connPtr->setOkCallback([weakPtr](const DbConnectionPtr &okConnPtr) {
        LOG_TRACE << "connected!";
        auto thisPtr = weakPtr.lock();
        if (!thisPtr)
            return;
        {
            std::lock_guard<std::mutex> guard(thisPtr->connectionsMutex_);
            thisPtr->busyConnections_.push_back(okConnPtr);
        }
        thisPtr->handleNewTask(okConnPtr);
    });
    std::weak_ptr<DbConnection> weakConn = connPtr;
    connPtr->setIdleCallback([weakPtr, weakConn]() {
        auto thisPtr = weakPtr.lock();
        if (!thisPtr)
            return;
        auto connPtr = weakConn.lock();
        if (!connPtr)
            return;
        thisPtr->handleNewTask(connPtr);
    });

    {
        std::lock_guard<std::mutex> guard(connectionsMutex_);
        if (closed_)
        {
            return nullptr;
        }
        connections_.insert(connPtr);
    }
    connPtr->init();
    return connPtr;
}

bool DbClientImpl::hasAvailableConnections() const noexcept
{
    std::lock_guard<std::mutex> lock(connectionsMutex_);
    return (!readyConnections_.empty()) || (!busyConnections_.empty());
}

void DbClientImpl::execSqlWithTimeout(
    const char *sql,
    size_t sqlLength,
    size_t paraNum,
    std::vector<const char *> &&parameters,
    std::vector<int> &&length,
    std::vector<int> &&format,
    ResultCallback &&rcb,
    std::function<void(const std::exception_ptr &)> &&ecb,
    std::chrono::duration<double> timeoutDuration,
    Deadline deadline)
{
    DbConnectionPtr conn;
    assert(timeoutDuration.count() > 0.0);
    // When the timeout comes from the client-level setTimeout() rather
    // than an explicit Deadline, synthesize a deadline so the backend's
    // cancel machinery (PQcancel / mariadb_cancel / ODBC QUERY_TIMEOUT /
    // SQLite progress handler) is armed. Without it the user is told
    // "timeout" while the query keeps running server-side and the
    // connection stays busy until natural completion.
    if (deadline.isNone())
    {
        auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
            timeoutDuration);
        if (millis.count() <= 0)
        {
            millis = std::chrono::milliseconds{1};
        }
        deadline = Deadline::after(millis);
    }
    auto cmd = std::make_shared<std::weak_ptr<SqlCmd>>();
    bool busy = false;
    bool unavailable = false;
    auto ecpPtr =
        std::make_shared<std::function<void(const std::exception_ptr &)>>(
            std::move(ecb));
    std::weak_ptr<DbClientImpl> weakThis = shared_from_this();
    auto timeoutFlagPtr = std::make_shared<drogon::TaskTimeoutFlag>(
        loops_.getNextLoop(),
        timeoutDuration,
        [cmd, ecpPtr, weakThis]() {
            auto cbPtr = (*cmd).lock();
            auto thisPtr = weakThis.lock();
            if (cbPtr && thisPtr)
            {
                std::lock_guard<std::mutex> lock(thisPtr->connectionsMutex_);
                for (auto iter = thisPtr->sqlCmdBuffer_.begin();
                     iter != thisPtr->sqlCmdBuffer_.end();
                     ++iter)
                {
                    if (*iter == cbPtr)
                    {
                        thisPtr->subQueuedBytes(**iter);
                        thisPtr->sqlCmdBuffer_.erase(iter);
                        break;
                    }
                }
            }
            (*ecpPtr)(
                std::make_exception_ptr(TimeoutError("SQL execution timeout")));
        });
    auto resultCallback = [rcb = std::move(rcb),
                           timeoutFlagPtr](const Result &result) {
        if (timeoutFlagPtr->done())
            return;
        rcb(result);
    };

    auto exceptionCallback = [ecpPtr,
                              timeoutFlagPtr](const std::exception_ptr &err) {
        if (timeoutFlagPtr->done())
            return;
        (*ecpPtr)(err);
    };

    {
        std::lock_guard<std::mutex> guard(connectionsMutex_);

        if (failedSqliteConnections_ == numberOfConnections_)
        {
            unavailable = true;
        }
        else if (readyConnections_.size() == 0)
        {
            const size_t cost = sqlCmdApproxBytes(
                std::string_view{sql, sqlLength}, length);
            if (sqlCmdBuffer_.size() > 200000 || queuedBytesExceeded(cost))
            {
                busy = true;
            }
            else
            {
                auto command =
                    std::make_shared<SqlCmd>(std::string_view{sql, sqlLength},
                                             paraNum,
                                             std::move(parameters),
                                             std::move(length),
                                             std::move(format),
                                             std::move(resultCallback),
                                             std::move(exceptionCallback));
                command->deadline_ = deadline;
                addQueuedBytes(*command);
                sqlCmdBuffer_.emplace_back(command);
                *cmd = command;
            }
        }
        else
        {
            conn = readyConnections_.back();
            readyConnections_.pop_back();
            busyConnections_.push_back(conn);
        }
    }
    if (conn)
    {
        conn->execSqlWithDeadline(std::string_view{sql, sqlLength},
                                  paraNum,
                                  std::move(parameters),
                                  std::move(length),
                                  std::move(format),
                                  std::move(resultCallback),
                                  std::move(exceptionCallback),
                                  deadline);
        timeoutFlagPtr->runTimer();
        return;
    }

    if (unavailable)
    {
        exceptionCallback(std::make_exception_ptr(
            BrokenConnection("No usable SQLite connections remain")));
        return;
    }
    if (busy)
    {
        exceptionCallback(
            std::make_exception_ptr(Failure("Too many queries in buffer")));
        return;
    }

    timeoutFlagPtr->runTimer();
}
