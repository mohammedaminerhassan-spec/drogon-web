#include "PgConnection.h"
#include "PostgreSQLResultImpl.h"
#include <drogon/orm/Exception.h>
#include <drogon/utils/Utilities.h>
#include <string_view>
#include <ultrantor/utils/Logger.h>
#include <memory>
#include <stdio.h>

using namespace drogon;
using namespace drogon::orm;

namespace drogon
{
namespace orm
{
Result makeResult(std::shared_ptr<PGresult> &&r = nullptr)
{
    return Result(std::make_shared<PostgreSQLResultImpl>(std::move(r)));
}

}
}

int PgConnection::flush()
{
    auto ret = PQflush(connectionPtr_.get());
    if (ret == 1)
    {
        if (!channel_.isWriting())
        {
            channel_.enableWriting();
        }
    }
    else if (ret == 0)
    {
        if (channel_.isWriting())
        {
            channel_.disableWriting();
        }
    }
    return ret;
}

PgConnection::PgConnection(ultrantor::EventLoop *loop,
                           const std::string &connInfo,
                           bool)
    : DbConnection(loop),
      connectionPtr_(
          std::shared_ptr<PGconn>(PQconnectStart(connInfo.c_str()),
                                  [](PGconn *conn) { PQfinish(conn); })),
      channel_(loop, PQsocket(connectionPtr_.get()))
{
    if (channel_.fd() < 0)
    {
        LOG_ERROR << "Failed to create Postgres connection";
    }
}

void PgConnection::init()
{
    if (channel_.fd() < 0)
    {
        LOG_ERROR << "Connection with Postgres could not be established";
        if (closeCallback_)
        {
            auto thisPtr = shared_from_this();
            closeCallback_(thisPtr);
        }
        return;
    }

    PQsetnonblocking(connectionPtr_.get(), 1);
    channel_.setReadCallback([this]() {
        if (status_ == ConnectStatus::Bad)
        {
            return;
        }
        if (status_ != ConnectStatus::Ok)
        {
            pgPoll();
        }
        else
        {
            handleRead();
        }
    });
    channel_.setWriteCallback([this]() {
        if (status_ == ConnectStatus::Ok)
        {
            auto ret = PQflush(connectionPtr_.get());
            if (ret == 0)
            {
                channel_.disableWriting();
                return;
            }
            else if (ret < 0)
            {
                channel_.disableWriting();
                LOG_ERROR << "PQflush error:"
                          << PQerrorMessage(connectionPtr_.get());
                return;
            }
        }
        else if (status_ != ConnectStatus::Bad)
        {
            pgPoll();
        }
    });
    channel_.setCloseCallback([this]() { handleClosed(); });
    channel_.setErrorCallback([this]() { handleClosed(); });
    channel_.enableReading();
    channel_.enableWriting();
}

void PgConnection::handleClosed()
{
    loop_->assertInLoopThread();
    if (status_ == ConnectStatus::Bad)
        return;
    status_ = ConnectStatus::Bad;
    removeChannel(channel_);

    if (isWorking_)
    {
        isWorking_ = false;
        handleFatalError();
        callback_ = nullptr;
    }

    assert(closeCallback_);
    auto thisPtr = shared_from_this();
    closeCallback_(thisPtr);
}

void PgConnection::disconnect()
{
    std::promise<int> pro;
    auto f = pro.get_future();
    auto thisPtr = shared_from_this();
    loop_->runInLoop([thisPtr, &pro]() {
        thisPtr->status_ = ConnectStatus::Bad;
        thisPtr->removeChannel(thisPtr->channel_);
        thisPtr->connectionPtr_.reset();
        pro.set_value(1);
    });
    f.get();
}

void PgConnection::pgPoll()
{
    loop_->assertInLoopThread();
    auto connStatus = PQconnectPoll(connectionPtr_.get());

    switch (connStatus)
    {
        case PGRES_POLLING_FAILED:
            LOG_ERROR << "!!!Pg connection failed: "
                      << PQerrorMessage(connectionPtr_.get());
            if (status_ == ConnectStatus::None)
            {
                handleClosed();
            }
            break;
        case PGRES_POLLING_WRITING:
            if (!channel_.isWriting())
                channel_.enableWriting();
            break;
        case PGRES_POLLING_READING:
            if (!channel_.isReading())
                channel_.enableReading();
            if (channel_.isWriting())
                channel_.disableWriting();
            break;

        case PGRES_POLLING_OK:
            if (status_ != ConnectStatus::Ok)
            {
                status_ = ConnectStatus::Ok;
                assert(okCallback_);
                okCallback_(shared_from_this());
            }
            if (!channel_.isReading())
                channel_.enableReading();
            if (channel_.isWriting())
                channel_.disableWriting();
            break;
        case PGRES_POLLING_ACTIVE:
            break;
        default:
            break;
    }
}

void PgConnection::execSqlInLoop(
    std::string_view &&sql,
    size_t paraNum,
    std::vector<const char *> &&parameters,
    std::vector<int> &&length,
    std::vector<int> &&format,
    ResultCallback &&rcb,
    std::function<void(const std::exception_ptr &)> &&exceptCallback,
    Deadline deadline)
{
    LOG_TRACE << sql;
    loop_->assertInLoopThread();
    assert(paraNum == parameters.size());
    assert(paraNum == length.size());
    assert(paraNum == format.size());
    assert(rcb);
    assert(!isWorking_);
    assert(!sql.empty());
    if (status_ != ConnectStatus::Ok)
    {
        LOG_ERROR << "Connection is not ready";
        auto exceptPtr =
            std::make_exception_ptr(drogon::orm::BrokenConnection());
        exceptCallback(exceptPtr);
        return;
    }
    if (drogon::internal::deadlineExpired(deadline))
    {
        exceptCallback(std::make_exception_ptr(TimeoutError(
            "SQL execution deadline exceeded before dispatch")));
        if (idleCb_)
        {
            idleCb_();
        }
        return;
    }
    armDeadlineCancelTimer(deadline);
    retriedMissingStatement_ = false;
    sql_ = std::move(sql);
    callback_ = std::move(rcb);
    isWorking_ = true;
    exceptionCallback_ = std::move(exceptCallback);
    if (paraNum == 0)
    {
        isPreparingStatement_ = false;
        // No prepared statement involved: clear the saved-execution state
        // so a stale parametersNumber_ can never trigger the
        // lost-prepared-statement retry path.
        parametersNumber_ = 0;
        parameters_.clear();
        lengths_.clear();
        formats_.clear();
        if (PQsendQueryParams(connectionPtr_.get(),
                              sql_.data(),
                              0,
                              nullptr,
                              nullptr,
                              nullptr,
                              nullptr,
                              0) == 0)
        {
            LOG_ERROR << "send query error: "
                      << PQerrorMessage(connectionPtr_.get());
            if (isWorking_)
            {
                isWorking_ = false;
                isPreparingStatement_ = false;
                handleFatalError();
                callback_ = nullptr;
                if (idleCb_)
                {
                    idleCb_();
                }
            }
            return;
        }
        flush();
    }
    else
    {
        auto iter = preparedStatementsMap_.find(sql_);
        if (iter != preparedStatementsMap_.end())
        {
            isPreparingStatement_ = false;
            touchPreparedStatement(iter->second);
            // Keep the arguments so a lost-prepared-statement error
            // (SQLSTATE 26000) can be retried transparently after a
            // re-PREPARE (see handleRead()).
            parametersNumber_ = static_cast<int>(paraNum);
            parameters_ = std::move(parameters);
            lengths_ = std::move(length);
            formats_ = std::move(format);
            if (PQsendQueryPrepared(connectionPtr_.get(),
                                    iter->second.name.c_str(),
                                    parametersNumber_,
                                    parameters_.data(),
                                    lengths_.data(),
                                    formats_.data(),
                                    0) == 0)
            {
                LOG_ERROR << "send query error: "
                          << PQerrorMessage(connectionPtr_.get());
                if (isWorking_)
                {
                    isWorking_ = false;
                    isPreparingStatement_ = false;
                    handleFatalError();
                    callback_ = nullptr;
                    if (idleCb_)
                    {
                        idleCb_();
                    }
                }
                return;
            }
        }
        else
        {
            isPreparingStatement_ = true;
            statementName_ = newStmtName();
            if (PQsendPrepare(connectionPtr_.get(),
                              statementName_.c_str(),
                              sql_.data(),
                              static_cast<int>(paraNum),
                              nullptr) == 0)
            {
                LOG_ERROR << "send query error: "
                          << PQerrorMessage(connectionPtr_.get());
                if (isWorking_)
                {
                    isWorking_ = false;
                    handleFatalError();
                    callback_ = nullptr;
                    if (idleCb_)
                    {
                        idleCb_();
                    }
                }
                return;
            }
            parametersNumber_ = static_cast<int>(paraNum);
            parameters_ = std::move(parameters);
            lengths_ = std::move(length);
            formats_ = std::move(format);
        }
        flush();
    }
}

void PgConnection::handleRead()
{
    loop_->assertInLoopThread();
    std::shared_ptr<PGresult> res;

    if (!consumeInput())
    {
        LOG_ERROR << "Failed to consume pg input:"
                  << PQerrorMessage(connectionPtr_.get());
        if (isWorking_)
        {
            isWorking_ = false;
            handleFatalError();
            callback_ = nullptr;
        }
        handleClosed();
        return;
    }
    if (PQisBusy(connectionPtr_.get()))
    {
        return;
    }
    while ((res = std::shared_ptr<PGresult>(PQgetResult(connectionPtr_.get()),
                                            [](PGresult *p) { PQclear(p); })))
    {
        auto type = PQresultStatus(res.get());
        if (isDeallocating_)
        {
            if (type == PGRES_BAD_RESPONSE || type == PGRES_FATAL_ERROR)
            {
                LOG_WARN << "Failed to deallocate prepared statement: "
                         << PQerrorMessage(connectionPtr_.get());
            }
            continue;
        }
        if (type == PGRES_BAD_RESPONSE || type == PGRES_FATAL_ERROR)
        {
            LOG_WARN << PQerrorMessage(connectionPtr_.get());
            if (isWorking_)
            {
                if (!isPreparingStatement_ &&
                    detail::pgResultIsMissingPreparedStatement(res.get()) &&
                    !retriedMissingStatement_ && parametersNumber_ > 0)
                {
                    // The server lost our prepared statement (session
                    // reset, pgbouncer, ...). Evict the stale cache entry,
                    // re-PREPARE once and re-execute transparently before
                    // surfacing an error to the user; otherwise the first
                    // query after each reset always fails.
                    evictPreparedStatement(sql_);
                    retriedMissingStatement_ = true;
                    isPreparingStatement_ = true;
                    statementName_ = newStmtName();
                    if (PQsendPrepare(connectionPtr_.get(),
                                      statementName_.c_str(),
                                      sql_.data(),
                                      parametersNumber_,
                                      nullptr) == 0)
                    {
                        LOG_ERROR << "send prepare error: "
                                  << PQerrorMessage(connectionPtr_.get());
                        isWorking_ = false;
                        isPreparingStatement_ = false;
                        handleFatalError(res.get());
                        callback_ = nullptr;
                    }
                    else
                    {
                        flush();
                    }
                }
                else
                {
                    handleFatalError(res.get());
                    callback_ = nullptr;
                }
            }
        }
        else
        {
            if (isWorking_)
            {
                if (!isPreparingStatement_)
                {
                    auto r = makeResult(std::move(res));
                    try
                    {
                        callback_(r);
                    }
                    catch (const std::exception &e)
                    {
                        // A throwing user callback must not skip the
                        // cleanup below, or the connection stays stuck in
                        // the working state and the pool slot leaks.
                        LOG_ERROR << "PG result callback threw: " << e.what();
                    }
                    catch (...)
                    {
                        LOG_ERROR
                            << "PG result callback threw an unknown "
                               "exception";
                    }
                    clearDeadlineState();
                    callback_ = nullptr;
                    exceptionCallback_ = nullptr;
                }
            }
        }
    }
    if (isWorking_)
    {
        if (isPreparingStatement_ && callback_)
        {
            doAfterPreparing();
        }
        else if (isDeallocating_)
        {
            isDeallocating_ = false;
            if (pendingDealloc_.empty() || !startNextDeallocate())
            {
                isWorking_ = false;
                isPreparingStatement_ = false;
                if (idleCb_)
                {
                    idleCb_();
                }
            }
        }
        else if (!pendingDealloc_.empty())
        {
            if (!startNextDeallocate())
            {
                pendingDealloc_.clear();
                isWorking_ = false;
                isPreparingStatement_ = false;
                if (idleCb_)
                {
                    idleCb_();
                }
            }
        }
        else
        {
            isWorking_ = false;
            isPreparingStatement_ = false;
            if (idleCb_)
            {
                idleCb_();
            }
        }
    }
    std::shared_ptr<PGnotify> notify;
    while (
        (notify = std::shared_ptr<PGnotify>(PQnotifies(connectionPtr_.get()),
                                            [](PGnotify *p) { PQfreemem(p); })))
    {
        // Plain ORM connections never install a message callback (only
        // PgListener does); an unguarded call would throw
        // std::bad_function_call on LISTEN+NOTIFY traffic.
        if (messageCallback_)
        {
            messageCallback_({notify->relname}, {notify->extra});
        }
    }
}

bool PgConnection::startNextDeallocate()
{
    auto name = std::move(pendingDealloc_.front());
    pendingDealloc_.pop_front();
    auto sql = "DEALLOCATE \"" + name + "\"";
    if (PQsendQueryParams(connectionPtr_.get(),
                          sql.c_str(),
                          0,
                          nullptr,
                          nullptr,
                          nullptr,
                          nullptr,
                          0) == 0)
    {
        LOG_ERROR << "Failed to deallocate prepared statement: "
                  << PQerrorMessage(connectionPtr_.get());
        pendingDealloc_.clear();
        return false;
    }
    isDeallocating_ = true;
    flush();
    return true;
}

void PgConnection::doAfterPreparing()
{
    isPreparingStatement_ = false;
    auto toDeallocate = cachePreparedStatement(sql_, statementName_, false);
    if (!toDeallocate.empty())
    {
        pendingDealloc_.push_back(std::move(toDeallocate));
    }
    if (PQsendQueryPrepared(connectionPtr_.get(),
                            statementName_.c_str(),
                            parametersNumber_,
                            parameters_.data(),
                            lengths_.data(),
                            formats_.data(),
                            0) == 0)
    {
        LOG_ERROR << "send query error: "
                  << PQerrorMessage(connectionPtr_.get());
        if (isWorking_)
        {
            isWorking_ = false;
            handleFatalError();
            callback_ = nullptr;
            if (idleCb_)
            {
                idleCb_();
            }
        }
        return;
    }
    flush();
}

void PgConnection::handleFatalError(PGresult *result)
{
    if (exceptionCallback_)
    {
        std::exception_ptr exceptPtr;
        if (deadlineCancelled_)
        {
            exceptPtr = std::make_exception_ptr(TimeoutError(
                "SQL execution deadline exceeded"));
        }
        else
        {
            exceptPtr = result ? detail::makePgError(result, sql_)
                               : std::make_exception_ptr(Failure(
                                     PQerrorMessage(connectionPtr_.get())));
        }
        exceptionCallback_(exceptPtr);
    }
    clearDeadlineState();

    exceptionCallback_ = nullptr;
}

void PgConnection::batchSql(std::deque<std::shared_ptr<SqlCmd>> &&)
{
    assert(false);
}
