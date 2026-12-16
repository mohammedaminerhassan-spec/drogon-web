#include "RedisConnection.h"
#include "RedisClientLockFree.h"
#include "RedisReconnectBackoff.h"
#include "RedisSubscriberImpl.h"
#include "RedisTransactionImpl.h"
#include "../../lib/src/TaskTimeoutFlag.h"
#include <optional>
using namespace drogon::nosql;

void RedisClientLockFree::setPendingLimits(size_t maxPendingCommands,
                                           size_t maxQueuedBytes,
                                           size_t maxCommandBytes)
{
    limitPending_ = RedisConnection::clampLimit(
        maxPendingCommands, RedisConnection::kMaxPendingCommands);
    limitBufferedBytes_ = RedisConnection::clampLimit(
        maxQueuedBytes, RedisConnection::kMaxBufferedBytes);
    limitCommandBytes_ = RedisConnection::clampLimit(
        maxCommandBytes, RedisConnection::kMaxFormattedCommandBytes);
    for (auto &conn : connections_)
    {
        conn->setLimits(maxPendingCommands, maxQueuedBytes, maxCommandBytes);
    }
}

RedisClientLockFree::RedisClientLockFree(
    const ultrantor::InetAddress &serverAddress,
    std::string hostname,
    size_t numberOfConnections,
    ultrantor::EventLoop *loop,
    std::string username,
    std::string password,
    unsigned int db)
    : loop_(loop),
      serverAddr_(serverAddress),
      hostname_(std::move(hostname)),
      username_(std::move(username)),
      password_(std::move(password)),
      db_(db),
      numberOfConnections_(numberOfConnections)
{
    assert(loop_);
    for (size_t i = 0; i < numberOfConnections_; ++i)
    {
        loop_->queueInLoop([this]() { connections_.insert(newConnection()); });
    }
}

RedisConnectionPtr RedisClientLockFree::newConnection(
    std::shared_ptr<std::atomic<int>> attempts)
{
    loop_->assertInLoopThread();
    if (!attempts)
    {
        attempts = std::make_shared<std::atomic<int>>(0);
    }
    auto conn = std::make_shared<RedisConnection>(
        serverAddr_, hostname_, username_, password_, db_, loop_);
    conn->setLimits(limitPending_.load(),
                    limitBufferedBytes_.load(),
                    limitCommandBytes_.load());
    std::weak_ptr<RedisClientLockFree> thisWeakPtr = shared_from_this();
    conn->setConnectCallback(
        [thisWeakPtr, attempts](RedisConnectionPtr &&conn) {
            auto thisPtr = thisWeakPtr.lock();
            if (thisPtr)
            {
                // A successful connect ends the reconnect streak: reset the
                // backoff for this connection generation.
                attempts->store(0, std::memory_order_relaxed);
                thisPtr->readyConnections_.push_back(conn);
                thisPtr->handleNextTask(conn);
            }
        });
    conn->setDisconnectCallback(
        [thisWeakPtr, attempts](RedisConnectionPtr &&conn) {
            auto thisPtr = thisWeakPtr.lock();
            if (thisPtr)
            {
                thisPtr->connections_.erase(conn);
                for (auto iter = thisPtr->readyConnections_.begin();
                     iter != thisPtr->readyConnections_.end();
                     ++iter)
                {
                    if (*iter == conn)
                    {
                        thisPtr->readyConnections_.erase(iter);
                        break;
                    }
                }
                // Exponential backoff with jitter (bounded), instead of the
                // previous fixed 2.0s: many connections against a down
                // server used to retry in lockstep forever.
                const int attempt =
                    attempts->fetch_add(1, std::memory_order_relaxed);
                const double delaySeconds =
                    nextReconnectBackoffSeconds(attempt);
                thisPtr->loop_->runAfter(
                    delaySeconds,
                    [thisPtr, conn, attempts]() {
                        thisPtr->connections_.insert(
                            thisPtr->newConnection(attempts));
                    });
            }
        });
    conn->setIdleCallback([thisWeakPtr](const RedisConnectionPtr &connPtr) {
        auto thisPtr = thisWeakPtr.lock();
        if (thisPtr)
        {
            thisPtr->handleNextTask(connPtr);
        }
    });
    conn->startConnection();
    return conn;
}

RedisConnectionPtr RedisClientLockFree::newSubscribeConnection(
    const std::shared_ptr<RedisSubscriberImpl> &subscriber,
    std::shared_ptr<std::atomic<int>> attempts)
{
    loop_->assertInLoopThread();
    if (!attempts)
    {
        attempts = std::make_shared<std::atomic<int>>(0);
    }
    auto conn = std::make_shared<RedisConnection>(
        serverAddr_, hostname_, username_, password_, db_, loop_);
    conn->setLimits(limitPending_.load(),
                    limitBufferedBytes_.load(),
                    limitCommandBytes_.load());
    std::weak_ptr<RedisClientLockFree> weakThis = shared_from_this();
    std::weak_ptr<RedisSubscriberImpl> weakSub(subscriber);
    conn->setConnectCallback(
        [weakThis, weakSub, attempts](RedisConnectionPtr &&conn) {
            conn->getLoop()->assertInLoopThread();
            auto thisPtr = weakThis.lock();
            if (!thisPtr)
                return;
            thisPtr->loop_->assertInLoopThread();
            auto subPtr = weakSub.lock();
            // A successful connect ends the reconnect streak: reset the
            // backoff for this connection generation.
            attempts->store(0, std::memory_order_relaxed);
            if (subPtr)
            {
                subPtr->setConnection(conn);
                subPtr->subscribeAll();
            }
            else
            {
                thisPtr->connections_.erase(conn);
            }
        });
    conn->setDisconnectCallback(
        [weakThis, weakSub, attempts](RedisConnectionPtr &&conn) {
            auto thisPtr = weakThis.lock();
            if (!thisPtr)
                return;
            thisPtr->connections_.erase(conn);
            auto subPtr = weakSub.lock();
            if (!subPtr)
                return;
            subPtr->clearConnection();

            // Exponential backoff with jitter (bounded); see newConnection.
            const int attempt =
                attempts->fetch_add(1, std::memory_order_relaxed);
            const double delaySeconds = nextReconnectBackoffSeconds(attempt);
            thisPtr->loop_->runAfter(
                delaySeconds,
                [thisPtr, subPtr, attempts]() {
                    thisPtr->connections_.insert(
                        thisPtr->newSubscribeConnection(subPtr, attempts));
                });
        });
    conn->setIdleCallback(
        [weakThis, weakSub](const RedisConnectionPtr &/*connPtr*/) {
            auto thisPtr = weakThis.lock();
            if (!thisPtr)
                return;
            auto subPtr = weakSub.lock();
            if (!subPtr)
                return;
            subPtr->subscribeNext();
        });
    conn->startConnection();
    return conn;
}

void RedisClientLockFree::execCommandAsync(
    RedisResultCallback &&resultCallback,
    RedisExceptionCallback &&exceptionCallback,
    std::string command,
    ...) noexcept
{
    loop_->assertInLoopThread();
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
    if (effectiveTimeout)
    {
        va_list args;
        va_start(args, command);
        execCommandAsyncWithTimeout(command,
                                    std::move(resultCallback),
                                    std::move(exceptionCallback),
                                    args,
                                    *effectiveTimeout,
                                    deadline);
        va_end(args);
        return;
    }
    RedisConnectionPtr connPtr;
    {
        if (!readyConnections_.empty())
        {
            if (connectionPos_ >= readyConnections_.size())
            {
                connPtr = readyConnections_[0];
                connectionPos_ = 1;
            }
            else
            {
                connPtr = readyConnections_[connectionPos_++];
            }
        }
    }
    if (connPtr)
    {
        va_list args;
        va_start(args, command);
        connPtr->sendvCommand(command,
                              std::move(resultCallback),
                              std::move(exceptionCallback),
                              args);
        va_end(args);
    }
    else
    {
        LOG_TRACE << "no connection available, push command to buffer";
        std::weak_ptr<RedisClientLockFree> thisWeakPtr = shared_from_this();
        std::string formattedCmd;
        va_list args;
        va_start(args, command);
        try
        {
            formattedCmd = RedisConnection::getFormattedCommand(command, args);
        }
        catch (const RedisException &err)
        {
            va_end(args);
            if (exceptionCallback)
            {
                exceptionCallback(err);
            }
            return;
        }
        va_end(args);
        const size_t cmdBytes = formattedCmd.size();
        if (cmdBytes > limitCommandBytes_.load())
        {
            if (exceptionCallback)
            {
                exceptionCallback(RedisException(
                    RedisErrorCode::kTooLarge,
                    "redis command exceeds maximum formatted size"));
            }
            return;
        }
        if (tasks_.size() >= limitPending_.load() ||
            bufferedBytes_ > limitBufferedBytes_.load() ||
            cmdBytes > limitBufferedBytes_.load() - bufferedBytes_)
        {
            if (exceptionCallback)
            {
                exceptionCallback(RedisException(
                    RedisErrorCode::kQueueFull,
                    "redis command buffer is full (no connection "
                    "available)"));
            }
            return;
        }
        BufferedTask task;
        task.fn = std::make_shared<
            std::function<void(const RedisConnectionPtr &)>>(
            [thisWeakPtr,
             resultCallback = std::move(resultCallback),
             exceptionCallback = std::move(exceptionCallback),
             formattedCmd = std::move(formattedCmd)](
                const RedisConnectionPtr &connPtr) mutable {
                connPtr->sendFormattedCommand(std::move(formattedCmd),
                                              std::move(resultCallback),
                                              std::move(exceptionCallback));
            });
        task.bytes = cmdBytes;
        tasks_.push_back(std::move(task));
        bufferedBytes_ += cmdBytes;
    }
}

RedisClientLockFree::~RedisClientLockFree()
{
    // The mutex-free container state (connections_, readyConnections_,
    // tasks_) may only be mutated on the loop thread — every other method
    // asserts loop affinity, and direct user destruction off the loop
    // thread used to race with loop-thread connect/disconnect callbacks.
    // RedisClientManager routes its shutdown closeAll() through runInLoop;
    // direct users must do the same (destroy the client on its loop
    // thread). Destructing off-loop (e.g. the last shared_ptr dropped on
    // an app thread — the normal RedisClientManager path) is therefore
    // routed through the loop here and waited on, mirroring the manager's
    // own shutdown pattern, instead of silently corrupting the containers.
    if (loop_->isInLoopThread())
    {
        closeAll();
        return;
    }
    std::promise<void> prom;
    auto fut = prom.get_future();
    loop_->runInLoop([this, &prom]() {
        closeAll();
        prom.set_value();
    });
    fut.wait();
}

void RedisClientLockFree::closeAll()
{
    // Mutex-free container state: loop-thread only (see destructor).
    loop_->assertInLoopThread();
    for (auto &conn : connections_)
    {
        conn->disconnect();
    }
    readyConnections_.clear();
    connections_.clear();
}

void RedisClientLockFree::newTransactionAsync(
    const std::function<void(const std::shared_ptr<RedisTransaction> &)>
        &callback)
{
    loop_->assertInLoopThread();
    RedisConnectionPtr connPtr;

    if (!readyConnections_.empty())
    {
        connPtr = readyConnections_[readyConnections_.size() - 1];
        readyConnections_.resize(readyConnections_.size() - 1);
    }

    if (connPtr)
    {
        callback(makeTransaction(connPtr));
    }
    else
    {
        if (timeout_ <= 0.0)
        {
            std::weak_ptr<RedisClientLockFree> thisWeakPtr = shared_from_this();
            auto selfTaskPtr =
                std::make_shared<std::shared_ptr<
                    std::function<void(const RedisConnectionPtr &)>>>(
                    std::make_shared<
                        std::function<void(const RedisConnectionPtr &)>>());
            auto taskPtr = *selfTaskPtr;
            *taskPtr = [selfTaskPtr, callback, thisWeakPtr](
                           const RedisConnectionPtr &connPtr) {
                auto thisPtr = thisWeakPtr.lock();
                if (!thisPtr)
                {
                    *selfTaskPtr = nullptr;
                    return;
                }
                if (thisPtr->reserveConnection(connPtr))
                {
                    *selfTaskPtr = nullptr;
                    callback(thisPtr->makeTransaction(connPtr));
                    return;
                }
                thisPtr->tasks_.push_front(BufferedTask{*selfTaskPtr, 0});
            };
            if (tasks_.size() >= limitPending_.load())
            {
                callback(nullptr);
            }
            else
            {
                tasks_.push_back(BufferedTask{taskPtr, 0});
            }
        }
        else
        {
            auto callbackPtr = std::make_shared<
                std::function<void(const std::shared_ptr<RedisTransaction> &)>>(
                callback);
            auto transCbPtr = std::make_shared<std::weak_ptr<
                std::function<void(const RedisConnectionPtr &)>>>();
            std::weak_ptr<RedisClientLockFree> thisWeakPtr = shared_from_this();
            auto selfTaskPtr =
                std::make_shared<std::shared_ptr<
                    std::function<void(const RedisConnectionPtr &)>>>(
                    std::make_shared<
                        std::function<void(const RedisConnectionPtr &)>>());
            auto bufferCbPtr = *selfTaskPtr;
            auto timeoutFlagPtr = std::make_shared<TaskTimeoutFlag>(
                loop_,
                std::chrono::duration<double>(timeout_),
                [callbackPtr, transCbPtr, thisWeakPtr, selfTaskPtr]() {
                    auto cbPtr = (*transCbPtr).lock();
                    if (cbPtr)
                    {
                        if (auto thisPtr = thisWeakPtr.lock())
                        {
                            for (auto iter = thisPtr->tasks_.begin();
                                 iter != thisPtr->tasks_.end();
                                 ++iter)
                            {
                                if (cbPtr == iter->fn)
                                {
                                    thisPtr->bufferedBytes_ =
                                        iter->bytes <= thisPtr->bufferedBytes_
                                            ? thisPtr->bufferedBytes_ -
                                                  iter->bytes
                                            : 0;
                                    thisPtr->tasks_.erase(iter);
                                    break;
                                }
                            }
                        }
                    }
                    *selfTaskPtr = nullptr;
                    (*callbackPtr)(nullptr);
                });
            *bufferCbPtr = [selfTaskPtr,
                            callbackPtr,
                            timeoutFlagPtr,
                            thisWeakPtr](const RedisConnectionPtr &connPtr) {
                auto thisPtr = thisWeakPtr.lock();
                if (!thisPtr)
                {
                    return;
                }
                if (timeoutFlagPtr->done())
                {
                    return;
                }
                if (thisPtr->reserveConnection(connPtr))
                {
                    *selfTaskPtr = nullptr;
                    (*callbackPtr)(thisPtr->makeTransaction(connPtr));
                    return;
                }
                thisPtr->tasks_.push_front(BufferedTask{*selfTaskPtr, 0});
            };
            if (tasks_.size() >= limitPending_.load())
            {
                (*callbackPtr)(nullptr);
                return;
            }
            tasks_.push_back(BufferedTask{bufferCbPtr, 0});

            (*transCbPtr) = bufferCbPtr;
            timeoutFlagPtr->runTimer();
        }
    }
}

bool RedisClientLockFree::reserveConnection(
    const RedisConnectionPtr &connPtr)
{
    loop_->assertInLoopThread();
    for (auto iter = readyConnections_.begin();
         iter != readyConnections_.end();
         ++iter)
    {
        if (*iter == connPtr)
        {
            readyConnections_.erase(iter);
            return true;
        }
    }
    return false;
}

std::shared_ptr<RedisTransaction> RedisClientLockFree::makeTransaction(
    const RedisConnectionPtr &connPtr)
{
    std::weak_ptr<RedisClientLockFree> thisWeakPtr = shared_from_this();
    auto trans = std::shared_ptr<RedisTransactionImpl>(
        new RedisTransactionImpl(connPtr),
        [thisWeakPtr, connPtr](RedisTransactionImpl *p) {
            delete p;
            auto thisPtr = thisWeakPtr.lock();
            if (!thisPtr)
            {
                return;
            }
            thisPtr->loop_->queueInLoop([thisPtr, connPtr]() {
                if (!connPtr->isConnected())
                {
                    return;
                }
                thisPtr->readyConnections_.push_back(connPtr);
                thisPtr->handleNextTask(connPtr);
            });
        });
    connPtr->setInTransaction(true);
    trans->doBegin();
    return trans;
}

void RedisClientLockFree::handleNextTask(const RedisConnectionPtr &connPtr)
{
    loop_->assertInLoopThread();
    if (!connPtr || connPtr->isInTransaction())
    {
        return;
    }
    BufferedTask task;

    if (!tasks_.empty())
    {
        task = std::move(tasks_.front());
        tasks_.pop_front();
        bufferedBytes_ =
            task.bytes <= bufferedBytes_ ? bufferedBytes_ - task.bytes : 0;
    }

    if (task.fn && (*task.fn))
    {
        (*task.fn)(connPtr);
    }
}

void RedisClientLockFree::execCommandAsyncWithTimeout(
    const std::string &command,
    RedisResultCallback &&resultCallback,
    RedisExceptionCallback &&exceptionCallback,
    va_list ap,
    std::chrono::duration<double> timeoutDuration,
    Deadline deadline)
{
    auto expCbPtr =
        std::make_shared<RedisExceptionCallback>(std::move(exceptionCallback));
    auto bufferCbPtr = std::make_shared<
        std::weak_ptr<std::function<void(const RedisConnectionPtr &)>>>();
    std::weak_ptr<RedisClientLockFree> thisWeakPtr = shared_from_this();
    auto timeoutFlagPtr = std::make_shared<TaskTimeoutFlag>(
        loop_,
        timeoutDuration,
        [expCbPtr, bufferCbPtr, thisWeakPtr]() {
            auto bfCbPtr = (*bufferCbPtr).lock();
            if (bfCbPtr)
            {
                if (auto thisPtr = thisWeakPtr.lock())
                {
                    for (auto iter = thisPtr->tasks_.begin();
                         iter != thisPtr->tasks_.end();
                         ++iter)
                    {
                        if (bfCbPtr == iter->fn)
                        {
                            thisPtr->bufferedBytes_ =
                                iter->bytes <= thisPtr->bufferedBytes_
                                    ? thisPtr->bufferedBytes_ - iter->bytes
                                    : 0;
                            thisPtr->tasks_.erase(iter);
                            break;
                        }
                    }
                }
            }
            if (*expCbPtr)
            {
                (*expCbPtr)(RedisException(RedisErrorCode::kTimeout,
                                           "Command execution timeout"));
            }
        });
    auto newResultCallback = [resultCallback = std::move(resultCallback),
                              timeoutFlagPtr](const RedisResult &result) {
        if (timeoutFlagPtr->done())
        {
            return;
        }
        if (resultCallback)
        {
            resultCallback(result);
        }
    };
    auto newExceptionCallback = [expCbPtr,
                                 timeoutFlagPtr](const RedisException &err) {
        if (timeoutFlagPtr->done())
        {
            return;
        }
        if (*expCbPtr)
        {
            (*expCbPtr)(err);
        }
    };
    RedisConnectionPtr connPtr;
    {
        if (!readyConnections_.empty())
        {
            if (connectionPos_ >= readyConnections_.size())
            {
                connPtr = readyConnections_[0];
                connectionPos_ = 1;
            }
            else
            {
                connPtr = readyConnections_[connectionPos_++];
            }
        }
    }
    if (connPtr)
    {
        connPtr->sendvCommand(command,
                              std::move(newResultCallback),
                              std::move(newExceptionCallback),
                              ap);
    }
    else
    {
        LOG_TRACE << "no connection available, push command to buffer";
        std::string formattedCmd;
        try
        {
            formattedCmd = RedisConnection::getFormattedCommand(command, ap);
        }
        catch (const RedisException &err)
        {
            if (*expCbPtr)
            {
                (*expCbPtr)(err);
            }
            return;
        }
        const size_t cmdBytes = formattedCmd.size();
        auto bfCbPtr =
            std::make_shared<std::function<void(const RedisConnectionPtr &)>>(
                [resultCallback = std::move(newResultCallback),
                 exceptionCallback = std::move(newExceptionCallback),
                 expCbPtr,
                 deadline,
                 formattedCmd = std::move(formattedCmd)](
                    const RedisConnectionPtr &connPtr) mutable {
                    if (drogon::internal::deadlineExpired(deadline))
                    {
                        if (*expCbPtr)
                        {
                            (*expCbPtr)(RedisException(
                                RedisErrorCode::kTimeout,
                                "Command deadline exceeded while waiting "
                                "for a connection"));
                        }
                        return;
                    }
                    connPtr->sendFormattedCommand(std::move(formattedCmd),
                                                  std::move(resultCallback),
                                                  std::move(exceptionCallback));
                });
        (*bufferCbPtr) = bfCbPtr;
        if (cmdBytes > limitCommandBytes_.load())
        {
            if (*expCbPtr)
            {
                (*expCbPtr)(RedisException(
                    RedisErrorCode::kTooLarge,
                    "redis command exceeds maximum formatted size"));
            }
            return;
        }
        if (tasks_.size() >= limitPending_.load() ||
            bufferedBytes_ > limitBufferedBytes_.load() ||
            cmdBytes > limitBufferedBytes_.load() - bufferedBytes_)
        {
            if (*expCbPtr)
            {
                (*expCbPtr)(RedisException(
                    RedisErrorCode::kQueueFull,
                    "redis command buffer is full (no connection "
                    "available)"));
            }
            return;
        }
        tasks_.push_back(BufferedTask{bfCbPtr, cmdBytes});
        bufferedBytes_ += cmdBytes;
    }
    timeoutFlagPtr->runTimer();
}

std::shared_ptr<RedisSubscriber> RedisClientLockFree::newSubscriber() noexcept
{
    auto subscriber = std::make_shared<RedisSubscriberImpl>();
    loop_->runInLoop([this, subscriber]() {
        connections_.insert(newSubscribeConnection(subscriber));
    });

    return subscriber;
}

void RedisClientLockFree::execCommandsBatch(
    const std::vector<std::vector<std::string>> &commands,
    RedisBatchResultCallback &&resultCallback,
    RedisBatchExceptionCallback &&exceptionCallback)
{
    loop_->assertInLoopThread();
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
    auto deadline = drogon::internal::currentQueryDeadline();
    if (drogon::internal::deadlineExpired(deadline))
    {
        failAll(RedisException(RedisErrorCode::kTimeout,
                               "Command deadline exceeded before dispatch"));
        return;
    }
    auto state = std::make_shared<detail::RedisBatchState>();
    state->total = commands.size();
    state->resultCallback = std::move(resultCallback);
    state->exceptionCallback = std::move(exceptionCallback);

    std::vector<std::string> formatted;
    formatted.reserve(commands.size());
    const size_t commandLimit = limitCommandBytes_.load();
    bool hasPreset = false;
    size_t presetIndex = commands.size();
    RedisException presetError(RedisErrorCode::kInternalError, "");
    try
    {
        for (size_t i = 0; i < commands.size(); ++i)
        {
            if (commands[i].empty())
            {
                presetError = RedisException(
                    RedisErrorCode::kInternalError,
                    "empty redis batch command");
                presetIndex = i;
                hasPreset = true;
                break;
            }
            std::string cmd = RedisConnection::formatArgvCommand(commands[i]);
            if (cmd.size() > commandLimit)
            {
                presetError = RedisException(
                    RedisErrorCode::kTooLarge,
                    "redis command exceeds maximum formatted size");
                presetIndex = i;
                hasPreset = true;
                break;
            }
            formatted.push_back(std::move(cmd));
        }
    }
    catch (const RedisException &e)
    {
        presetError = e;
        presetIndex = formatted.size();
        hasPreset = true;
    }
    catch (...)
    {
        presetError = RedisException(RedisErrorCode::kInternalError,
                                     "failed to format redis batch command");
        presetIndex = formatted.size();
        hasPreset = true;
    }
    if (hasPreset)
    {
        state->setPresetError(presetIndex, presetError);
    }
    const size_t sentCount = formatted.size();
    size_t totalBytes = 0;
    for (const auto &cmd : formatted)
    {
        totalBytes += cmd.size();
    }

    RedisConnectionPtr connPtr;
    if (!readyConnections_.empty())
    {
        if (connectionPos_ >= readyConnections_.size())
        {
            connPtr = readyConnections_[0];
            connectionPos_ = 1;
        }
        else
        {
            connPtr = readyConnections_[connectionPos_++];
        }
    }
    if (connPtr)
    {
        detail::sendRedisBatchOnConnection(connPtr,
                                           std::move(formatted),
                                           state);
        if (sentCount == 0 && hasPreset)
        {
            state->deliverPreset();
        }
        return;
    }

    if (tasks_.size() >= limitPending_.load() ||
        bufferedBytes_ > limitBufferedBytes_.load() ||
        totalBytes > limitBufferedBytes_.load() - bufferedBytes_)
    {
        if (state->exceptionCallback)
        {
            const RedisException full(
                RedisErrorCode::kQueueFull,
                "redis command buffer is full (no connection available)");
            for (size_t i = 0; i < state->total; ++i)
            {
                state->exceptionCallback(i, full);
            }
        }
        return;
    }
    BufferedTask task;
    task.fn = std::make_shared<std::function<void(const RedisConnectionPtr &)>>(
        [state,
         formatted = std::move(formatted),
         sentCount,
         hasPreset,
         deadline](const RedisConnectionPtr &connPtr) mutable {
            if (drogon::internal::deadlineExpired(deadline))
            {
                const RedisException timeout(
                    RedisErrorCode::kTimeout,
                    "Command deadline exceeded while waiting for a "
                    "connection");
                for (size_t i = 0; i < state->total; ++i)
                {
                    state->onError(i, timeout);
                }
                return;
            }
            detail::sendRedisBatchOnConnection(connPtr,
                                               std::move(formatted),
                                               state);
            if (sentCount == 0 && hasPreset)
            {
                state->deliverPreset();
            }
        });
    task.bytes = totalBytes;
    tasks_.push_back(std::move(task));
    bufferedBytes_ += totalBytes;
}
