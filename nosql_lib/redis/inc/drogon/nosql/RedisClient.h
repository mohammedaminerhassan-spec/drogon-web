#pragma once

#include <drogon/exports.h>
#include <drogon/orm/QueryDeadline.h>
#include <drogon/nosql/RedisResult.h>
#include <drogon/nosql/RedisException.h>
#include <drogon/nosql/RedisSubscriber.h>
#include <string>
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

// Convert a coroutine/sync template argument for forwarding into the
// variadic execCommandAsync format call: std::string and std::string_view
// objects must not pass through varargs (non-trivial types are UB there
// and clang rejects them); their character pointers are passed instead.
// The pointed-to storage is owned by the captured arguments and outlives
// the synchronous format+dispatch inside execCommandAsync.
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

// Escape an argv command into drogon's format mini-language with no varargs
// (each '%' doubled, elements joined by single spaces). Used by the
// sequential execCommandsBatch fallbacks. Limitation inherited from the
// format language: elements containing spaces split into multiple command
// arguments and elements containing NUL are truncated at the NUL; the
// pipelined overrides in RedisClientImpl/RedisClientLockFree and
// RedisTransactionImpl do not have these limitations.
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
        std::promise<Ret> prom;
        execCommandAsync(
            [&processFunc, &prom](const RedisResult &result) {
                try
                {
                    prom.set_value(processFunc(result));
                }
                catch (...)
                {
                    prom.set_exception(std::current_exception());
                }
            },
            [&prom](const RedisException &err) {
                prom.set_exception(std::make_exception_ptr(err));
            },
            command,
            redisCoroVararg(std::forward<Args>(args))...);

        return prom.get_future().get();
    }
    // Execute a batch of commands (argv per command, binary-safe).
    // Semantics: commands are submitted in order; resultCallback fires
    // per index (in order) as each reply arrives; the first reported
    // error fails that index via exceptionCallback and every later index
    // with the same error. An empty command list invokes no callbacks.
    // Execution-after-error differs by path (Phase-1 doc fix): the
    // pipelined RedisClientImpl/RedisClientLockFree paths send the whole
    // batch onto one connection before replies arrive, so commands after
    // a *runtime* Redis error reply MAY already have executed on the
    // server even though their indices report the error; only preset
    // errors detected before sending (empty/oversize command, queue-full
    // admission) guarantee later commands never execute. The sequential
    // default implementation (custom subclasses, RedisTransaction
    // fallback paths) chains execCommandAsync one reply at a time and
    // does guarantee later commands are not executed after the first
    // error; it uses formatRedisCommandLiteral(), inheriting its
    // documented limitations (spaces split, NUL truncation).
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
    // Lower (never raise) the pending/queued/command-size caps below the
    // library hard caps. A value of 0 selects the hard cap for that limit.
    // The default implementation ignores the request; the built-in clients
    // apply it to existing and future connections.
    virtual void setPendingLimits(size_t maxPendingCommands,
                                  size_t maxQueuedBytes,
                                  size_t maxCommandBytes)
    {
    }
    virtual std::shared_ptr<RedisSubscriber> newSubscriber() noexcept = 0;
    virtual std::shared_ptr<RedisTransaction> newTransaction() noexcept(
        false) = 0;
    virtual void newTransactionAsync(
        const std::function<void(const std::shared_ptr<RedisTransaction> &)>
            &callback) = 0;
    virtual void setTimeout(double timeout) = 0;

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
