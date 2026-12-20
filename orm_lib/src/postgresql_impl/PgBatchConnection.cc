#include "PgConnection.h"
#include "PostgreSQLResultImpl.h"
#include <drogon/orm/Exception.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <exception>
#include <memory>
#include <optional>
#include <algorithm>
#include <stdio.h>

using namespace drogon::orm;

namespace drogon
{
namespace orm
{
static const unsigned int maxBatchCount = 256;

Result makeResult(std::shared_ptr<PGresult> &&r = nullptr)
{
    return Result(std::make_shared<PostgreSQLResultImpl>(std::move(r)));
}

bool isSqlWordChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

void invokeExceptionCallbackSafely(const ExceptPtrCallback &cb,
                                   const std::exception_ptr &err)
{
    if (!cb)
    {
        return;
    }
    try
    {
        cb(err);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "PG exception callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "PG exception callback threw an unknown exception";
    }
}

void invokeResultCallbackSafely(const QueryCallback &cb, const Result &r)
{
    if (!cb)
    {
        return;
    }
    try
    {
        cb(r);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "PG result callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "PG result callback threw an unknown exception";
    }
}

bool checkSql(const std::string_view &sql_)
{
    if (sql_.length() > 1024)
        return true;
    static const char *const keywords[] = {"update",
                                           "insert",
                                           "into",
                                           "delete",
                                           "drop",
                                           "truncate",
                                           "lock",
                                           "create",
                                           "call",
                                           "alter",
                                           "copy",
                                           "merge",
                                           "do",
                                           "refresh"};
    for (const char *keyword : keywords)
    {
        const size_t len = std::char_traits<char>::length(keyword);
        if (len > sql_.size())
        {
            continue;
        }
        for (size_t i = 0; i + len <= sql_.size(); ++i)
        {
            size_t j = 0;
            while (j < len &&
                   tolower(static_cast<unsigned char>(sql_[i + j])) ==
                       keyword[j])
            {
                ++j;
            }
            if (j != len)
            {
                continue;
            }
            const bool boundaryBefore =
                i == 0 || !isSqlWordChar(sql_[i - 1]);
            const bool boundaryAfter =
                i + len == sql_.size() || !isSqlWordChar(sql_[i + len]);
            if (boundaryBefore && boundaryAfter)
            {
                return true;
            }
        }
    }
    return false;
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
                           bool autoBatch)
    : DbConnection(loop),
      connectionPtr_(
          std::shared_ptr<PGconn>(PQconnectStart(connInfo.c_str()),
                                  [](PGconn *conn) { PQfinish(conn); })),
      channel_(loop, PQsocket(connectionPtr_.get())),
      autoBatch_(autoBatch)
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
                sendBatchedSql();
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
    if (!batchCommandsForWaitingResults_.empty() ||
        !batchSqlCommands_.empty())
    {
        isWorking_ = false;
        handleFatalError(true);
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
        if (!thisPtr->batchCommandsForWaitingResults_.empty() ||
            !thisPtr->batchSqlCommands_.empty() || thisPtr->isWorking_)
        {
            // Fail every pending command instead of silently dropping its
            // callbacks; a blocked execSqlSync caller would hang forever.
            thisPtr->isWorking_ = false;
            thisPtr->handleFatalError(true);
        }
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
                if (!PQenterPipelineMode(connectionPtr_.get()))
                {
                    handleClosed();
                    return;
                }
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
    if (status_ != ConnectStatus::Ok)
    {
        LOG_ERROR << "Connection is not ready";
        auto exceptPtr =
            std::make_exception_ptr(drogon::orm::BrokenConnection());
        exceptCallback(exceptPtr);
        return;
    }
    const size_t cost = sqlCmdApproxBytes(sql, length);
    if (batchQueuedBytesExceeded(cost))
    {
        exceptCallback(std::make_exception_ptr(Failure(
            "Too many queries in buffer (queued bytes limit exceeded)")));
        if (batchSqlCommands_.empty() &&
            batchCommandsForWaitingResults_.empty() && !isWorking_)
        {
            if (idleCb_)
            {
                idleCb_();
            }
        }
        return;
    }
    isWorking_ = true;
    auto cmd = std::make_shared<SqlCmd>(std::move(sql),
                                        paraNum,
                                        std::move(parameters),
                                        std::move(length),
                                        std::move(format),
                                        std::move(rcb),
                                        std::move(exceptCallback));
    cmd->deadline_ = deadline;
    addBatchQueuedBytes(*cmd);
    batchSqlCommands_.emplace_back(std::move(cmd));
    noteBatchDeadline(batchSqlCommands_.back());
    refreshBatchDeadlineTimer();
    if (batchSqlCommands_.size() == 1 && !channel_.isWriting())
    {
        loop_->queueInLoop(
            [thisPtr = shared_from_this()]() { thisPtr->sendBatchedSql(); });
    }
}

int PgConnection::sendBatchEnd()
{
    if (!PQpipelineSync(connectionPtr_.get()))
    {
        isWorking_ = false;
        handleFatalError(true);
        handleClosed();
        return 0;
    }
    return 1;
}

void PgConnection::noteBatchDeadline(const std::shared_ptr<SqlCmd> &cmd)
{
    if (!cmd || cmd->isMaintenance_ || cmd->deadline_.isNone())
    {
        return;
    }
    batchDeadlineHeap_.push(BatchDeadlineEntry{
        cmd->deadline_.timePoint(), ++batchDeadlineSeq_, cmd});
}

void PgConnection::refreshBatchDeadlineTimer()
{
    loop_->assertInLoopThread();
    if (deadlineCancelled_ || !connectionPtr_)
    {
        return;
    }
    while (!batchDeadlineHeap_.empty())
    {
        auto locked = batchDeadlineHeap_.top().cmd.lock();
        if (locked && !locked->completed_ && !locked->isMaintenance_)
        {
            break;
        }
        batchDeadlineHeap_.pop();
    }
    if (batchDeadlineHeap_.empty())
    {
        armedBatchDeadline_.reset();
        return;
    }
    const auto earliest = batchDeadlineHeap_.top().when;
    if (armedBatchDeadline_ && *armedBatchDeadline_ == earliest)
    {
        return;
    }
    armedBatchDeadline_ = earliest;
    const auto generation = ++deadlineGeneration_;
    std::weak_ptr<PgConnection> weakThis = weak_from_this();
    auto delay = std::chrono::duration_cast<std::chrono::duration<double>>(
        earliest - std::chrono::steady_clock::now());
    if (delay.count() < 0)
    {
        delay = std::chrono::duration<double>(0);
    }
    loop_->runAfter(delay.count(), [weakThis, generation]() {
        auto thisPtr = weakThis.lock();
        if (!thisPtr ||
            thisPtr->deadlineGeneration_ != generation ||
            thisPtr->deadlineCancelled_ || !thisPtr->connectionPtr_)
        {
            return;
        }
        thisPtr->onBatchDeadlineFired();
    });
}

void PgConnection::onBatchDeadlineFired()
{
    loop_->assertInLoopThread();
    armedBatchDeadline_.reset();
    const auto now = std::chrono::steady_clock::now();
    bool cancelExecuting = false;
    while (!batchDeadlineHeap_.empty() &&
           batchDeadlineHeap_.top().when <= now)
    {
        auto entry = batchDeadlineHeap_.top();
        batchDeadlineHeap_.pop();
        auto cmd = entry.cmd.lock();
        if (!cmd || cmd->completed_ || cmd->isMaintenance_)
        {
            continue;
        }
        auto queuedIt = std::find(batchSqlCommands_.begin(),
                                  batchSqlCommands_.end(), cmd);
        if (queuedIt != batchSqlCommands_.end())
        {
            batchSqlCommands_.erase(queuedIt);
            subBatchQueuedBytes(*cmd);
            cmd->completed_ = true;
            if (cmd->exceptionCallback_)
            {
                cmd->exceptionCallback_(std::make_exception_ptr(TimeoutError(
                    "SQL execution deadline exceeded while waiting in "
                    "pipeline queue")));
            }
            continue;
        }
        cancelExecuting = true;
    }
    // NOTE: PQcancel aborts the entire pipeline, not just the expired
    // statement: sibling queries batched in the same pipeline fail with an
    // abort error instead of completing. This is inherent to libpq pipeline
    // mode; the collateral is reported as a generic Failure while the
    // expired head command gets a TimeoutError.
    if (cancelExecuting && connectionPtr_ &&
        !batchCommandsForWaitingResults_.empty())
    {
        if (auto *cancel = PQgetCancel(connectionPtr_.get()))
        {
            char errorBuffer[256] = {};
            PQcancel(cancel, errorBuffer, sizeof(errorBuffer));
            PQfreeCancel(cancel);
            deadlineCancelled_ = true;
        }
    }
    refreshBatchDeadlineTimer();
}

void PgConnection::sendBatchedSql()
{
    if (isWorking_)
    {
        if (sendBatchEnd_)
        {
            sendBatchEnd_ = false;
            if (!sendBatchEnd())
            {
                return;
            }
        }
        if (batchSqlCommands_.empty())
        {
            flush();
            return;
        }
    }
    isWorking_ = true;
    while (!batchSqlCommands_.empty())
    {
        auto &cmd = batchSqlCommands_.front();
        if (drogon::internal::deadlineExpired(cmd->deadline_))
        {
            auto expiredCmd = cmd;
            batchSqlCommands_.pop_front();
            subBatchQueuedBytes(*expiredCmd);
            expiredCmd->completed_ = true;
            if (expiredCmd->exceptionCallback_)
            {
                expiredCmd->exceptionCallback_(std::make_exception_ptr(
                    TimeoutError("SQL execution deadline exceeded before "
                                 "dispatch")));
            }
            refreshBatchDeadlineTimer();
            continue;
        }
        if (cmd->isMaintenance_)
        {
            if (PQsendQueryParams(connectionPtr_.get(),
                                  cmd->sql_.data(),
                                  0,
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  0) == 0)
            {
                LOG_ERROR << "Failed to send maintenance command: "
                          << PQerrorMessage(connectionPtr_.get());
                isWorking_ = false;
                handleFatalError(true);
                handleClosed();
                return;
            }
            batchCommandsForWaitingResults_.push_back(std::move(cmd));
            batchSqlCommands_.pop_front();
            sendBatchEnd_ = true;
            if (flush())
            {
                return;
            }
            sendBatchEnd_ = false;
            if (!sendBatchEnd())
            {
                return;
            }
            continue;
        }
        std::string statName;
        if (cmd->preparingStatement_.empty())
        {
            auto iter = preparedStatementsMap_.find(cmd->sql_);
            if (iter == preparedStatementsMap_.end())
            {
                statName = newStmtName();
                if (PQsendPrepare(connectionPtr_.get(),
                                  statName.c_str(),
                                  cmd->sql_.data(),
                                  cmd->parametersNumber_,
                                  NULL) == 0)
                {
                    LOG_ERROR << "send query error: "
                              << PQerrorMessage(connectionPtr_.get());

                    isWorking_ = false;
                    handleFatalError(true);
                    handleClosed();
                    return;
                }
                cmd->preparingStatement_ = statName;
                if (autoBatch_)
                {
                    cmd->isChanging_ = checkSql(cmd->sql_);
                }
                if (flush())
                {
                    return;
                }
            }
            else
            {
                touchPreparedStatement(iter->second);
                statName = iter->second.name;
                if (autoBatch_)
                {
                    cmd->isChanging_ = iter->second.isChanging;
                }
            }
        }
        else
        {
            statName = cmd->preparingStatement_;
        }
        if (autoBatch_)
        {
            if (batchSqlCommands_.size() == 1 || cmd->sql_.length() > 1024 ||
                batchCount_ > maxBatchCount)
            {
                sendBatchEnd_ = true;
                batchCount_ = 0;
            }
            else if (cmd->isChanging_)
            {
                sendBatchEnd_ = true;
                batchCount_ = 0;
            }
            ++batchCount_;
        }
        if (PQsendQueryPrepared(connectionPtr_.get(),
                                statName.c_str(),
                                cmd->parametersNumber_,
                                cmd->parameters_.data(),
                                cmd->lengths_.data(),
                                cmd->formats_.data(),
                                0) == 0)
        {
            isWorking_ = false;
            handleFatalError(true);
            handleClosed();
            return;
        }

        batchCommandsForWaitingResults_.push_back(std::move(cmd));
        batchSqlCommands_.pop_front();
        if (!autoBatch_)
        {
            if (!sendBatchEnd())
            {
                return;
            }
        }
        else
        {
            if (flush())
            {
                return;
            }
        }
        if (autoBatch_ && sendBatchEnd_)
        {
            sendBatchEnd_ = false;
            if (!sendBatchEnd())
            {
                return;
            }
            if (flush())
            {
                return;
            }
        }
        else
        {
            if (flush())
            {
                return;
            }
        }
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
            handleFatalError(true);
        }
        handleClosed();
        return;
    }
    if (PQisBusy(connectionPtr_.get()))
    {
        return;
    }
    while (!PQisBusy(connectionPtr_.get()))
    {
        std::shared_ptr<PGnotify> notify;
        while (
            (notify =
                 std::shared_ptr<PGnotify>(PQnotifies(connectionPtr_.get()),
                                           [](PGnotify *p) { PQfreemem(p); })))
        {
            if (messageCallback_)
            {
                messageCallback_({notify->relname}, {notify->extra});
            }
        }
        res = std::shared_ptr<PGresult>(PQgetResult(connectionPtr_.get()),
                                        [](PGresult *p) { PQclear(p); });
        if (!res)
        {
            if (!PQsendFlushRequest(connectionPtr_.get()))
            {
                LOG_ERROR << "Failed to PQsendFlushRequest:"
                          << PQerrorMessage(connectionPtr_.get());
                return;
            }
            res = std::shared_ptr<PGresult>(PQgetResult(connectionPtr_.get()),
                                            [](PGresult *p) { PQclear(p); });
            if (!res)
            {
                return;
            }
        }
        auto type = PQresultStatus(res.get());
        if (type != PGRES_PIPELINE_SYNC &&
            !batchCommandsForWaitingResults_.empty() &&
            batchCommandsForWaitingResults_.front()->isMaintenance_)
        {
            if (type == PGRES_BAD_RESPONSE || type == PGRES_FATAL_ERROR ||
                type == PGRES_PIPELINE_ABORTED)
            {
                LOG_WARN << "Failed to deallocate prepared statement: "
                         << PQresultErrorMessage(res.get());
            }
            subBatchQueuedBytes(
                *batchCommandsForWaitingResults_.front());
            batchCommandsForWaitingResults_.front()->completed_ = true;
            batchCommandsForWaitingResults_.pop_front();
            continue;
        }
        if (type == PGRES_BAD_RESPONSE || type == PGRES_FATAL_ERROR ||
            type == PGRES_PIPELINE_ABORTED)
        {
            handleFatalError(false,
                             type == PGRES_PIPELINE_ABORTED,
                             type == PGRES_PIPELINE_ABORTED ? nullptr
                                                            : res.get());
            continue;
        }
        if (type == PGRES_PIPELINE_SYNC)
        {
            if (batchCommandsForWaitingResults_.empty() &&
                batchSqlCommands_.empty())
            {
                isWorking_ = false;
                batchQueuedBytes_ = 0;
                clearDeadlineState();
                if (idleCb_)
                {
                    idleCb_();
                }
                return;
            }
            continue;
        }
        if (!batchCommandsForWaitingResults_.empty())
        {
            auto &cmd = batchCommandsForWaitingResults_.front();
            if (!cmd->preparingStatement_.empty())
            {
                auto toDeallocate =
                    cachePreparedStatement(cmd->sql_,
                                           std::move(cmd->preparingStatement_),
                                           cmd->isChanging_);
                cmd->preparingStatement_.clear();
                if (!toDeallocate.empty())
                {
                    sendMaintenanceDeallocate(toDeallocate);
                }
                continue;
            }
            auto r = makeResult(std::move(res));
            subBatchQueuedBytes(*cmd);
            cmd->completed_ = true;
            if (deadlineCancelled_)
            {
                clearDeadlineState();
            }
            invokeResultCallbackSafely(cmd->callback_, r);
            batchCommandsForWaitingResults_.pop_front();
            refreshBatchDeadlineTimer();
            continue;
        }
        if (batchSqlCommands_.empty())
        {
            // Unexpected result with no command waiting (protocol anomaly);
            // ignore it rather than dereferencing an empty deque.
            continue;
        }
        auto &cmd = batchSqlCommands_.front();
        if (!cmd->preparingStatement_.empty())
        {
            auto toDeallocate =
                cachePreparedStatement(cmd->sql_,
                                       std::move(cmd->preparingStatement_),
                                       cmd->isChanging_);
            cmd->preparingStatement_.clear();
            if (!toDeallocate.empty())
            {
                sendMaintenanceDeallocate(toDeallocate);
            }
            continue;
        }
    }
}

void PgConnection::doAfterPreparing()
{
}

void PgConnection::sendMaintenanceDeallocate(const std::string &name)
{
    auto cmd = std::make_shared<SqlCmd>(std::string_view{},
                                        0,
                                        std::vector<const char *>{},
                                        std::vector<int>{},
                                        std::vector<int>{},
                                        QueryCallback{},
                                        ExceptPtrCallback{});
    cmd->maintenanceSql_ = "DEALLOCATE \"" + name + "\"";
    cmd->sql_ = cmd->maintenanceSql_;
    cmd->isMaintenance_ = true;
    addBatchQueuedBytes(*cmd);
    batchSqlCommands_.push_back(std::move(cmd));
    if (batchSqlCommands_.size() == 1 && !channel_.isWriting())
    {
        loop_->queueInLoop(
            [thisPtr = shared_from_this()]() { thisPtr->sendBatchedSql(); });
    }
}

void PgConnection::handleFatalError(bool clearAll,
                                    bool isAbortPipeline,
                                    PGresult *result)
{
    std::string errmsg =
        isAbortPipeline
            ? "Command didn't run because of an abort earlier in a pipeline"
            : PQerrorMessage(connectionPtr_.get());
    LOG_ERROR << errmsg;
    auto exceptPtr = std::make_exception_ptr(Failure(errmsg));
    if (clearAll)
    {
        for (auto &cmd : batchCommandsForWaitingResults_)
        {
            cmd->completed_ = true;
            invokeExceptionCallbackSafely(cmd->exceptionCallback_, exceptPtr);
        }
        for (auto &cmd : batchSqlCommands_)
        {
            cmd->completed_ = true;
            invokeExceptionCallbackSafely(cmd->exceptionCallback_, exceptPtr);
        }
        batchCommandsForWaitingResults_.clear();
        batchSqlCommands_.clear();
        batchQueuedBytes_ = 0;
        clearDeadlineState();
    }
    else
    {
        if (!batchCommandsForWaitingResults_.empty())
        {
            auto &cmd = batchCommandsForWaitingResults_.front();
            if (cmd->exceptionCallback_)
            {
                auto commandError =
                    (deadlineCancelled_ && result != nullptr &&
                     detail::pgResultIsQueryCanceled(result))
                        ? std::make_exception_ptr(TimeoutError(
                              "SQL execution deadline exceeded"))
                        : (result && !isAbortPipeline
                               ? detail::makePgError(result, cmd->sql_)
                               : exceptPtr);
                invokeExceptionCallbackSafely(cmd->exceptionCallback_,
                                              commandError);
            }
            if (result && !isAbortPipeline && cmd->preparingStatement_.empty() &&
                detail::pgResultIsMissingPreparedStatement(result))
            {
                evictPreparedStatement(cmd->sql_);
            }
            subBatchQueuedBytes(*cmd);
            cmd->completed_ = true;
            batchCommandsForWaitingResults_.pop_front();
            if (deadlineCancelled_)
            {
                clearDeadlineState();
            }
            refreshBatchDeadlineTimer();
        }
        else if (!batchSqlCommands_.empty() &&
                 !batchSqlCommands_.front()->preparingStatement_.empty())
        {
            if (batchSqlCommands_.front()->exceptionCallback_)
            {
                auto command = batchSqlCommands_.front();
                auto commandError =
                    (deadlineCancelled_ && result != nullptr &&
                     detail::pgResultIsQueryCanceled(result))
                        ? std::make_exception_ptr(TimeoutError(
                              "SQL execution deadline exceeded"))
                        : (result && !isAbortPipeline
                               ? detail::makePgError(result, command->sql_)
                               : exceptPtr);
                invokeExceptionCallbackSafely(command->exceptionCallback_,
                                              commandError);
            }
            subBatchQueuedBytes(*batchSqlCommands_.front());
            batchSqlCommands_.front()->completed_ = true;
            batchSqlCommands_.pop_front();
            if (deadlineCancelled_)
            {
                clearDeadlineState();
            }
            refreshBatchDeadlineTimer();
        }
        else
        {
        }
    }
}

void PgConnection::batchSql(std::deque<std::shared_ptr<SqlCmd>> &&sqlCommands)
{
    loop_->assertInLoopThread();
    batchSqlCommands_ = std::move(sqlCommands);
    batchQueuedBytes_ = 0;
    for (const auto &cmd : batchCommandsForWaitingResults_)
    {
        if (cmd)
        {
            addBatchQueuedBytes(*cmd);
            noteBatchDeadline(cmd);
        }
    }
    for (const auto &cmd : batchSqlCommands_)
    {
        if (cmd)
        {
            addBatchQueuedBytes(*cmd);
            noteBatchDeadline(cmd);
        }
    }
    refreshBatchDeadlineTimer();
    sendBatchedSql();
}
