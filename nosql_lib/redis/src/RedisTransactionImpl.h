#pragma once

#include "RedisConnection.h"
#include <drogon/nosql/RedisClient.h>
#include <memory>
#include <atomic>
#include <mutex>
#include <optional>

namespace drogon
{
namespace nosql
{
class RedisTransactionImpl final
    : public RedisTransaction,
      public std::enable_shared_from_this<RedisTransactionImpl>
{
  public:
    explicit RedisTransactionImpl(RedisConnectionPtr connection) noexcept;
    void execute(RedisResultCallback &&resultCallback,
                 RedisExceptionCallback &&exceptionCallback) override;
    void execCommandAsync(RedisResultCallback &&resultCallback,
                          RedisExceptionCallback &&exceptionCallback,
                          std::string command,
                          ...) noexcept override;
    void execCommandsBatch(
        const std::vector<std::vector<std::string>> &commands,
        RedisBatchResultCallback &&resultCallback,
        RedisBatchExceptionCallback &&exceptionCallback) override;

    std::shared_ptr<RedisSubscriber> newSubscriber() noexcept override
    {
        LOG_ERROR << "You can't create subscriber from redis transaction";
        assert(0);
        return nullptr;
    }

    std::shared_ptr<RedisTransaction> newTransaction() override
    {
        return shared_from_this();
    }

    void newTransactionAsync(
        const std::function<void(const std::shared_ptr<RedisTransaction> &)>
            &callback) override
    {
        callback(shared_from_this());
    }

    void setTimeout(double timeout) override
    {
        timeout_ = timeout;
    }

    void doBegin();
    ~RedisTransactionImpl() override;

  private:
    void handleCommandError(bool isTransactionEndCommandFlag,
                            const RedisException &err);
    void sendDiscard();
    std::atomic<bool> isExecutedOrCancelled_{false};
    // Failure of the initial MULTI, propagated to the first user command
    // instead of being swallowed by an empty callback in doBegin().
    mutable std::mutex beginErrorMutex_;
    std::optional<RedisException> beginError_;
    RedisConnectionPtr connPtr_;
    double timeout_{-1.0};
};
}
}
