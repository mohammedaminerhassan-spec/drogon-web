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
            // Propagate a failed initial MULTI (recorded by doBegin)
            // instead of only the generic cancellation.
            std::optional<RedisException> beginError;
            {
                std::lock_guard<std::mutex> lock(beginErrorMutex_);
                beginError = beginError_;
            }
            if (beginError)
            {
                exceptionCallback(*beginError);
            }
            else
            {
                exceptionCallback(
                    RedisException(RedisErrorCode::kTransactionCancelled,
                                   "Transaction was cancelled"));
            }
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

void RedisTransactionImpl::execCommandsBatch(
    const std::vector<std::vector<std::string>> &commands,
    RedisBatchResultCallback &&resultCallback,
    RedisBatchExceptionCallback &&exceptionCallback)
{
    if (commands.empty())
    {
        return;
    }
    auto failAll = [&exceptionCallback, &commands](
                       const RedisException &error) {
        if (exceptionCallback)
        {
            for (size_t i = 0; i < commands.size(); ++i)
            {
                exceptionCallback(i, error);
            }
        }
    };
    if (isExecutedOrCancelled_.load())
    {
        failAll(RedisException(RedisErrorCode::kTransactionCancelled,
                               "Transaction was cancelled"));
        return;
    }
    if (drogon::internal::deadlineExpired(
            drogon::internal::currentQueryDeadline()))
    {
        failAll(RedisException(
            RedisErrorCode::kTimeout,
            "Command deadline exceeded before dispatch"));
        return;
    }
    struct SeqState
    {
        std::vector<std::vector<std::string>> commands;
        RedisBatchResultCallback resultCallback;
        RedisBatchExceptionCallback exceptionCallback;
        std::function<void(size_t)> step;
    };
    auto state = std::make_shared<SeqState>();
    state->commands = commands;
    state->resultCallback = std::move(resultCallback);
    state->exceptionCallback = std::move(exceptionCallback);
    auto selfPtr = shared_from_this();
    auto failFrom = [state](size_t index, const RedisException &error) {
        state->step = nullptr;
        if (state->exceptionCallback)
        {
            for (size_t j = index; j < state->commands.size(); ++j)
            {
                state->exceptionCallback(j, error);
            }
        }
    };
    state->step = [this, selfPtr, state, failFrom](size_t index) mutable {
        if (index >= state->commands.size())
        {
            state->step = nullptr;
            return;
        }
        if (drogon::internal::deadlineExpired(
                drogon::internal::currentQueryDeadline()))
        {
            failFrom(index,
                     RedisException(
                         RedisErrorCode::kTimeout,
                         "Command deadline exceeded before dispatch"));
            return;
        }
        std::string formatted;
        try
        {
            if (state->commands[index].empty())
            {
                throw RedisException(RedisErrorCode::kInternalError,
                                     "empty redis batch command");
            }
            formatted =
                RedisConnection::formatArgvCommand(state->commands[index]);
        }
        catch (const RedisException &e)
        {
            failFrom(index, e);
            return;
        }
        catch (...)
        {
            failFrom(index,
                     RedisException(RedisErrorCode::kInternalError,
                                    "failed to format redis batch command"));
            return;
        }
        const bool isEndCommand = isTransactionEndCommand(
            state->commands[index].front());
        connPtr_->sendFormattedCommand(
            std::move(formatted),
            [state, index](const RedisResult &result) {
                if (state->resultCallback)
                {
                    state->resultCallback(index, result);
                }
                if (state->step)
                {
                    state->step(index + 1);
                }
            },
            [selfPtr, isEndCommand, state, index, failFrom](
                const RedisException &error) {
                selfPtr->handleCommandError(isEndCommand, error);
                failFrom(index, error);
            });
    };
    state->step(0);
}

void RedisTransactionImpl::doBegin()
{
    assert(!isExecutedOrCancelled_.load());
    // Propagate a MULTI failure instead of swallowing it in an empty
    // callback: handleCommandError (invoked by execCommandAsync's error
    // wrapper before this callback) marks the transaction cancelled and
    // releases the connection reservation; recording the error here makes
    // the first user command fail with the real MULTI error. Capturing
    // shared_from_this keeps the transaction alive until the MULTI reply
    // (or connection failure) arrives, mirroring the per-command
    // wrappers in execCommandAsync.
    execCommandAsync(
        [](const RedisResult & ) {},
        [thisPtr = shared_from_this()](const RedisException &err) {
            std::lock_guard<std::mutex> lock(thisPtr->beginErrorMutex_);
            if (!thisPtr->beginError_)
            {
                thisPtr->beginError_ = err;
            }
        },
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
