#pragma once
#include <cstddef>
#include <deque>
#include <string>
#include <utility>
#include <drogon/nosql/RedisException.h>
#include <drogon/nosql/RedisResult.h>
#include <drogon/utils/Utilities.h>
#include <trantor/utils/NonCopyable.h>
#include <trantor/net/InetAddress.h>
#include <trantor/net/EventLoop.h>
#include <trantor/net/Channel.h>
#include <trantor/net/Resolver.h>
#include <hiredis/async.h>
#include <hiredis/hiredis.h>
#include <memory>
#include <atomic>

#include "SubscribeContext.h"

namespace drogon
{
namespace nosql
{
enum class ConnectStatus
{
    kNone = 0,
    kConnecting,
    kConnected,
    kEnd
};

class RedisConnection : public trantor::NonCopyable,
                        public std::enable_shared_from_this<RedisConnection>
{
  public:
    // Hard caps (memory-safety backstops, not flow-control tuning). A single
    // formatted command may reach the Redis default proto-max-bulk-len;
    // queued bytes per connection and commands buffered while no connection
    // is ready are bounded so a stalled server cannot grow client memory
    // without bound. Excess work is rejected through the exception callback
    // (kQueueFull / kTooLarge), never dropped silently.
    static constexpr size_t kMaxFormattedCommandBytes = 512 * 1024 * 1024;
    static constexpr size_t kMaxPendingCommands = 100000;
    static constexpr size_t kMaxQueuedBytes = 1024 * 1024 * 1024;
    static constexpr size_t kMaxBufferedTasks = 100000;
    static constexpr size_t kMaxBufferedBytes = 1024 * 1024 * 1024;
    RedisConnection(const trantor::InetAddress &serverAddress,
                    const std::string &hostname,
                    const std::string &username,
                    const std::string &password,
                    unsigned int db,
                    trantor::EventLoop *loop);

    void setConnectCallback(
        const std::function<void(std::shared_ptr<RedisConnection> &&)>
            &callback)
    {
        connectCallback_ = callback;
    }

    void setDisconnectCallback(
        const std::function<void(std::shared_ptr<RedisConnection> &&)>
            &callback)
    {
        disconnectCallback_ = callback;
    }

    void setIdleCallback(
        const std::function<void(const std::shared_ptr<RedisConnection> &)>
            &callback)
    {
        idleCallback_ = callback;
    }
    static void formatCommandInto(std::string &out,
                                  const char *format,
                                  va_list ap);

    static std::string getFormattedCommand(const std::string &command,
                                           va_list ap) noexcept(false);
    void startConnection();

    void sendFormattedCommand(std::string &&command,
                              RedisResultCallback &&resultCallback,
                              RedisExceptionCallback &&exceptionCallback)
    {
        if (loop_->isInLoopThread())
        {
            sendCommandInLoop(command.data(),
                              command.size(),
                              std::move(resultCallback),
                              std::move(exceptionCallback));
        }
        else
        {
            auto selfPtr = shared_from_this();
            loop_->queueInLoop(
                [this,
                 selfPtr,
                 callback = std::move(resultCallback),
                 exceptionCallback = std::move(exceptionCallback),
                 command = std::move(command)]() mutable {
                    (void)selfPtr;
                    sendCommandInLoop(command.data(),
                                      command.size(),
                                      std::move(callback),
                                      std::move(exceptionCallback));
                });
        }
    }

    void sendvCommand(const std::string &command,
                      RedisResultCallback &&resultCallback,
                      RedisExceptionCallback &&exceptionCallback,
                      va_list ap)
    {
        LOG_TRACE << "redis command: " << command;
        if (loop_->isInLoopThread())
        {
            try
            {
                formatCommandInto(formatScratch_, command.c_str(), ap);
            }
            catch (const RedisException &err)
            {
                if (exceptionCallback)
                {
                    exceptionCallback(err);
                }
                return;
            }
            sendCommandInLoop(formatScratch_.data(),
                              formatScratch_.size(),
                              std::move(resultCallback),
                              std::move(exceptionCallback));
        }
        else
        {
            std::string fullCommand;
            try
            {
                formatCommandInto(fullCommand, command.c_str(), ap);
            }
            catch (const RedisException &err)
            {
                if (exceptionCallback)
                {
                    exceptionCallback(err);
                }
                return;
            }
            auto selfPtr = shared_from_this();
            loop_->queueInLoop(
                [this,
                 selfPtr,
                 callback = std::move(resultCallback),
                 exceptionCallback = std::move(exceptionCallback),
                 fullCommand = std::move(fullCommand)]() mutable {
                    (void)selfPtr;
                    sendCommandInLoop(fullCommand.data(),
                                      fullCommand.size(),
                                      std::move(callback),
                                      std::move(exceptionCallback));
                });
        }
    }

    void sendSubscribe(const std::shared_ptr<SubscribeContext> &subCtx);
    void sendUnsubscribe(const std::shared_ptr<SubscribeContext> &subCtx);

    ~RedisConnection()
    {
        LOG_TRACE << (int)status_;
        if (redisContext_ && status_ != ConnectStatus::kEnd)
            redisAsyncDisconnect(redisContext_);
    }

    void disconnect();

    void sendCommand(RedisResultCallback &&resultCallback,
                     RedisExceptionCallback &&exceptionCallback,
                     std::string command,
                     ...)
    {
        va_list args;
        va_start(args, command);
        sendvCommand(command,
                     std::move(resultCallback),
                     std::move(exceptionCallback),
                     args);
        va_end(args);
    }

    trantor::EventLoop *getLoop() const
    {
        return loop_;
    }
    void setInTransaction(bool inTransaction)
    {
        inTransaction_.store(inTransaction);
    }
    bool isInTransaction() const
    {
        return inTransaction_.load();
    }
    bool isConnected() const
    {
        return status_ == ConnectStatus::kConnected;
    }

  private:
    redisAsyncContext *redisContext_{nullptr};
    const trantor::InetAddress serverAddr_;
    const std::string hostname_;
    std::shared_ptr<trantor::Resolver> resolver_;
    const std::string username_;
    const std::string password_;
    const unsigned int db_;
    trantor::EventLoop *loop_{nullptr};
    std::unique_ptr<trantor::Channel> channel_{nullptr};
    std::function<void(std::shared_ptr<RedisConnection> &&)> connectCallback_;
    std::function<void(std::shared_ptr<RedisConnection> &&)>
        disconnectCallback_;
    std::function<void(const std::shared_ptr<RedisConnection> &)> idleCallback_;
    struct PendingCallback
    {
        RedisResultCallback resultCallback;
        RedisExceptionCallback exceptionCallback;
        size_t bytes{0};
    };
    std::deque<PendingCallback> pendingCallbacks_;
    size_t queuedBytes_{0};
    std::string formatScratch_;
    ConnectStatus status_{ConnectStatus::kNone};
    bool unhandledErrorLogged_{false};
    std::atomic<bool> inTransaction_{false};
    std::atomic<bool> disconnectRequested_{false};
    std::unordered_map<unsigned long long, std::shared_ptr<SubscribeContext>>
        subContexts_;

    void startConnectionInLoop();
    void connectWithResolvedIp(const std::string &ip);
    static void addWrite(void *userData);
    static void delWrite(void *userData);
    static void addRead(void *userData);
    static void delRead(void *userData);
    static void cleanup(void *userData);
    void handleRedisRead();
    void handleRedisWrite();
    void handleRedisError();
    void handleResult(redisReply *result);
    void sendCommandInLoop(const char *data,
                           size_t len,
                           RedisResultCallback &&resultCallback,
                           RedisExceptionCallback &&exceptionCallback);
    void sendSubscribeInLoop(const std::shared_ptr<SubscribeContext> &subCtx);
    void sendUnsubscribeInLoop(const std::shared_ptr<SubscribeContext> &subCtx);
    void handleSubscribeResult(redisReply *result, SubscribeContext *subCtx);

    void handleDisconnect();
};

using RedisConnectionPtr = std::shared_ptr<RedisConnection>;
}
}
