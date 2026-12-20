#pragma once

#include "RedisConnection.h"
#include "RedisSubscriberImpl.h"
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

class RedisClientLockFree final
    : public RedisClient,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<RedisClientLockFree>
{
  public:
    RedisClientLockFree(const ultrantor::InetAddress &serverAddress,
                        std::string hostname,
                        size_t numberOfConnections,
                        ultrantor::EventLoop *loop,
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
    ~RedisClientLockFree() override;
    std::shared_ptr<RedisSubscriber> newSubscriber() noexcept override;

    RedisTransactionPtr newTransaction() override
    {
        LOG_ERROR
            << "You can't use the synchronous interface in the fast redis "
               "client, please use the asynchronous version "
               "(newTransactionAsync)";
        // The base contract is noexcept(false): throw rather than returning
        // nullptr, which in NDEBUG builds (assert compiled out) silently
        // handed callers a null transaction.
        throw RedisException(
            RedisErrorCode::kInternalError,
            "synchronous newTransaction() is not supported by the fast "
            "(lock-free) redis client; use newTransactionAsync() instead");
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

    void closeAll() override;

  private:
    ultrantor::EventLoop *loop_;
    std::unordered_set<RedisConnectionPtr> connections_;
    std::vector<RedisConnectionPtr> readyConnections_;
    size_t connectionPos_{0};
    const ultrantor::InetAddress serverAddr_;
    const std::string hostname_;
    const std::string username_;
    const std::string password_;
    const unsigned int db_;
    const size_t numberOfConnections_;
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
    double timeout_{-1.0};

    RedisConnectionPtr newConnection(
        std::shared_ptr<std::atomic<int>> attempts = nullptr);
    RedisConnectionPtr newSubscribeConnection(
        const std::shared_ptr<RedisSubscriberImpl> &,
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
