#pragma once

#include <drogon/exports.h>
#include <drogon/orm/QueryDeadline.h>
#include <drogon/nosql/RedisResult.h>
#include <drogon/nosql/RedisException.h>
#include <drogon/nosql/RedisSubscriber.h>
#include <chrono>
#include <string>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/utils/Logger.h>
#include <memory>
#include <functional>
#include <future>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef __cpp_impl_coroutine
#include <drogon/utils/coroutine.h>
#endif

namespace drogon
{
namespace nosql
{
#ifdef __cpp_impl_coroutine
class RedisClient;
class RedisTransaction;

namespace internal
{
struct [[nodiscard]] RedisAwaiter : public CallbackAwaiter<RedisResult>
{
    using RedisFunction =
        std::function<void(RedisResultCallback &&, RedisExceptionCallback &&)>;

    explicit RedisAwaiter(RedisFunction &&function)
        : function_(std::move(function))
    {
    }

    void await_suspend(std::coroutine_handle<> handle)
    {
        function_(
            [handle, this](const RedisResult &result) {
                this->setValue(result);
                handle.resume();
            },
            [handle, this](const RedisException &e) {
                LOG_ERROR << e.what();
                this->setException(std::make_exception_ptr(e));
                handle.resume();
            });
    }

  private:
    RedisFunction function_;
};

struct [[nodiscard]] RedisTransactionAwaiter
    : public CallbackAwaiter<std::shared_ptr<RedisTransaction>>
{
    RedisTransactionAwaiter(RedisClient *client) : client_(client)
    {
    }

    void await_suspend(std::coroutine_handle<> handle);

  private:
    RedisClient *client_;
};
}
#endif

class RedisTransaction;

template <typename T>
auto redisCoroVararg(T &&arg) -> decltype(auto)
{
    if constexpr (std::is_same_v<std::decay_t<T>, std::string>)
    {
        return arg.c_str();
    }
    else if constexpr (std::is_same_v<std::decay_t<T>, std::string_view>)
    {
        return arg.data();
    }
    else
    {
        return std::forward<T>(arg);
    }
}

inline std::string formatRedisCommandLiteral(
    const std::vector<std::string> &argv)
{
    std::string out;
    for (size_t i = 0; i < argv.size(); ++i)
    {
        if (i > 0)
        {
            out.push_back(' ');
        }
        for (char c : argv[i])
        {
            if (c == '%')
            {
                out.append("%%");
            }
            else
            {
                out.push_back(c);
            }
        }
    }
    return out;
}

class DROGON_EXPORT RedisClient
{
  public:
    // Default bound (seconds) for the blocking wait inside execCommandSync()
    // when neither setTimeout() nor a Deadline bounds the command. The wait
    // used to be unbounded; a late reply after the bound is discarded (the
    // command itself is NOT cancelled). An active Deadline extends the bound
    // to cover it.
    static constexpr double kDefaultSyncWaitSeconds = 30.0;

    static std::shared_ptr<RedisClient> newRedisClient(
        const ultrantor::InetAddress &serverAddress,
        size_t numberOfConnections = 1,
        const std::string &password = "",
        unsigned int db = 0,
        const std::string &username = "");
    virtual void execCommandAsync(RedisResultCallback &&resultCallback,
                                  RedisExceptionCallback &&exceptionCallback,
                                  std::string command,
                                  ...) noexcept = 0;
    template <typename... Args>
    void execCommandAsyncWithDeadline(Deadline deadline,
                                      RedisResultCallback &&resultCallback,
                                      RedisExceptionCallback &&exceptionCallback,
                                      std::string command,
                                      Args &&...args) noexcept
    {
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
        drogon::internal::ScopedQueryDeadline guard(deadline);
        execCommandAsync(std::move(resultCallback),
                         std::move(exceptionCallback),
                         std::move(command),
                         redisCoroVararg(std::forward<Args>(args))...);
    }
    template <typename F, typename... Args>
    std::invoke_result_t<F, const RedisResult &> execCommandSync(
        F &&processFunc,
        Deadline deadline,
        const std::string &command,
        Args &&...args)
    {
        if (drogon::internal::deadlineExpired(deadline))
        {
            throw RedisException(RedisErrorCode::kTimeout,
                                 "Command deadline exceeded before dispatch");
        }
        drogon::internal::ScopedQueryDeadline guard(deadline);
        return execCommandSync(std::forward<F>(processFunc),
                               command,
                               redisCoroVararg(std::forward<Args>(args))...);
    }
    template <typename T, typename... Args>
    T execCommandSync(std::function<T(const RedisResult &)> &&processFunc,
                      const std::string &command,
                      Args &&...args)
    {
        return execCommandSync<std::decay_t<decltype(processFunc)>>(
            std::move(processFunc), command, redisCoroVararg(std::forward<Args>(args))...);
    }
    template <typename F, typename... Args>
    std::invoke_result_t<F, const RedisResult &> execCommandSync(
        F &&processFunc,
        const std::string &command,
        Args &&...args)
    {
        using Ret = std::invoke_result_t<F, const RedisResult &>;
        const auto activeDeadline = drogon::internal::currentQueryDeadline();
        const bool hasDeadline =
            !activeDeadline.isNone() && !activeDeadline.expired();
        // Loop-thread guard (mirrors RedisClientImpl::newTransaction()):
        // blocking on the reply from an event-loop thread can deadlock the
        // loop that would deliver it, and without any timeout or deadline
        // the block is unbounded. Refuse that combination; bounded sync
        // calls (setTimeout() configured or an active Deadline) remain
        // allowed.
        if (ultrantor::EventLoop::getEventLoopOfCurrentThread() != nullptr &&
            commandTimeoutSeconds() <= 0.0 && !hasDeadline)
        {
            throw RedisException(
                RedisErrorCode::kTimeout,
                "execCommandSync(): blocking wait is not allowed on an "
                "event-loop thread without a configured timeout (setTimeout) "
                "or deadline; use the asynchronous API instead");
        }
        // Heap promise + heap processFunc: with the bounded wait below the
        // command callbacks may fire AFTER this function returns (late
        // reply), so they must not touch stack state. A late reply is
        // discarded (future_error is swallowed); the command itself is not
        // cancelled.
        auto prom = std::make_shared<std::promise<Ret>>();
        auto future = prom->get_future();
        auto funcPtr = std::make_shared<std::remove_reference_t<F>>(
            std::forward<F>(processFunc));
        execCommandAsync(
            [funcPtr, prom](const RedisResult &result) {
                try
                {
                    prom->set_value((*funcPtr)(result));
                }
                catch (...)
                {
                    try
                    {
                        prom->set_exception(std::current_exception());
                    }
                    catch (const std::future_error &)
                    {
                    }
                }
            },
            [prom](const RedisException &err) {
                try
                {
                    prom->set_exception(std::make_exception_ptr(err));
                }
                catch (const std::future_error &)
                {
                }
            },
            command,
            redisCoroVararg(std::forward<Args>(args))...);

        // Bounded wait (was unbounded): kDefaultSyncWaitSeconds unless an
        // active Deadline gives more room (the command's own deadline
        // timeout normally fires first for built-in clients).
        double boundSeconds = kDefaultSyncWaitSeconds;
        if (hasDeadline)
        {
            const double remainingSeconds =
                std::chrono::duration<double>(activeDeadline.remaining())
                    .count();
            if (remainingSeconds + 1.0 > boundSeconds)
            {
                boundSeconds = remainingSeconds + 1.0;
            }
        }
        if (future.wait_for(std::chrono::duration<double>(boundSeconds)) ==
            std::future_status::timeout)
        {
            throw RedisException(
                RedisErrorCode::kTimeout,
                "execCommandSync(): timed out waiting for the reply; the "
                "command was NOT cancelled and a late reply is discarded");
        }
        return future.get();
    }
    // Execute a batch of commands (argv per command, binary-safe).
    // Semantics: commands are submitted in order; resultCallback fires
    // per index (in order) as each reply arrives; the first reported
    // error fails that index via exceptionCallback and every later index
    // with the same error. An empty command list invokes no callbacks.
    //
    // LIFETIME CONTRACT: the default sequential fallback (used by external
    // subclasses; the built-in Impl/LockFree/Transaction clients override
    // with pipelined single-connection versions) chains execCommandAsync
    // per index and captures raw `this`. Keep the client alive until every
    // batch callback has fired — destroying it mid-batch dangles the chain.
    virtual void execCommandsBatch(
        const std::vector<std::vector<std::string>> &commands,
        RedisBatchResultCallback &&resultCallback,
        RedisBatchExceptionCallback &&exceptionCallback);
    void execCommandsBatchWithDeadline(
        Deadline deadline,
        const std::vector<std::vector<std::string>> &commands,
        RedisBatchResultCallback &&resultCallback,
        RedisBatchExceptionCallback &&exceptionCallback)
    {
        if (drogon::internal::deadlineExpired(deadline))
        {
            if (exceptionCallback)
            {
                const RedisException timeout(
                    RedisErrorCode::kTimeout,
                    "Command deadline exceeded before dispatch");
                for (size_t i = 0; i < commands.size(); ++i)
                {
                    exceptionCallback(i, timeout);
                }
            }
            return;
        }
        drogon::internal::ScopedQueryDeadline guard(deadline);
        execCommandsBatch(commands,
                          std::move(resultCallback),
                          std::move(exceptionCallback));
    }
    virtual void setPendingLimits(size_t /*maxPendingCommands*/,
                                  size_t /*maxQueuedBytes*/,
                                  size_t /*maxCommandBytes*/)
    {
    }
    virtual std::shared_ptr<RedisSubscriber> newSubscriber() noexcept = 0;
    virtual std::shared_ptr<RedisTransaction> newTransaction() noexcept(
        false) = 0;
    virtual void newTransactionAsync(
        const std::function<void(const std::shared_ptr<RedisTransaction> &)>
            &callback) = 0;
    virtual void setTimeout(double timeout) = 0;
    // Configured per-command timeout in seconds (what setTimeout() set);
    // <= 0 means no timeout. The synchronous-call loop-thread guard uses
    // it; subclasses that track a timeout should override this.
    virtual double commandTimeoutSeconds() const noexcept
    {
        return -1.0;
    }

    virtual ~RedisClient() = default;
    virtual void closeAll() = 0;

#ifdef __cpp_impl_coroutine
    template <typename... Arguments>
    internal::RedisAwaiter execCommandCoro(std::string command,
                                           Arguments... args)
    {
        return internal::RedisAwaiter(
            [command = std::move(command),
             this,
             args...](RedisResultCallback &&commandCallback,
                      RedisExceptionCallback &&exceptionCallback) mutable {
                execCommandAsync(std::move(commandCallback),
                                 std::move(exceptionCallback),
                                 std::move(command),
                                 redisCoroVararg(args)...);
            });
    }
    template <typename... Arguments>
    internal::RedisAwaiter execCommandCoro(Deadline deadline,
                                           std::string command,
                                           Arguments... args)
    {
        return internal::RedisAwaiter(
            [command = std::move(command),
             deadline,
             this,
             args...](RedisResultCallback &&commandCallback,
                      RedisExceptionCallback &&exceptionCallback) mutable {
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
                drogon::internal::ScopedQueryDeadline guard(deadline);
                execCommandAsync(std::move(commandCallback),
                                 std::move(exceptionCallback),
                                 std::move(command),
                                 redisCoroVararg(args)...);
            });
    }
    internal::RedisTransactionAwaiter newTransactionCoro()
    {
        return internal::RedisTransactionAwaiter(this);
    }
#endif
};

class DROGON_EXPORT RedisTransaction : public RedisClient
{
  public:
    virtual void execute(RedisResultCallback &&resultCallback,
                         RedisExceptionCallback &&exceptionCallback) = 0;
    void executeWithDeadline(Deadline deadline,
                             RedisResultCallback &&resultCallback,
                             RedisExceptionCallback &&exceptionCallback)
    {
        if (drogon::internal::deadlineExpired(deadline))
        {
            if (exceptionCallback)
            {
                exceptionCallback(RedisException(
                    RedisErrorCode::kTimeout,
                    "Transaction deadline exceeded before EXEC"));
            }
            return;
        }
        drogon::internal::ScopedQueryDeadline guard(deadline);
        execute(std::move(resultCallback), std::move(exceptionCallback));
    }
#ifdef __cpp_impl_coroutine
    internal::RedisAwaiter executeCoro()
    {
        return internal::RedisAwaiter(
            [this](RedisResultCallback &&resultCallback,
                   RedisExceptionCallback &&exceptionCallback) {
                execute(std::move(resultCallback),
                        std::move(exceptionCallback));
            });
    }
    internal::RedisAwaiter executeCoro(Deadline deadline)
    {
        return internal::RedisAwaiter(
            [this, deadline](RedisResultCallback &&resultCallback,
                             RedisExceptionCallback &&exceptionCallback) {
                executeWithDeadline(deadline,
                                    std::move(resultCallback),
                                    std::move(exceptionCallback));
            });
    }
#endif
    void closeAll() override
    {
    }
};

using RedisClientPtr = std::shared_ptr<RedisClient>;
using RedisTransactionPtr = std::shared_ptr<RedisTransaction>;

#ifdef __cpp_impl_coroutine
inline void internal::RedisTransactionAwaiter::await_suspend(
    std::coroutine_handle<> handle)
{
    assert(client_ != nullptr);
    client_->newTransactionAsync(
        [this, handle](const std::shared_ptr<RedisTransaction> &transaction) {
            if (transaction == nullptr)
                setException(std::make_exception_ptr(RedisException(
                    RedisErrorCode::kTimeout,
                    "Timeout, no connection available for transaction")));
            else
                setValue(transaction);
            handle.resume();
        });
}
#endif
}
}
