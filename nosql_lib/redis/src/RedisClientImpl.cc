#include "RedisConnection.h"
#include "RedisClientImpl.h"
#include "RedisReconnectBackoff.h"
#include "RedisSubscriberImpl.h"
#include "RedisTransactionImpl.h"
#include "../../lib/src/TaskTimeoutFlag.h"
#include <optional>

using namespace drogon::nosql;

std::shared_ptr<RedisClient> RedisClient::newRedisClient(
    const ultrantor::InetAddress &serverAddress,
    size_t connectionNumber,
    const std::string &password,
    unsigned int db,
    const std::string &username)
{
    auto client = std::make_shared<RedisClientImpl>(serverAddress,
                                                    serverAddress.toIp(),
                                                    connectionNumber,
                                                    username,
                                                    password,
                                                    db);
    client->init();
    return client;
}

void RedisClientImpl::setPendingLimits(size_t maxPendingCommands,
                                       size_t maxQueuedBytes,
                                       size_t maxCommandBytes)
{
    limitPending_ = RedisConnection::clampLimit(
        maxPendingCommands, RedisConnection::kMaxPendingCommands);
    limitBufferedBytes_ = RedisConnection::clampLimit(
        maxQueuedBytes, RedisConnection::kMaxBufferedBytes);
    limitCommandBytes_ = RedisConnection::clampLimit(
        maxCommandBytes, RedisConnection::kMaxFormattedCommandBytes);
    std::lock_guard<std::mutex> lock(connectionsMutex_);
    for (auto &conn : connections_)
    {
        conn->setLimits(maxPendingCommands, maxQueuedBytes, maxCommandBytes);
    }
}

RedisClientImpl::RedisClientImpl(const ultrantor::InetAddress &serverAddress,
                                 std::string hostname,
                                 size_t numberOfConnections,
                                 std::string username,
                                 std::string password,
                                 unsigned int db)
    : loops_(numberOfConnections < std::thread::hardware_concurrency()
                 ? numberOfConnections
                 : std::thread::hardware_concurrency(),
             "RedisLoop"),
      serverAddr_(serverAddress),
      hostname_(std::move(hostname)),
      username_(std::move(username)),
      password_(std::move(password)),
      db_(db),
      numberOfConnections_(numberOfConnections)
{
}

void RedisClientImpl::init()
{
    loops_.start();
    for (size_t i = 0; i < numberOfConnections_; ++i)
    {
        auto loop = loops_.getNextLoop();
        loop->queueInLoop([this, loop]() {
            std::lock_guard<std::mutex> lock(connectionsMutex_);
            connections_.insert(newConnection(loop));
        });
    }
}

RedisConnectionPtr RedisClientImpl::newConnection(
    ultrantor::EventLoop *loop,
    std::shared_ptr<std::atomic<int>> attempts)
{
    if (!attempts)
    {
        attempts = std::make_shared<std::atomic<int>>(0);
    }
    auto conn = std::make_shared<RedisConnection>(
        serverAddr_, hostname_, username_, password_, db_, loop);
    conn->setLimits(limitPending_.load(),
                    limitBufferedBytes_.load(),
                    limitCommandBytes_.load());
    std::weak_ptr<RedisClientImpl> thisWeakPtr = shared_from_this();
    conn->setConnectCallback(
        [thisWeakPtr, attempts](RedisConnectionPtr &&conn) {
            auto thisPtr = thisWeakPtr.lock();
            if (thisPtr)
            {
                // A successful connect ends the reconnect streak: reset the
                // backoff for this connection generation.
                attempts->store(0, std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> lock(thisPtr->connectionsMutex_);
                    thisPtr->readyConnections_.push_back(conn);
                }
                thisPtr->handleNextTask(conn);
            }
        });
    conn->setDisconnectCallback(
        [thisWeakPtr, attempts](RedisConnectionPtr &&conn) {
            auto thisPtr = thisWeakPtr.lock();
            if (thisPtr)
            {
                std::lock_guard<std::mutex> lock(thisPtr->connectionsMutex_);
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
                auto loop = ultrantor::EventLoop::getEventLoopOfCurrentThread();
                assert(loop);
                // Exponential backoff with jitter (bounded), instead of the
                // previous fixed 2.0s: many connections against a down
                // server used to retry in lockstep forever.
                const int attempt =
                    attempts->fetch_add(1, std::memory_order_relaxed);
                const double delaySeconds =
                    nextReconnectBackoffSeconds(attempt);
                loop->runAfter(
                    delaySeconds,
                    [thisPtr, loop, conn, attempts]() {
                        std::lock_guard<std::mutex> lock(
                            thisPtr->connectionsMutex_);
                        thisPtr->connections_.insert(
                            thisPtr->newConnection(loop, attempts));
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

RedisConnectionPtr RedisClientImpl::newSubscribeConnection(
    ultrantor::EventLoop *loop,
    const std::shared_ptr<RedisSubscriberImpl> &subscriber,
    std::shared_ptr<std::atomic<int>> attempts)
{
    if (!attempts)
    {
        attempts = std::make_shared<std::atomic<int>>(0);
    }
    auto conn = std::make_shared<RedisConnection>(
        serverAddr_, hostname_, username_, password_, db_, loop);
    conn->setLimits(limitPending_.load(),
                    limitBufferedBytes_.load(),
                    limitCommandBytes_.load());
    std::weak_ptr<RedisClientImpl> weakThis = shared_from_this();
    std::weak_ptr<RedisSubscriberImpl> weakSub(subscriber);
    conn->setConnectCallback(
        [weakThis, weakSub, attempts](RedisConnectionPtr &&conn) {
            auto thisPtr = weakThis.lock();
            if (!thisPtr)
                return;
            auto subPtr = weakSub.lock();
            // A successful connect ends the reconnect streak: reset the
            // backoff for this connection generation.
            attempts->store(0, std::memory_order_relaxed);

            std::lock_guard<std::mutex> lock(thisPtr->connectionsMutex_);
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
            std::lock_guard<std::mutex> lock(thisPtr->connectionsMutex_);
            thisPtr->connections_.erase(conn);
            auto subPtr = weakSub.lock();
            if (!subPtr)
                return;
            subPtr->clearConnection();

            auto loop = ultrantor::EventLoop::getEventLoopOfCurrentThread();
            assert(loop);
            // Exponential backoff with jitter (bounded); see newConnection.
            const int attempt =
                attempts->fetch_add(1, std::memory_order_relaxed);
            const double delaySeconds = nextReconnectBackoffSeconds(attempt);
            loop->runAfter(
                delaySeconds,
                [thisPtr, loop, subPtr, attempts]() {
                    std::lock_guard<std::mutex> lock(
                        thisPtr->connectionsMutex_);
                    thisPtr->connections_.insert(
                        thisPtr->newSubscribeConnection(loop, subPtr,
                                                        attempts));
                });
        });
    conn->setIdleCallback([weakThis, weakSub](const RedisConnectionPtr &) {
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

void RedisClientImpl::execCommandAsync(
    RedisResultCallback &&resultCallback,
    RedisExceptionCallback &&exceptionCallback,
    std::string command,
    ...) noexcept
{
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
        std::lock_guard<std::mutex> lock(connectionsMutex_);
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
        bool rejected = false;
        {
            const size_t bufferedTaskLimit = limitPending_.load();
            const size_t bufferedBytesLimit = limitBufferedBytes_.load();
            std::lock_guard<std::mutex> lock(connectionsMutex_);
            if (tasks_.size() >= bufferedTaskLimit ||
                bufferedBytes_ > bufferedBytesLimit ||
                cmdBytes > bufferedBytesLimit - bufferedBytes_)
            {
                rejected = true;
            }
            else
            {
                BufferedTask task;
                task.fn = std::make_shared<
                    std::function<void(const RedisConnectionPtr &)>>(
                    [resultCallback = std::move(resultCallback),
                     exceptionCallback = std::move(exceptionCallback),
                     formattedCmd = std::move(formattedCmd)](
                        const RedisConnectionPtr &connPtr) mutable {
                        connPtr->sendFormattedCommand(
                            std::move(formattedCmd),
                            std::move(resultCallback),
                            std::move(exceptionCallback));
                    });
                task.bytes = cmdBytes;
                tasks_.push_back(std::move(task));
                bufferedBytes_ += cmdBytes;
            }
        }
        if (rejected && exceptionCallback)
        {
            exceptionCallback(RedisException(
                RedisErrorCode::kQueueFull,
                "redis command buffer is full (no connection available)"));
        }
    }
}

RedisClientImpl::~RedisClientImpl()
{
    closeAll();
}

void RedisClientImpl::closeAll()
{
    std::lock_guard<std::mutex> lock(connectionsMutex_);
    for (auto &conn : connections_)
    {
        conn->disconnect();
    }
    readyConnections_.clear();
    connections_.clear();
}

void RedisClientImpl::newTransactionAsync(
    const std::function<void(const std::shared_ptr<RedisTransaction> &)>
        &callback)
{
    RedisConnectionPtr connPtr;
    {
        std::lock_guard<std::mutex> lock(connectionsMutex_);
        if (!readyConnections_.empty())
        {
            connPtr = readyConnections_[readyConnections_.size() - 1];
            readyConnections_.resize(readyConnections_.size() - 1);
        }
    }
    if (connPtr)
    {
        callback(makeTransaction(connPtr));
    }
    else
    {
        if (timeout_ <= 0.0)
        {
            std::weak_ptr<RedisClientImpl> thisWeakPtr = shared_from_this();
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
                std::lock_guard<std::mutex> lock(
                    thisPtr->connectionsMutex_);
                thisPtr->tasks_.push_front(BufferedTask{*selfTaskPtr, 0});
            };
            bool rejected = false;
            {
                std::lock_guard<std::mutex> lock(connectionsMutex_);
                if (tasks_.size() >= limitPending_.load())
                {
                    rejected = true;
                }
                else
                {
                    tasks_.push_back(BufferedTask{taskPtr, 0});
                }
            }
            if (rejected)
            {
                callback(nullptr);
            }
        }
        else
        {
            auto callbackPtr = std::make_shared<
                std::function<void(const std::shared_ptr<RedisTransaction> &)>>(
                callback);
            auto transCbPtr = std::make_shared<std::weak_ptr<
                std::function<void(const RedisConnectionPtr &)>>>();
            std::weak_ptr<RedisClientImpl> thisWeakPtr = shared_from_this();
            auto selfTaskPtr =
                std::make_shared<std::shared_ptr<
                    std::function<void(const RedisConnectionPtr &)>>>(
                    std::make_shared<
                        std::function<void(const RedisConnectionPtr &)>>());
            auto bufferCbPtr = *selfTaskPtr;
            auto timeoutFlagPtr = std::make_shared<TaskTimeoutFlag>(
                loops_.getNextLoop(),
                std::chrono::duration<double>(timeout_),
                [callbackPtr, transCbPtr, thisWeakPtr, selfTaskPtr]() {
                    auto cbPtr = (*transCbPtr).lock();
                    if (cbPtr)
                    {
                        if (auto thisPtr = thisWeakPtr.lock())
                        {
                            std::lock_guard<std::mutex> lock(
                                thisPtr->connectionsMutex_);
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
                std::lock_guard<std::mutex> lock(thisPtr->connectionsMutex_);
                thisPtr->tasks_.push_front(BufferedTask{*selfTaskPtr, 0});
            };
            bool rejected = false;
            {
                std::lock_guard<std::mutex> lock(connectionsMutex_);
                if (tasks_.size() >= limitPending_.load())
                {
                    rejected = true;
                }
                else
                {
                    tasks_.push_back(BufferedTask{bufferCbPtr, 0});
                }
            }
            if (rejected)
            {
                (*callbackPtr)(nullptr);
                return;
            }
            (*transCbPtr) = bufferCbPtr;
            timeoutFlagPtr->runTimer();
        }
    }
}

bool RedisClientImpl::reserveConnection(const RedisConnectionPtr &connPtr)
{
    std::lock_guard<std::mutex> lock(connectionsMutex_);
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

std::shared_ptr<RedisTransaction> RedisClientImpl::makeTransaction(
    const RedisConnectionPtr &connPtr)
{
    std::weak_ptr<RedisClientImpl> thisWeakPtr = shared_from_this();
    auto trans = std::shared_ptr<RedisTransactionImpl>(
        new RedisTransactionImpl(connPtr),
        [thisWeakPtr, connPtr](RedisTransactionImpl *p) {
            delete p;
            auto thisPtr = thisWeakPtr.lock();
            if (!thisPtr)
            {
                return;
            }
            connPtr->getLoop()->queueInLoop([thisPtr, connPtr]() {
                if (!connPtr->isConnected())
                {
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(
                        thisPtr->connectionsMutex_);
                    thisPtr->readyConnections_.push_back(connPtr);
                }
                thisPtr->handleNextTask(connPtr);
            });
        });
    connPtr->setInTransaction(true);
    trans->doBegin();
    return trans;
}

void RedisClientImpl::handleNextTask(const RedisConnectionPtr &connPtr)
{
    if (!connPtr || connPtr->isInTransaction())
    {
        return;
    }
    BufferedTask task;
    {
        std::lock_guard<std::mutex> lock(connectionsMutex_);
        if (!tasks_.empty())
        {
            task = std::move(tasks_.front());
            tasks_.pop_front();
            bufferedBytes_ = task.bytes <= bufferedBytes_
                                 ? bufferedBytes_ - task.bytes
                                 : 0;
        }
    }
    if (task.fn && (*task.fn))
    {
        (*task.fn)(connPtr);
    }
}

void RedisClientImpl::execCommandAsyncWithTimeout(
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
    std::weak_ptr<RedisClientImpl> thisWeakPtr = shared_from_this();
    auto timeoutFlagPtr = std::make_shared<TaskTimeoutFlag>(
        loops_.getNextLoop(),
        timeoutDuration,
        [expCbPtr, bufferCbPtr, thisWeakPtr]() {
            auto bfCbPtr = (*bufferCbPtr).lock();
            if (bfCbPtr)
            {
                if (auto thisPtr = thisWeakPtr.lock())
                {
                    std::lock_guard<std::mutex> lock(thisPtr->connectionsMutex_);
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
        std::lock_guard<std::mutex> lock(connectionsMutex_);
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
        bool rejected = false;
        {
            const size_t bufferedTaskLimit = limitPending_.load();
            const size_t bufferedBytesLimit = limitBufferedBytes_.load();
            std::lock_guard<std::mutex> lock(connectionsMutex_);
            if (tasks_.size() >= bufferedTaskLimit ||
                bufferedBytes_ > bufferedBytesLimit ||
                cmdBytes > bufferedBytesLimit - bufferedBytes_)
            {
                rejected = true;
            }
            else
            {
                tasks_.push_back(BufferedTask{bfCbPtr, cmdBytes});
                bufferedBytes_ += cmdBytes;
            }
        }
        if (rejected)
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
    }
    timeoutFlagPtr->runTimer();
}

std::shared_ptr<RedisSubscriber> RedisClientImpl::newSubscriber() noexcept
{
    auto subscriber = std::make_shared<RedisSubscriberImpl>();
    auto loop = loops_.getNextLoop();
    loop->queueInLoop([this, loop, subscriber]() {
        std::lock_guard<std::mutex> lock(connectionsMutex_);
        connections_.insert(newSubscribeConnection(loop, subscriber));
    });

    return subscriber;
}

namespace
{
struct BatchFailAll
{
    static void apply(const RedisBatchExceptionCallback &callback,
                      size_t total,
                      const RedisException &error)
    {
        if (!callback)
        {
            return;
        }
        for (size_t i = 0; i < total; ++i)
        {
            callback(i, error);
        }
    }
};
}

void RedisClient::execCommandsBatch(
    const std::vector<std::vector<std::string>> &commands,
    RedisBatchResultCallback &&resultCallback,
    RedisBatchExceptionCallback &&exceptionCallback)
{
    // Sequential fallback (external subclasses; the built-in Impl/LockFree/
    // Transaction clients override with pipelined versions).
    //
    // LIFETIME CONTRACT (documented limitation): the chain below captures
    // raw `this`. The per-index callbacks run asynchronously, so destroying
    // the client between steps (e.g. dropping the last shared_ptr while a
    // reply is in flight) would call execCommandAsync on a dangling client.
    // Callers of this fallback MUST keep the client alive until every batch
    // callback has fired. A weak_ptr-based fix is NOT viable here: giving
    // RedisClient an enable_shared_from_this<RedisClient> base makes every
    // built-in subclass (which already derives from
    // enable_shared_from_this<Concrete>) ambiguous on shared_from_this()
    // AND leaves both weak_ptrs uninitialized under libstdc++ (verified:
    // make_shared throws bad_weak_ptr when two enable_shared_from_this
    // bases exist at different depths), so the base class cannot own one.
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
    state->step = [this, state](size_t index) {
        if (index >= state->commands.size())
        {
            state->step = nullptr;
            return;
        }
        execCommandAsync(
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
            [state, index](const RedisException &error) {
                state->step = nullptr;
                if (state->exceptionCallback)
                {
                    for (size_t j = index; j < state->commands.size(); ++j)
                    {
                        state->exceptionCallback(j, error);
                    }
                }
            },
            formatRedisCommandLiteral(state->commands[index]));
    };
    if (!state->commands.empty())
    {
        state->step(0);
    }
}

void RedisClientImpl::execCommandsBatch(
    const std::vector<std::vector<std::string>> &commands,
    RedisBatchResultCallback &&resultCallback,
    RedisBatchExceptionCallback &&exceptionCallback)
{
    if (commands.empty())
    {
        return;
    }
    auto deadline = drogon::internal::currentQueryDeadline();
    if (drogon::internal::deadlineExpired(deadline))
    {
        BatchFailAll::apply(exceptionCallback,
                            commands.size(),
                            RedisException(
                                RedisErrorCode::kTimeout,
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
    {
        std::lock_guard<std::mutex> lock(connectionsMutex_);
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
        detail::sendRedisBatchOnConnection(connPtr,
                                           std::move(formatted),
                                           state);
        if (sentCount == 0 && hasPreset)
        {
            state->deliverPreset();
        }
        return;
    }

    bool rejected = false;
    {
        const size_t bufferedTaskLimit = limitPending_.load();
        const size_t bufferedBytesLimit = limitBufferedBytes_.load();
        std::lock_guard<std::mutex> lock(connectionsMutex_);
        if (tasks_.size() >= bufferedTaskLimit ||
            bufferedBytes_ > bufferedBytesLimit ||
            totalBytes > bufferedBytesLimit - bufferedBytes_)
        {
            rejected = true;
        }
        else
        {
            BufferedTask task;
            task.fn = std::make_shared<
                std::function<void(const RedisConnectionPtr &)>>(
                [state,
                 formatted = std::move(formatted),
                 sentCount,
                 hasPreset,
                 deadline](const RedisConnectionPtr &connPtr) mutable {
                    if (drogon::internal::deadlineExpired(deadline))
                    {
                        const RedisException timeout(
                            RedisErrorCode::kTimeout,
                            "Command deadline exceeded while waiting for "
                            "a connection");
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
    }
    if (rejected)
    {
        BatchFailAll::apply(state->exceptionCallback,
                            state->total,
                            RedisException(
                                RedisErrorCode::kQueueFull,
                                "redis command buffer is full (no "
                                "connection available)"));
    }
}
