#include "DbClientLockFree.h"
#include "DbConnection.h"
#include "TransactionImpl.h"
#include "../../lib/src/TaskTimeoutFlag.h"
#include <drogon/config.h>
#include <drogon/drogon.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/Exception.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/Channel.h>
#include <exception>
#include <memory>
#include <optional>
#include <thread>
#include <vector>
#include <unordered_set>

#if USE_POSTGRESQL
#include "postgresql_impl/PgConnection.h"
#endif
#if USE_MYSQL
#include "mysql_impl/MysqlConnection.h"
#endif

#ifndef _WIN32
#include <unistd.h>
#endif

using namespace drogon::orm;

DbClientLockFree::DbClientLockFree(const std::string &connInfo,
                                   ultrantor::EventLoop *loop,
                                   ClientType type,
#if LIBPQ_SUPPORTS_BATCH_MODE
                                   size_t connectionNumberPerLoop,
                                   bool autoBatch)
#else
                                   size_t connectionNumberPerLoop)
#endif
    // Initializer order matches the DbClientLockFree member declaration
    // order (connectionInfo_ -> loop_ -> numberOfConnections_ ->
    // autoBatch_); -Wreorder.
    : connectionInfo_(connInfo),
      loop_(loop),
      numberOfConnections_(connectionNumberPerLoop)
#if LIBPQ_SUPPORTS_BATCH_MODE
      ,
      autoBatch_(autoBatch)
#endif
{
    type_ = type;
    LOG_TRACE << "type=" << (int)type;
    if (type == ClientType::PostgreSQL || type == ClientType::Mysql)
    {
        loop_->queueInLoop([this]() {
            for (size_t i = 0; i < numberOfConnections_; ++i)
                newConnection();
        });
    }
    else
    {
        LOG_ERROR << "No supported database type:" << (int)type;
    }
}

DbClientLockFree::~DbClientLockFree() noexcept
{
    closeAll();
}

void DbClientLockFree::closeAll()
{
    // Drain the queued work before tearing connections down: otherwise
    // callbacks for queued commands and transaction waiters are silently
    // dropped and their coroutine/promise waiters hang forever at
    // shutdown. Invoking these callbacks also claims any pending
    // per-command/per-transaction timeout flag (first-claim-wins), so no
    // callback runs twice.
    std::deque<std::shared_ptr<SqlCmd>> commands;
    commands.swap(sqlCmdBuffer_);
    queuedCmdBytes_ = 0;
    std::deque<TransCallbackEntry> transactions;
    transactions.swap(transCallbacks_);
    for (auto &conn : connections_)
    {
        conn->disconnect();
    }
    connections_.clear();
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
}

void DbClientLockFree::execSql(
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
    loop_->assertInLoopThread();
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
        if (!effectiveTimeout || clientTimeout < *effectiveTimeout)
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
    if (!connections_.empty() && sqlCmdBuffer_.empty() &&
        transCallbacks_.empty())
    {
#if (!LIBPQ_SUPPORTS_BATCH_MODE)
        for (auto &conn : connections_)
        {
            if (!conn->isWorking() &&
                (transSet_.empty() || transSet_.find(conn) == transSet_.end()))
            {
                conn->execSql(
                    std::string_view{sql, sqlLength},
                    paraNum,
                    std::move(parameters),
                    std::move(length),
                    std::move(format),
                    [rcb = std::move(rcb),
                     weakThis = weak_from_this()](const Result &r) {
                        auto thisPtr = weakThis.lock();
                        if (!thisPtr)
                        {
                            // Client destroyed; drop the result instead of
                            // touching freed members (queued work has been
                            // resolved by closeAll()).
                            return;
                        }
                        if (thisPtr->sqlCmdBuffer_.empty())
                        {
                            rcb(r);
                        }
                        else
                        {
                            thisPtr->loop_->queueInLoop(
                                [rcb = std::move(rcb), r]() { rcb(r); });
                        }
                    },
                    std::move(exceptCallback));
                return;
            }
        }
#else
        if (type_ != ClientType::PostgreSQL)
        {
            for (auto &conn : connections_)
            {
                if (!conn->isWorking() &&
                    (transSet_.empty() ||
                     transSet_.find(conn) == transSet_.end()))
                {
                    conn->execSql(
                        std::string_view{sql, sqlLength},
                        paraNum,
                        std::move(parameters),
                        std::move(length),
                        std::move(format),
                        [rcb = std::move(rcb),
                         weakThis = weak_from_this()](const Result &r) {
                            auto thisPtr = weakThis.lock();
                            if (!thisPtr)
                            {
                                // Client destroyed; drop the result instead
                                // of touching freed members (queued work
                                // has been resolved by closeAll()).
                                return;
                            }
                            if (thisPtr->sqlCmdBuffer_.empty())
                            {
                                rcb(r);
                            }
                            else
                            {
                                thisPtr->loop_->queueInLoop(
                                    [rcb = std::move(rcb), r]() { rcb(r); });
                            }
                        },
                        std::move(exceptCallback));
                    return;
                }
            }
        }
        else
        {
            for (size_t i = 0; i < connections_.size(); ++i)
            {
                auto &conn = connections_[connectionPos_++];
                if (connectionPos_ >= connections_.size())
                    connectionPos_ = 0;
                if (transSet_.empty() ||
                    transSet_.find(conn) == transSet_.end())
                {
                    conn->execSql(std::string_view{sql, sqlLength},
                                  paraNum,
                                  std::move(parameters),
                                  std::move(length),
                                  std::move(format),
                                  std::move(rcb),
                                  std::move(exceptCallback));
                    return;
                }
            }
        }

#endif
    }

    if (sqlCmdBuffer_.size() > 20000 ||
        queuedBytesExceeded(
            sqlCmdApproxBytes(std::string_view{sql, sqlLength}, length)))
    {
        auto exceptPtr =
            std::make_exception_ptr(Failure("Too many queries in buffer"));
        exceptCallback(exceptPtr);
        return;
    }
    auto queuedCmd = std::make_shared<SqlCmd>(
        std::string_view{sql, sqlLength},
        paraNum,
        std::move(parameters),
        std::move(length),
        std::move(format),
        [rcb = std::move(rcb), weakThis = weak_from_this()](const Result &r) {
            auto thisPtr = weakThis.lock();
            if (!thisPtr)
            {
                // Client destroyed; drop the result instead of touching
                // freed members (queued work has been resolved by
                // closeAll()).
                return;
            }
            if (thisPtr->sqlCmdBuffer_.empty())
            {
                rcb(r);
            }
            else
            {
                thisPtr->loop_->queueInLoop(
                    [rcb = std::move(rcb), r]() { rcb(r); });
            }
        },
        std::move(exceptCallback));
    addQueuedBytes(*queuedCmd);
    sqlCmdBuffer_.emplace_back(std::move(queuedCmd));
}

std::shared_ptr<Transaction> DbClientLockFree::newTransaction(
    const std::function<void(bool)> &,
    TransactionType) noexcept(false)
{
    LOG_ERROR
        << "You can't use the synchronous interface in the fast Database "
           "client, please use the asynchronous version (newTransactionAsync)";
    assert(0);
    return nullptr;
}

void DbClientLockFree::newTransactionAsync(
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

void DbClientLockFree::newTransactionAsync(
    Deadline deadline,
    const std::function<void(const std::shared_ptr<Transaction> &)> &callback,
    TransactionType transType)
{
    loop_->assertInLoopThread();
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

void DbClientLockFree::setMaxQueuedBytes(size_t bytes)
{
    maxQueuedBytes_ = bytes;
    std::weak_ptr<DbClientLockFree> weakThis = weak_from_this();
    loop_->queueInLoop([weakThis, bytes]() {
        auto thisPtr = weakThis.lock();
        if (!thisPtr)
        {
            return;
        }
        for (auto &conn : thisPtr->connectionHolders_)
        {
            conn->setMaxQueuedBytes(bytes);
        }
    });
}

void DbClientLockFree::newTransactionAsyncImpl(
    const std::function<void(const std::shared_ptr<Transaction> &)> &callback,
    TransactionType transType,
    std::optional<std::chrono::duration<double>> waitTimeout)
{
    loop_->assertInLoopThread();
    for (auto &conn : connections_)
    {
        if (!conn->isWorking() && transSet_.find(conn) == transSet_.end())
        {
            makeTrans(conn,
                      std::function<void(const std::shared_ptr<Transaction> &)>(
                          callback),
                      transType);
            return;
        }
    }

    if (transCallbacks_.size() >= kMaxQueuedTransactions)
    {
        callback(nullptr);
        return;
    }
    auto callbackPtr = std::make_shared<
        std::function<void(const std::shared_ptr<Transaction> &)>>(callback);
    if (waitTimeout)
    {
        auto newCallbackPtr = std::make_shared<std::weak_ptr<
            std::function<void(const std::shared_ptr<Transaction> &)>>>();
        // Capture weakly: the timer is not cancelled on client
        // destruction, and a raw `this` capture would touch transCallbacks_
        // after the client is gone (UAF). Mirrors DbClientImpl.
        std::weak_ptr<DbClientLockFree> weakThis = weak_from_this();
        auto timeoutFlagPtr = std::make_shared<TaskTimeoutFlag>(
            loop_,
            *waitTimeout,
            [callbackPtr, weakThis, newCallbackPtr]() {
                auto cbPtr = (*newCallbackPtr).lock();
                auto thisPtr = weakThis.lock();
                if (cbPtr && thisPtr)
                {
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
            [callbackPtr,
             timeoutFlagPtr](const std::shared_ptr<Transaction> &trans) {
                if (timeoutFlagPtr->done())
                    return;
                (*callbackPtr)(trans);
            });
        *newCallbackPtr = callbackPtr;
        timeoutFlagPtr->runTimer();
    }
    transCallbacks_.push_back({callbackPtr, transType});
}

void DbClientLockFree::makeTrans(
    const DbConnectionPtr &conn,
    std::function<void(const std::shared_ptr<Transaction> &)> &&callback,
    TransactionType transType)
{
    std::weak_ptr<DbClientLockFree> weakThis = shared_from_this();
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
            if (!thisPtr->transCallbacks_.empty())
            {
                auto &entry = thisPtr->transCallbacks_.front();
                auto nextCallback = std::move(*entry.first);
                auto nextType = entry.second;
                thisPtr->transCallbacks_.pop_front();
                thisPtr->makeTrans(conn, std::move(nextCallback), nextType);
                return;
            }

            for (auto &connPtr : thisPtr->connections_)
            {
                if (connPtr == conn)
                {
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
                        thisPtr->transSet_.erase(conn);
                        thisPtr->handleNewTask(conn);
                    });
                    break;
                }
            }
        },
        transType);
    transSet_.insert(conn);
    trans->doBegin();
    trans->setMaxQueuedBytes(maxQueuedBytes_);
    if (timeout_ > 0.0)
    {
        trans->setTimeout(timeout_);
    }
    conn->loop()->queueInLoop(
        [callback = std::move(callback), trans] { callback(trans); });
}

void DbClientLockFree::handleNewTask(const DbConnectionPtr &conn)
{
    assert(conn);
    assert(!conn->isWorking());

    if (!transCallbacks_.empty())
    {
        auto &entry = transCallbacks_.front();
        auto callback = std::move(*entry.first);
        auto transType = entry.second;
        transCallbacks_.pop_front();
        makeTrans(conn, std::move(callback), transType);
        return;
    }

    if (!sqlCmdBuffer_.empty())
    {
#if LIBPQ_SUPPORTS_BATCH_MODE
        if (type_ != ClientType::PostgreSQL)
        {
            while (!sqlCmdBuffer_.empty() &&
                   drogon::internal::deadlineExpired(
                       sqlCmdBuffer_.front()->deadline_))
            {
                auto expiredCmd = std::move(sqlCmdBuffer_.front());
                sqlCmdBuffer_.pop_front();
                subQueuedBytes(*expiredCmd);
                if (expiredCmd->exceptionCallback_)
                {
                    expiredCmd->exceptionCallback_(
                        std::make_exception_ptr(TimeoutError(
                            "SQL execution deadline exceeded while waiting "
                            "for a connection")));
                }
            }
            if (sqlCmdBuffer_.empty())
            {
                return;
            }
            std::shared_ptr<SqlCmd> cmd = std::move(sqlCmdBuffer_.front());
            sqlCmdBuffer_.pop_front();
            subQueuedBytes(*cmd);
            conn->execSqlWithDeadline(std::move(cmd->sql_),
                                      cmd->parametersNumber_,
                                      std::move(cmd->parameters_),
                                      std::move(cmd->lengths_),
                                      std::move(cmd->formats_),
                                      std::move(cmd->callback_),
                                      std::move(cmd->exceptionCallback_),
                                      cmd->deadline_);
        }
        else
        {
            std::deque<std::shared_ptr<SqlCmd>> cmds;
            using std::swap;
            swap(cmds, sqlCmdBuffer_);
            queuedCmdBytes_ = 0;
            conn->batchSql(std::move(cmds));
        }
#else
        while (!sqlCmdBuffer_.empty() &&
               drogon::internal::deadlineExpired(
                   sqlCmdBuffer_.front()->deadline_))
        {
            auto expiredCmd = std::move(sqlCmdBuffer_.front());
            sqlCmdBuffer_.pop_front();
            subQueuedBytes(*expiredCmd);
            if (expiredCmd->exceptionCallback_)
            {
                expiredCmd->exceptionCallback_(std::make_exception_ptr(
                    TimeoutError("SQL execution deadline exceeded while "
                                 "waiting for a connection")));
            }
        }
        if (sqlCmdBuffer_.empty())
        {
            return;
        }
        std::shared_ptr<SqlCmd> cmd = std::move(sqlCmdBuffer_.front());
        sqlCmdBuffer_.pop_front();
        subQueuedBytes(*cmd);
        conn->execSqlWithDeadline(std::move(cmd->sql_),
                                  cmd->parametersNumber_,
                                  std::move(cmd->parameters_),
                                  std::move(cmd->lengths_),
                                  std::move(cmd->formats_),
                                  std::move(cmd->callback_),
                                  std::move(cmd->exceptionCallback_),
                                  cmd->deadline_);
#endif
        return;
    }
}

DbConnectionPtr DbClientLockFree::newConnection()
{
    DbConnectionPtr connPtr;
    if (type_ == ClientType::PostgreSQL)
    {
#if USE_POSTGRESQL
#if LIBPQ_SUPPORTS_BATCH_MODE
        connPtr =
            std::make_shared<PgConnection>(loop_, connectionInfo_, autoBatch_);
#else
        connPtr = std::make_shared<PgConnection>(loop_, connectionInfo_, false);
#endif
#else
        return nullptr;
#endif
    }
    else if (type_ == ClientType::Mysql)
    {
#if USE_MYSQL
        connPtr = std::make_shared<MysqlConnection>(loop_, connectionInfo_);
#else
        return nullptr;
#endif
    }
    else
    {
        return nullptr;
    }

    connPtr->setMaxQueuedBytes(maxQueuedBytes_);
    std::weak_ptr<DbClientLockFree> weakPtr = shared_from_this();
    connPtr->setCloseCallback([weakPtr](const DbConnectionPtr &closeConnPtr) {
        auto thisPtr = weakPtr.lock();
        if (!thisPtr)
            return;

        auto iter = std::find(thisPtr->connections_.begin(),
                              thisPtr->connections_.end(),
                              closeConnPtr);
        if (iter != thisPtr->connections_.end())
            thisPtr->connections_.erase(iter);

        iter = std::find(thisPtr->connectionHolders_.begin(),
                         thisPtr->connectionHolders_.end(),
                         closeConnPtr);
        if (iter != thisPtr->connectionHolders_.end())
            thisPtr->connectionHolders_.erase(iter);

        thisPtr->transSet_.erase(closeConnPtr);
        thisPtr->loop_->runAfter(thisPtr->reconnectInterval_,
                                 [weakPtr, closeConnPtr] {
                                     auto thisPtr = weakPtr.lock();
                                     if (!thisPtr)
                                         return;
                                     thisPtr->newConnection();
                                 });
    });
    connPtr->setOkCallback([weakPtr](const DbConnectionPtr &okConnPtr) {
        LOG_TRACE << "connected!";
        auto thisPtr = weakPtr.lock();
        if (!thisPtr)
            return;
        thisPtr->connections_.push_back(okConnPtr);
        thisPtr->handleNewTask(okConnPtr);
    });
    std::weak_ptr<DbConnection> weakConnPtr = connPtr;
    connPtr->setIdleCallback([weakPtr, weakConnPtr]() {
        auto thisPtr = weakPtr.lock();
        if (!thisPtr)
            return;
        auto connPtr = weakConnPtr.lock();
        if (!connPtr)
            return;
        thisPtr->handleNewTask(connPtr);
    });

    connectionHolders_.push_back(connPtr);
    connPtr->init();
    return connPtr;
}

bool DbClientLockFree::hasAvailableConnections() const noexcept
{
    return !connections_.empty();
}

void DbClientLockFree::execSqlWithTimeout(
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
    auto commandPtr = std::make_shared<std::weak_ptr<SqlCmd>>();
    auto ecpPtr =
        std::make_shared<std::function<void(const std::exception_ptr &)>>(
            std::move(ecb));
    std::weak_ptr<DbClientLockFree> weakThis = shared_from_this();
    auto timeoutFlagPtr = std::make_shared<drogon::TaskTimeoutFlag>(
        loop_,
        timeoutDuration,
        [commandPtr, ecpPtr, weakThis]() {
            auto cbPtr = (*commandPtr).lock();
            auto thisPtr = weakThis.lock();
            if (cbPtr && thisPtr)
            {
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
    if (!connections_.empty() && sqlCmdBuffer_.empty() &&
        transCallbacks_.empty())
    {
#if (!LIBPQ_SUPPORTS_BATCH_MODE)
        for (auto &conn : connections_)
        {
            if (!conn->isWorking() &&
                (transSet_.empty() || transSet_.find(conn) == transSet_.end()))
            {
                conn->execSqlWithDeadline(
                    std::string_view{sql, sqlLength},
                    paraNum,
                    std::move(parameters),
                    std::move(length),
                    std::move(format),
                    [resultCallback = std::move(resultCallback),
                     weakThis = weak_from_this()](const Result &r) {
                        auto thisPtr = weakThis.lock();
                        if (!thisPtr)
                        {
                            // Client destroyed; drop the result instead of
                            // touching freed members (queued work has been
                            // resolved by closeAll()).
                            return;
                        }
                        if (thisPtr->sqlCmdBuffer_.empty())
                        {
                            resultCallback(r);
                        }
                        else
                        {
                            thisPtr->loop_->queueInLoop(
                                [resultCallback =
                                     std::move(resultCallback),
                                 r]() { resultCallback(r); });
                        }
                    },
                    std::move(exceptionCallback),
                    deadline);
                timeoutFlagPtr->runTimer();
                return;
            }
        }
#else
        if (type_ != ClientType::PostgreSQL)
        {
            for (auto &conn : connections_)
            {
                if (!conn->isWorking() &&
                    (transSet_.empty() ||
                     transSet_.find(conn) == transSet_.end()))
                {
                    conn->execSqlWithDeadline(
                        std::string_view{sql, sqlLength},
                        paraNum,
                        std::move(parameters),
                        std::move(length),
                        std::move(format),
                        [resultCallback = std::move(resultCallback),
                         weakThis = weak_from_this()](const Result &r) {
                            auto thisPtr = weakThis.lock();
                            if (!thisPtr)
                            {
                                // Client destroyed; drop the result instead
                                // of touching freed members (queued work
                                // has been resolved by closeAll()).
                                return;
                            }
                            if (thisPtr->sqlCmdBuffer_.empty())
                            {
                                resultCallback(r);
                            }
                            else
                            {
                                thisPtr->loop_->queueInLoop(
                                    [resultCallback =
                                         std::move(resultCallback),
                                     r]() { resultCallback(r); });
                            }
                        },
                        std::move(exceptionCallback),
                        deadline);
                    timeoutFlagPtr->runTimer();
                    return;
                }
            }
        }
        else
        {
            for (size_t i = 0; i < connections_.size(); ++i)
            {
                auto &conn = connections_[connectionPos_++];
                if (connectionPos_ >= connections_.size())
                    connectionPos_ = 0;
                if (transSet_.empty() ||
                    transSet_.find(conn) == transSet_.end())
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
            }
        }

#endif
    }

    if (sqlCmdBuffer_.size() > 20000 ||
        queuedBytesExceeded(
            sqlCmdApproxBytes(std::string_view{sql, sqlLength}, length)))
    {
        exceptionCallback(
            std::make_exception_ptr(Failure("Too many queries in buffer")));
        return;
    }
    auto cmdPtr = std::make_shared<SqlCmd>(
        std::string_view{sql, sqlLength},
        paraNum,
        std::move(parameters),
        std::move(length),
        std::move(format),
        [resultCallback = std::move(resultCallback),
         weakThis = weak_from_this()](const Result &r) {
            auto thisPtr = weakThis.lock();
            if (!thisPtr)
            {
                // Client destroyed; drop the result instead of touching
                // freed members (queued work has been resolved by
                // closeAll()).
                return;
            }
            if (thisPtr->sqlCmdBuffer_.empty())
            {
                resultCallback(r);
            }
            else
            {
                thisPtr->loop_->queueInLoop(
                    [resultCallback = std::move(resultCallback),
                     r]() { resultCallback(r); });
            }
        },
        std::move(exceptionCallback));
    cmdPtr->deadline_ = deadline;
    addQueuedBytes(*cmdPtr);
    sqlCmdBuffer_.emplace_back(cmdPtr);
    *commandPtr = cmdPtr;
    timeoutFlagPtr->runTimer();
}
