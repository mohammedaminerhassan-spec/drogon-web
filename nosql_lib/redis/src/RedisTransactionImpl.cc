#include "RedisTransactionImpl.h"
#include "../../lib/src/TaskTimeoutFlag.h"
#include <optional>
using namespace drogon::nosql;

namespace
{
bool commandEqualsIgnoreCase(const std::string &command, const char *expected)
{
    size_t size = command.size();
    size_t expectedSize = 0;
    while (expected[expectedSize] != '\0')
    {
        ++expectedSize;
    }
    if (size != expectedSize)
    {
        return false;
    }
    for (size_t i = 0; i < size; ++i)
    {
        char c = command[i];
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
        char e = expected[i];
        if (e >= 'A' && e <= 'Z')
        {
            e = static_cast<char>(e - 'A' + 'a');
        }
        if (c != e)
        {
            return false;
        }
    }
    return true;
}

bool isTransactionEndCommand(const std::string &command)
{
    return commandEqualsIgnoreCase(command, "EXEC") ||
           commandEqualsIgnoreCase(command, "MULTI") ||
           commandEqualsIgnoreCase(command, "DISCARD");
}
}

RedisTransactionImpl::RedisTransactionImpl(RedisConnectionPtr connPtr) noexcept
    : connPtr_(std::move(connPtr))
{
}

void RedisTransactionImpl::handleCommandError(
    bool isTransactionEndCommandFlag,
    const RedisException &err)
{
    LOG_ERROR << err.what();
    if (err.code() == RedisErrorCode::kRedisError &&
        !isTransactionEndCommandFlag)
    {
        if (!isExecutedOrCancelled_.exchange(true))
        {
            sendDiscard();
        }
        return;
    }
    isExecutedOrCancelled_.store(true);
    if (connPtr_)
    {
        connPtr_->setInTransaction(false);
    }
}

void RedisTransactionImpl::sendDiscard()
{
    if (!connPtr_)
    {
        return;
    }
    connPtr_->sendCommand(
        [connPtr = connPtr_](const RedisResult &) {
            connPtr->setInTransaction(false);
        },
        [connPtr = connPtr_](const RedisException &) {
            connPtr->setInTransaction(false);
        },
        "DISCARD");
}

void RedisTransactionImpl::execute(RedisResultCallback &&resultCallback,
                                   RedisExceptionCallback &&exceptionCallback)
{
    execCommandAsync(
        [thisPtr = shared_from_this(),
         resultCallback =
             std::move(resultCallback)](const RedisResult &result) {
            thisPtr->isExecutedOrCancelled_.store(true);
            if (thisPtr->connPtr_)
            {
                thisPtr->connPtr_->setInTransaction(false);
            }
            if (resultCallback)
            {
                resultCallback(result);
            }
        },
        std::move(exceptionCallback),
        "EXEC");
}

void RedisTransactionImpl::execCommandAsync(
    RedisResultCallback &&resultCallback,
    RedisExceptionCallback &&exceptionCallback,
    std::string command,
    ...) noexcept
{
    if (isExecutedOrCancelled_.load())
    {
        if (exceptionCallback)
        {
            exceptionCallback(
                RedisException(RedisErrorCode::kTransactionCancelled,
                               "Transaction was cancelled"));
        }
        return;
    }
    auto deadline = drogon::internal::currentQueryDeadline();
    if (drogon::internal::deadlineExpired(deadline))
    {
        if (exceptionCallback)
        {
            exceptionCallback(RedisException(
                RedisErrorCode::kTimeout,
                "Command deadline exceeded before dispatch"));
        }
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
    if (!effectiveTimeout)
    {
        const bool isEndCommand = isTransactionEndCommand(command);
        va_list args;
        va_start(args, command);
        connPtr_->sendvCommand(
            command,
            std::move(resultCallback),
            [thisPtr = shared_from_this(),
             isEndCommand,
             exceptionCallback =
                 std::move(exceptionCallback)](const RedisException &err) {
                thisPtr->handleCommandError(isEndCommand, err);
                if (exceptionCallback)
                {
                    exceptionCallback(err);
                }
            },
            args);
        va_end(args);
    }
    else
    {
        auto expCbPtr = std::make_shared<RedisExceptionCallback>(
            std::move(exceptionCallback));
        auto timeoutFlagPtr = std::make_shared<TaskTimeoutFlag>(
            connPtr_->getLoop(),
            *effectiveTimeout,
            [expCbPtr]() {
                if (*expCbPtr)
                {
                    (*expCbPtr)(RedisException(RedisErrorCode::kTimeout,
                                               "Command execution timeout"));
                }
            });
        const bool isEndCommand = isTransactionEndCommand(command);
        va_list args;
        va_start(args, command);
        connPtr_->sendvCommand(
            command,
            [resultCallback = std::move(resultCallback),
             timeoutFlagPtr](const RedisResult &result) {
                if (timeoutFlagPtr->done())
                {
                    return;
                }
                if (resultCallback)
                {
                    resultCallback(result);
                }
            },
            [thisPtr = shared_from_this(),
             isEndCommand,
             expCbPtr,
             timeoutFlagPtr](const RedisException &err) {
                if (timeoutFlagPtr->done())
                {
                    return;
                }
                thisPtr->handleCommandError(isEndCommand, err);
                if (*expCbPtr)
                    (*expCbPtr)(err);
            },
            args);
        va_end(args);
        timeoutFlagPtr->runTimer();
    }
}

void RedisTransactionImpl::doBegin()
{
    assert(!isExecutedOrCancelled_.load());
    execCommandAsync([](const RedisResult & ) {},
                     [](const RedisException & ) {},
                     "MULTI");
}

RedisTransactionImpl::~RedisTransactionImpl()
{
    if (!isExecutedOrCancelled_.load())
    {
        LOG_WARN << "The transaction is not executed before being destroyed";
        sendDiscard();
    }
    LOG_TRACE << "transaction is destroyed";
}
