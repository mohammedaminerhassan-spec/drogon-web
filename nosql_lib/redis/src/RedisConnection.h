#pragma once
#include <cstddef>
#include <deque>
#include <string>
#include <utility>
#include <drogon/nosql/RedisException.h>
#include <drogon/nosql/RedisResult.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/Channel.h>
#include <ultrantor/net/Resolver.h>
#include <hiredis/async.h>
#include <hiredis/hiredis.h>
#include <memory>
#include <atomic>
#include <mutex>
#include <optional>
#include <vector>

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

class RedisConnection : public ultrantor::NonCopyable,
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
    // Sane initial defaults (behavior change, Phase-1): connections start
    // with these flow-control limits instead of the hard ceilings above.
    // setLimits()/setPendingLimits() may lower them further, or raise them
    // back up to (never above) the hard caps; passing 0 there still selects
    // the hard cap as an explicit opt-out.
    static constexpr size_t kDefaultMaxPendingCommands = 10000;
    static constexpr size_t kDefaultMaxQueuedBytes = 16 * 1024 * 1024;
    static constexpr size_t kDefaultMaxCommandBytes = 64 * 1024 * 1024;
    static constexpr size_t kDefaultMaxBufferedBytes = 16 * 1024 * 1024;
    RedisConnection(const ultrantor::InetAddress &serverAddress,
                    const std::string &hostname,
                    const std::string &username,
                    const std::string &password,
                    unsigned int db,
                    ultrantor::EventLoop *loop);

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

    // Format one command from its argv array (binary-safe). Throws
    // RedisException(kTooLarge) when the result would exceed the hard
    // formatted-command cap.
    static std::string formatArgvCommand(
        const std::vector<std::string> &argv);

    // Effective limit: 0 selects the hard cap, any other value is clamped
    // down to the hard cap (options may only lower the caps).
    static size_t clampLimit(size_t value, size_t hardCap) noexcept
    {
        return value == 0 ? hardCap : (value < hardCap ? value : hardCap);
    }

    // Apply pending/queued/command-size limits (see clampLimit). Safe to
    // call from any thread; the limits are atomics read on the loop thread.
    void setLimits(size_t maxPendingCommands,
                   size_t maxQueuedBytes,
                   size_t maxCommandBytes)
    {
        maxPendingCommands_ =
            clampLimit(maxPendingCommands, kMaxPendingCommands);
        maxQueuedBytes_ = clampLimit(maxQueuedBytes, kMaxQueuedBytes);
        maxCommandBytes_ =
            clampLimit(maxCommandBytes, kMaxFormattedCommandBytes);
    }

    size_t maxPendingCommands() const
    {
        return maxPendingCommands_.load();
    }
    size_t maxQueuedBytes() const
    {
        return maxQueuedBytes_.load();
    }
    size_t maxCommandBytes() const
    {
        return maxCommandBytes_.load();
    }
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

    ultrantor::EventLoop *getLoop() const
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
    const ultrantor::InetAddress serverAddr_;
    const std::string hostname_;
    std::shared_ptr<ultrantor::Resolver> resolver_;
    const std::string username_;
    const std::string password_;
    const unsigned int db_;
    ultrantor::EventLoop *loop_{nullptr};
    std::unique_ptr<ultrantor::Channel> channel_{nullptr};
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
    std::atomic<size_t> maxPendingCommands_{kDefaultMaxPendingCommands};
    std::atomic<size_t> maxQueuedBytes_{kDefaultMaxQueuedBytes};
    std::atomic<size_t> maxCommandBytes_{kDefaultMaxCommandBytes};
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

namespace detail
{
// Shared completion state for execCommandsBatch pipelining on ONE
// connection (per-connection FIFO reply order is guaranteed by hiredis).
// Results are delivered per index as replies arrive; the first error
// (transport reply error, cap rejection, or a preset oversize/empty
// command) fails every later index with that same error without invoking
// its result callback, matching sequential execution semantics. Commands
// after a preset-error index are never sent by the caller.
struct RedisBatchState
{
    RedisBatchResultCallback resultCallback;
    RedisBatchExceptionCallback exceptionCallback;
    size_t total{0};

    void setPresetError(size_t index, RedisException error)
    {
        std::lock_guard<std::mutex> lock(mutex);
        presetIndex = index;
        presetError = std::move(error);
        hasPreset = true;
    }

    void onResult(size_t index, const RedisResult &result)
    {
        std::vector<BatchAction> actions;
        RedisBatchResultCallback resultCb;
        RedisBatchExceptionCallback exceptionCb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            resultCb = resultCallback;
            exceptionCb = exceptionCallback;
            if (index == nextToDeliver)
            {
                ++nextToDeliver;
            }
            if (failed)
            {
                actions.push_back(
                    BatchAction{index, true, nullptr, firstError});
            }
            else if (hasPreset && index > presetIndex)
            {
                actions.push_back(
                    BatchAction{index, true, nullptr, *presetError});
            }
            else
            {
                actions.push_back(BatchAction{index, false, &result, placeholderError()});
            }
            pumpLocked(actions);
        }
        invokeActions(actions, resultCb, exceptionCb);
    }

    void onError(size_t index, const RedisException &error)
    {
        std::vector<BatchAction> actions;
        RedisBatchExceptionCallback exceptionCb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            exceptionCb = exceptionCallback;
            if (index == nextToDeliver)
            {
                ++nextToDeliver;
            }
            if (!failed)
            {
                failed = true;
                firstError = error;
            }
            actions.push_back(BatchAction{index, true, nullptr, firstError});
            pumpLocked(actions);
        }
        invokeActions(actions, RedisBatchResultCallback{}, exceptionCb);
    }

    // Deliver a preset error (and failures for all later indices) once the
    // sent prefix has completed. Call after sending when nothing was sent.
    void deliverPreset()
    {
        std::vector<BatchAction> actions;
        RedisBatchExceptionCallback exceptionCb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            exceptionCb = exceptionCallback;
            pumpLocked(actions);
        }
        invokeActions(actions, RedisBatchResultCallback{}, exceptionCb);
    }

  private:
    struct BatchAction
    {
        size_t index;
        bool isError;
        const RedisResult *resultPtr{nullptr};
        RedisException error;
    };

    static RedisException placeholderError()
    {
        return RedisException(RedisErrorCode::kInternalError, "");
    }

    static void invokeActions(const std::vector<BatchAction> &actions,
                              const RedisBatchResultCallback &resultCb,
                              const RedisBatchExceptionCallback &exceptionCb)
    {
        for (const auto &action : actions)
        {
            // Swallow user-callback exceptions here: this runs inside the
            // RedisConnection result callback, and converting a throwing
            // batch result callback into a batch error would deliver the
            // same index twice. Log and continue with the next action.
            try
            {
                if (action.isError)
                {
                    if (exceptionCb)
                    {
                        exceptionCb(action.index, action.error);
                    }
                }
                else if (resultCb)
                {
                    resultCb(action.index, *action.resultPtr);
                }
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "Redis batch callback threw: " << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "Redis batch callback threw unknown exception";
            }
        }
    }

    void pumpLocked(std::vector<BatchAction> &actions)
    {
        if (!hasPreset || presetDelivered || nextToDeliver < presetIndex)
        {
            return;
        }
        presetDelivered = true;
        if (!failed)
        {
            failed = true;
            firstError = *presetError;
        }
        for (size_t i = presetIndex; i < total; ++i)
        {
            actions.push_back(
                BatchAction{i, true, nullptr, firstError});
        }
        nextToDeliver = total;
    }

    std::mutex mutex;
    size_t nextToDeliver{0};
    bool failed{false};
    RedisException firstError{placeholderError()};
    bool hasPreset{false};
    bool presetDelivered{false};
    size_t presetIndex{0};
    std::optional<RedisException> presetError;
};

inline void sendRedisBatchOnConnection(
    const RedisConnectionPtr &conn,
    std::vector<std::string> formatted,
    const std::shared_ptr<RedisBatchState> &state)
{
    for (size_t i = 0; i < formatted.size(); ++i)
    {
        conn->sendFormattedCommand(
            std::move(formatted[i]),
            [state, i](const RedisResult &result) {
                state->onResult(i, result);
            },
            [state, i](const RedisException &error) {
                state->onError(i, error);
            });
    }
}
} // namespace detail
}
}
