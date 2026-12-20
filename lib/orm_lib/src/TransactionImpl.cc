#include "TransactionImpl.h"
#include "../../lib/src/TaskTimeoutFlag.h"
#include <optional>
#include <string_view>
#include <ultrantor/utils/Logger.h>

using namespace drogon::orm;
using namespace drogon;

TransactionImpl::TransactionImpl(ClientType type,
                                 const DbConnectionPtr &connPtr,
                                 std::function<void(bool)> commitCallback,
                                 std::function<void()> usedUpCallback,
                                 TransactionType transType)
    : connectionPtr_(connPtr),
      usedUpCallback_(std::move(usedUpCallback)),
      loop_(connPtr->loop()),
      commitCallback_(std::move(commitCallback)),
      transactionType_(transType)
{
    type_ = type;
}

TransactionImpl::~TransactionImpl()
{
    LOG_TRACE << "Destruct";
    assert(sqlCmdBuffer_.empty());
    if (commitRequested_ || rollbackRequested_)
    {
        return;
    }
    if (!isCommitedOrRolledback_)
    {
        LOG_WARN << "Transaction destroyed without commit or rollback; "
                    "rolling back";
        auto loop = connectionPtr_->loop();
        loop->queueInLoop([conn = connectionPtr_,
                           ucb = std::move(usedUpCallback_),
                           commitCb = std::move(commitCallback_)]() {
            conn->setIdleCallback([ucb]() {
                if (ucb)
                    ucb();
            });
            conn->execSql(
                "rollback",
                0,
                {},
                {},
                {},
                [commitCb](const Result &) {
                    LOG_TRACE << "Transaction rolled back on destroy";
                    if (commitCb)
                    {
                        commitCb(false);
                    }
                },
                [commitCb](const std::exception_ptr &ePtr) {
                    try
                    {
                        std::rethrow_exception(ePtr);
                    }
                    catch (const DrogonDbException &e)
                    {
                        LOG_ERROR << "Transaction rollback on destroy "
                                     "failed:"
                                  << e.base().what();
                        if (commitCb)
                        {
                            commitCb(false);
                        }
                    }
                });
        });
    }
    else
    {
        if (usedUpCallback_)
        {
            usedUpCallback_();
        }
    }
}

void TransactionImpl::commit()
{
    auto thisPtr = shared_from_this();
    loop_->runInLoop([thisPtr]() {
        if (thisPtr->isCommitedOrRolledback_ || thisPtr->commitRequested_)
            return;
        thisPtr->commitRequested_ = true;
        if (!thisPtr->isWorking_ && thisPtr->sqlCmdBuffer_.empty())
        {
            thisPtr->doCommitExec();
        }
    });
}

void TransactionImpl::doCommitExec()
{
    isCommitedOrRolledback_ = true;
    auto conn = connectionPtr_;
    auto ucb = std::move(usedUpCallback_);
    auto commitCb = std::move(commitCallback_);
    conn->setIdleCallback([ucb]() {
        if (ucb)
            ucb();
    });
    conn->execSql(
        "commit",
        0,
        {},
        {},
        {},
        [commitCb](const Result &) {
            LOG_TRACE << "Transaction committed!";
            if (commitCb)
            {
                commitCb(true);
            }
        },
        [commitCb](const std::exception_ptr &ePtr) {
            try
            {
                std::rethrow_exception(ePtr);
            }
            catch (const DrogonDbException &e)
            {
                LOG_ERROR << "Transaction commit failed:" << e.base().what();
            }
            catch (...)
            {
                LOG_ERROR << "Transaction commit failed with an "
                             "unknown exception";
            }
            if (commitCb)
            {
                commitCb(false);
            }
        });
}

void TransactionImpl::execSqlInLoop(
    std::string_view &&sql,
    size_t paraNum,
    std::vector<const char *> &&parameters,
    std::vector<int> &&length,
    std::vector<int> &&format,
    ResultCallback &&rcb,
    std::function<void(const std::exception_ptr &)> &&exceptCallback,
    Deadline deadline)
{
    loop_->assertInLoopThread();
    if (!isCommitedOrRolledback_)
    {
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
            execSqlInLoopWithTimeout(std::move(sql),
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
        auto thisPtr = shared_from_this();
        if (!isWorking_)
        {
            isWorking_ = true;
            thisPtr_ = thisPtr;
            connectionPtr_->execSqlWithDeadline(
                std::move(sql),
                paraNum,
                std::move(parameters),
                std::move(length),
                std::move(format),
                std::move(rcb),
                [exceptCallback,
                 thisPtr](const std::exception_ptr &ePtr) {
                    thisPtr->rollback();
                    if (exceptCallback)
                        exceptCallback(ePtr);
                },
                deadline);
        }
        else
        {
            const size_t cost = sqlCmdApproxBytes(sql, length);
            if (queuedBytesExceeded(cost))
            {
                exceptCallback(std::make_exception_ptr(Failure(
                    "Too many queries in buffer (queued bytes limit "
                    "exceeded)")));
                return;
            }
            auto cmdPtr = std::make_shared<SqlCmd>();
            cmdPtr->sql_ = std::move(sql);
            cmdPtr->parametersNumber_ = paraNum;
            cmdPtr->parameters_ = std::move(parameters);
            cmdPtr->lengths_ = std::move(length);
            cmdPtr->formats_ = std::move(format);
            cmdPtr->callback_ = std::move(rcb);
            cmdPtr->exceptionCallback_ = std::move(exceptCallback);
            cmdPtr->deadline_ = deadline;
            cmdPtr->thisPtr_ = thisPtr;
            addQueuedBytes(*cmdPtr);
            thisPtr->sqlCmdBuffer_.push_back(std::move(cmdPtr));
        }
    }
    else
    {
        auto exceptPtr = std::make_exception_ptr(
            TransactionRollback("The transaction has been rolled back"));
        exceptCallback(exceptPtr);
    }
}

void TransactionImpl::rollback()
{
    auto thisPtr = shared_from_this();

    loop_->runInLoop([thisPtr]() {
        if (thisPtr->isCommitedOrRolledback_)
            return;
        thisPtr->rollbackRequested_ = true;
        if (thisPtr->isWorking_)
        {
            if (!thisPtr->hasAvailableConnections())
            {
                thisPtr->isCommitedOrRolledback_ = true;
                thisPtr->isWorking_ = false;
                thisPtr->thisPtr_.reset();
                thisPtr->failBufferedCommands(std::make_exception_ptr(
                    TransactionRollback(
                        "The transaction has been rolled back")));
                thisPtr->releaseConnection();
                return;
            }
            auto cmdPtr = std::make_shared<SqlCmd>();
            cmdPtr->sql_ = "rollback";
            cmdPtr->parametersNumber_ = 0;
            cmdPtr->callback_ = [thisPtr](const Result &) {
                LOG_DEBUG << "Transaction roll back!";
                thisPtr->isCommitedOrRolledback_ = true;
            };
            cmdPtr->exceptionCallback_ = [thisPtr](const std::exception_ptr &) {
                thisPtr->isCommitedOrRolledback_ = true;
                LOG_ERROR << "Transaction roll back error";
            };
            cmdPtr->isRollbackCmd_ = true;
            thisPtr->addQueuedBytes(*cmdPtr);
            thisPtr->sqlCmdBuffer_.push_front(std::move(cmdPtr));
            return;
        }
        thisPtr->isWorking_ = true;
        thisPtr->thisPtr_ = thisPtr;
        thisPtr->connectionPtr_->execSql(
            "rollback",
            0,
            {},
            {},
            {},
            [thisPtr](const Result &) {
                LOG_TRACE << "Transaction roll back!";
                thisPtr->isCommitedOrRolledback_ = true;
            },
            [thisPtr](const std::exception_ptr &) {
                LOG_ERROR << "Transaction roll back error";
                thisPtr->isCommitedOrRolledback_ = true;
            });
    });
}

void TransactionImpl::execNewTask()
{
    loop_->assertInLoopThread();
    thisPtr_.reset();
    if (!isWorking_)
        return;
    assert(isWorking_);
    if (!isCommitedOrRolledback_)
    {
        auto thisPtr = shared_from_this();
        if (!sqlCmdBuffer_.empty())
        {
            auto cmd = std::move(sqlCmdBuffer_.front());
            sqlCmdBuffer_.pop_front();
            subQueuedBytes(*cmd);
            if (!cmd->isRollbackCmd_ &&
                drogon::internal::deadlineExpired(cmd->deadline_))
            {
                thisPtr->rollback();
                if (cmd->exceptionCallback_)
                {
                    cmd->exceptionCallback_(std::make_exception_ptr(
                        TimeoutError("SQL execution deadline exceeded while "
                                     "waiting in transaction queue")));
                }
                return;
            }
            auto conn = connectionPtr_;
            conn->execSqlWithDeadline(
                std::move(cmd->sql_),
                cmd->parametersNumber_,
                std::move(cmd->parameters_),
                std::move(cmd->lengths_),
                std::move(cmd->formats_),
                [callback = std::move(cmd->callback_), cmd, thisPtr](
                    const Result &r) {
                    if (cmd->isRollbackCmd_)
                    {
                        thisPtr->isCommitedOrRolledback_ = true;
                    }
                    if (callback)
                        callback(r);
                },
                [cmd, thisPtr](const std::exception_ptr &ePtr) {
                    if (!cmd->isRollbackCmd_)
                        thisPtr->rollback();
                    else
                    {
                        thisPtr->isCommitedOrRolledback_ = true;
                    }
                    if (cmd->exceptionCallback_)
                        cmd->exceptionCallback_(ePtr);
                },
                cmd->deadline_);
            return;
        }
        isWorking_ = false;
        if (commitRequested_)
        {
            doCommitExec();
        }
    }
    else
    {
        isWorking_ = false;
        failBufferedCommands(std::make_exception_ptr(
            TransactionRollback("The transaction has been rolled back")));
        releaseConnection();
    }
}

void TransactionImpl::releaseConnection()
{
    if (usedUpCallback_)
    {
        usedUpCallback_();
        usedUpCallback_ = std::function<void()>();
    }
}

void TransactionImpl::failBufferedCommands(const std::exception_ptr &ePtr)
{
    std::deque<SqlCmdPtr> pendingCmds;
    pendingCmds.swap(sqlCmdBuffer_);
    queuedCmdBytes_ = 0;
    for (auto &cmd : pendingCmds)
    {
        cmd->thisPtr_.reset();
        if (cmd->exceptionCallback_)
        {
            cmd->exceptionCallback_(ePtr);
        }
    }
}

const char *TransactionImpl::beginSql() const noexcept
{
    if (type_ != ClientType::Sqlite3)
        return "begin";

    switch (transactionType_)
    {
        case TransactionType::Immediate:
            return "begin immediate";
        case TransactionType::Exclusive:
            return "begin exclusive";
        default:
            return "begin";
    }
}

void TransactionImpl::doBegin()
{
    loop_->queueInLoop([thisPtr = shared_from_this()]() {
        std::weak_ptr<TransactionImpl> weakPtr = thisPtr;
        thisPtr->connectionPtr_->setIdleCallback([weakPtr]() {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
                return;
            thisPtr->execNewTask();
        });
        assert(!thisPtr->isWorking_);
        assert(!thisPtr->isCommitedOrRolledback_);
        thisPtr->isWorking_ = true;
        thisPtr->thisPtr_ = thisPtr;
        thisPtr->connectionPtr_->execSql(
            thisPtr->beginSql(),
            0,
            {},
            {},
            {},
            [](const Result &) { LOG_TRACE << "Transaction begin!"; },
            [thisPtr](const std::exception_ptr &ePtr) {
                try
                {
                    std::rethrow_exception(ePtr);
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR << "Error occurred in transaction begin:"
                              << e.what();
                }
                thisPtr->isCommitedOrRolledback_ = true;
                thisPtr->isWorking_ = false;
                thisPtr->thisPtr_.reset();
                thisPtr->failBufferedCommands(std::make_exception_ptr(
                    TransactionRollback("Transaction begin failed, cannot "
                                        "execute queued SQL")));
                thisPtr->releaseConnection();
            });
    });
}

void TransactionImpl::execSqlInLoopWithTimeout(
    std::string_view &&sql,
    size_t paraNum,
    std::vector<const char *> &&parameters,
    std::vector<int> &&length,
    std::vector<int> &&format,
    ResultCallback &&rcb,
    std::function<void(const std::exception_ptr &)> &&ecb,
    std::chrono::duration<double> timeoutDuration,
    Deadline deadline)
{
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
    if (isWorking_ && queuedBytesExceeded(sqlCmdApproxBytes(sql, length)))
    {
        ecb(std::make_exception_ptr(Failure(
            "Too many queries in buffer (queued bytes limit exceeded)")));
        return;
    }
    auto thisPtr = shared_from_this();
    std::weak_ptr<TransactionImpl> weakPtr = thisPtr;
    auto commandPtr = std::make_shared<std::weak_ptr<SqlCmd>>();
    auto ecpPtr =
        std::make_shared<std::function<void(const std::exception_ptr &)>>(
            std::move(ecb));
    auto timeoutFlagPtr = std::make_shared<drogon::TaskTimeoutFlag>(
        loop_,
        timeoutDuration,
        [commandPtr, weakPtr, ecpPtr]() {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
                return;
            auto cmdPtr = (*commandPtr).lock();
            if (cmdPtr)
            {
                for (auto iter = thisPtr->sqlCmdBuffer_.begin();
                     iter != thisPtr->sqlCmdBuffer_.end();
                     ++iter)
                {
                    if (cmdPtr == *iter)
                    {
                        thisPtr->subQueuedBytes(**iter);
                        thisPtr->sqlCmdBuffer_.erase(iter);
                        break;
                    }
                }
            }
            thisPtr->rollback();
            if (*ecpPtr)
            {
                (*ecpPtr)(std::make_exception_ptr(
                    TimeoutError("SQL execution timeout")));
            }
        });
    auto resultCallback = [rcb = std::move(rcb),
                           timeoutFlagPtr](const drogon::orm::Result &result) {
        if (timeoutFlagPtr->done())
            return;
        rcb(result);
    };
    if (!isWorking_)
    {
        isWorking_ = true;
        thisPtr_ = thisPtr;
        connectionPtr_->execSqlWithDeadline(
            std::move(sql),
            paraNum,
            std::move(parameters),
            std::move(length),
            std::move(format),
            std::move(resultCallback),
            [ecpPtr, timeoutFlagPtr, thisPtr](const std::exception_ptr &ePtr) {
                thisPtr->rollback();
                if (timeoutFlagPtr->done())
                    return;
                if (*ecpPtr)
                {
                    (*ecpPtr)(ePtr);
                }
            },
            deadline);
    }
    else
    {
        auto cmdPtr = std::make_shared<SqlCmd>();
        cmdPtr->sql_ = std::move(sql);
        cmdPtr->parametersNumber_ = paraNum;
        cmdPtr->parameters_ = std::move(parameters);
        cmdPtr->lengths_ = std::move(length);
        cmdPtr->formats_ = std::move(format);
        cmdPtr->callback_ = std::move(resultCallback);
        cmdPtr->exceptionCallback_ =
            [ecpPtr, timeoutFlagPtr](const std::exception_ptr &ePtr) {
                if (timeoutFlagPtr->done())
                    return;
                if (*ecpPtr)
                {
                    (*ecpPtr)(ePtr);
                }
            };

        cmdPtr->deadline_ = deadline;
        cmdPtr->thisPtr_ = thisPtr;
        thisPtr->addQueuedBytes(*cmdPtr);
        thisPtr->sqlCmdBuffer_.push_back(cmdPtr);
        *commandPtr = cmdPtr;
    }
    timeoutFlagPtr->runTimer();
}
