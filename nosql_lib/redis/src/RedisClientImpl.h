#pragma once

#include "RedisConnection.h"
#include "RedisSubscriberImpl.h"
#include "SubscribeContext.h"
#include <drogon/nosql/RedisClient.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/EventLoopThreadPool.h>
#include <chrono>
#include <vector>
#include <unordered_set>
#include <list>
#include <future>

namespace drogon
{
namespace nosql
{
class RedisConnection;
using RedisConnectionPtr = std::shared_ptr<RedisConnection>;

class RedisClientImpl final
    : public RedisClient,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<RedisClientImpl>
{
  public:
    RedisClientImpl(const ultrantor::InetAddress &serverAddress,
                    std::string hostname,
                    size_t numberOfConnections,
                    std::string username = "",
                    std::string password = "",
                    unsigned int db = 0);
    void execCommandAsync(RedisResultCallback &&resultCallback,
                          RedisExceptionCallback &&exceptionCallback,
                          std::string command,
                          ...) noexcept override;
    void execCommandsBatch(
        const std::vector<std::vector<std::string>> &commands,
        RedisBatchResultCallback &&resultCallback,
        RedisBatchExceptionCallback &&exceptionCallback) override;
    void setPendingLimits(size_t maxPendingCommands,
                          size_t maxQueuedBytes,
                          size_t maxCommandBytes) override;
    ~RedisClientImpl() override;
    std::shared_ptr<RedisSubscriber> newSubscriber() noexcept override;

    RedisTransactionPtr newTransaction() noexcept(false) override
    {
        RedisConnectionPtr connPtr;
        {
            std::lock_guard<std::mutex> lock(connectionsMutex_);
            if (!readyConnections_.empty())
            {
                connPtr = readyConnections_.back();
                readyConnections_.pop_back();
            }
        }
        if (connPtr)
        {
            return makeTransaction(connPtr);
        }
        if (ultrantor::EventLoop::getEventLoopOfCurrentThread() != nullptr)
        {
            throw RedisException(
                RedisErrorCode::kNoConnectionAvailable,
                "newTransaction(): no connection available and blocking "
                "wait is not allowed on an event-loop thread; use "
                "newTransactionAsync()");
        }
        std::promise<RedisTransactionPtr> prom;
        auto f = prom.get_future();
        newTransactionAsync([&prom](const RedisTransactionPtr &transPtr) {
            prom.set_value(transPtr);
        });
        auto trans = f.get();
        if (!trans)
        {
            throw RedisException(
                RedisErrorCode::kTimeout,
                "Timeout, no connection available for transaction");
        }
        return trans;
    }

    void newTransactionAsync(
        const std::function<void(const RedisTransactionPtr &)> &callback)
        override;

    void setTimeout(double timeout) override
    {
        timeout_ = timeout;
    }

    double commandTimeoutSeconds() const noexcept override
    {
        return timeout_;
    }

    void init();
    void closeAll() override;

  private:
    ultrantor::EventLoopThreadPool loops_;
    std::mutex connectionsMutex_;
    std::unordered_set<RedisConnectionPtr> connections_;
    std::vector<RedisConnectionPtr> readyConnections_;
    size_t connectionPos_{0};
    const ultrantor::InetAddress serverAddr_;
    const std::string hostname_;
    const std::string username_;
    const std::string password_;
    const unsigned int db_;
    const size_t numberOfConnections_;
    double timeout_{-1.0};
    struct BufferedTask
    {
        std::shared_ptr<std::function<void(const RedisConnectionPtr &)>> fn;
        size_t bytes{0};
    };
    std::list<BufferedTask> tasks_;
    size_t bufferedBytes_{0};
    std::atomic<size_t> limitPending_{
        RedisConnection::kDefaultMaxPendingCommands};
    std::atomic<size_t> limitBufferedBytes_{
        RedisConnection::kDefaultMaxBufferedBytes};
    std::atomic<size_t> limitCommandBytes_{
        RedisConnection::kDefaultMaxCommandBytes};

    // `attempts` carries the per-connection-generation consecutive-failure
    // count used by the reconnect backoff (RedisReconnectBackoff.h): it is
    // bumped on every disconnect, reset on a successful connect, and handed
    // to the next generation. nullptr starts a fresh generation at 0.
    RedisConnectionPtr newConnection(ultrantor::EventLoop *loop,
                                     std::shared_ptr<std::atomic<int>>
                                         attempts = nullptr);
    RedisConnectionPtr newSubscribeConnection(
        ultrantor::EventLoop *loop,
        const std::shared_ptr<RedisSubscriberImpl> &subscriber,
        std::shared_ptr<std::atomic<int>> attempts = nullptr);

    std::shared_ptr<RedisTransaction> makeTransaction(
        const RedisConnectionPtr &connPtr);
    bool reserveConnection(const RedisConnectionPtr &connPtr);
    void handleNextTask(const RedisConnectionPtr &connPtr);
    void execCommandAsyncWithTimeout(const std::string &command,
                                     RedisResultCallback &&resultCallback,
                                     RedisExceptionCallback &&exceptionCallback,
                                     va_list ap,
                                     std::chrono::duration<double> timeoutDuration,
                                     Deadline deadline);
};
}
}
