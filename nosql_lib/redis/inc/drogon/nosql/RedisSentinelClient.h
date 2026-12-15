#pragma once

#include <drogon/nosql/RedisClient.h>
#include <drogon/nosql/RedisException.h>
#include <drogon/nosql/RedisResult.h>
#include <drogon/orm/QueryDeadline.h>
#include <trantor/net/InetAddress.h>
#include <trantor/utils/Logger.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{
class RedisSentinelClient
    : public std::enable_shared_from_this<RedisSentinelClient>
{
  public:
    static constexpr size_t kMaxPendingCommands = 100000;

    struct Options
    {
        Options();
        size_t connectionsPerMaster;
        std::string password;
        std::string username;
        std::string sentinelPassword;
        std::string sentinelUsername;
        double discoveryTimeoutSeconds;
        double commandTimeoutSeconds;
        // Periodic master re-discovery period in seconds; <= 0 disables
        // the background refresher (failover-shaped command errors and
        // on-demand refresh still trigger discovery).
        double rediscoveryPeriodSeconds;
    };
    using RefreshCallback =
        std::function<void(bool ok, const std::string &errorMessage)>;

    RedisSentinelClient(std::vector<trantor::InetAddress> sentinelNodes,
                        std::string masterName,
                        Options options = {})
        : sentinels_(std::move(sentinelNodes)),
          masterName_(std::move(masterName)),
          options_(std::move(options))
    {
        if (sentinels_.empty())
        {
            throw std::invalid_argument(
                "RedisSentinelClient requires at least one sentinel node");
        }
        if (masterName_.empty())
        {
            throw std::invalid_argument(
                "RedisSentinelClient requires a non-empty master name");
        }
    }

    ~RedisSentinelClient()
    {
        stopPeriodicRediscovery();
        try
        {
            closeAll();
        }
        catch (...)
        {
        }
    }

    RedisSentinelClient(const RedisSentinelClient &) = delete;
    RedisSentinelClient &operator=(const RedisSentinelClient &) = delete;
    static std::shared_ptr<RedisSentinelClient> newSentinelClient(
        std::vector<trantor::InetAddress> sentinelNodes,
        std::string masterName,
        Options options = {})
    {
        auto client = std::make_shared<RedisSentinelClient>(
            std::move(sentinelNodes),
            std::move(masterName),
            std::move(options));
        client->refreshAsync([](bool, const std::string &) {});
        client->startPeriodicRediscovery();
        return client;
    }
    static std::shared_ptr<RedisSentinelClient> newSentinelClient(
        const std::vector<std::string> &sentinelEndpoints,
        std::string masterName,
        Options options = {})
    {
        std::vector<trantor::InetAddress> sentinels;
        sentinels.reserve(sentinelEndpoints.size());
        for (const auto &endpoint : sentinelEndpoints)
        {
            sentinels.push_back(parseEndpoint(endpoint));
        }
        return newSentinelClient(std::move(sentinels),
                                 std::move(masterName),
                                 std::move(options));
    }
    static trantor::InetAddress parseEndpoint(const std::string &endpoint)
    {
        bool ipv6 = false;
        std::string host;
        std::string portText;
        if (!endpoint.empty() && endpoint.front() == '[')
        {
            const size_t close = endpoint.find(']');
            if (close == std::string::npos || close < 2 ||
                close + 1 >= endpoint.size() || endpoint[close + 1] != ':')
            {
                throw std::invalid_argument(
                    "malformed sentinel endpoint (expected [ipv6]:port): " +
                    endpoint);
            }
            host = endpoint.substr(1, close - 1);
            portText = endpoint.substr(close + 2);
            ipv6 = true;
        }
        else
        {
            const size_t colon = endpoint.rfind(':');
            if (colon == std::string::npos || colon == 0 ||
                colon + 1 >= endpoint.size())
            {
                throw std::invalid_argument(
                    "malformed sentinel endpoint (expected host:port): " +
                    endpoint);
            }
            host = endpoint.substr(0, colon);
            portText = endpoint.substr(colon + 1);
            ipv6 = host.find(':') != std::string::npos;
        }
        uint16_t port = 0;
        if (!parsePort(portText, port))
        {
            throw std::invalid_argument(
                "malformed port in sentinel endpoint: " + endpoint);
        }
        trantor::InetAddress addr{host, port, ipv6};
        if (addr.isUnspecified())
        {
            throw std::invalid_argument(
                "unparseable host in sentinel endpoint (IP literal "
                "required): " +
                endpoint);
        }
        return addr;
    }
    template <typename... Args>
    void execCommandAsync(RedisResultCallback &&resultCallback,
                          RedisExceptionCallback &&exceptionCallback,
                          std::string command,
                          Args &&...args)
    {
        execCommandAsyncWithDeadline(
            drogon::internal::currentQueryDeadline(),
            std::move(resultCallback),
            std::move(exceptionCallback),
            std::move(command),
            std::forward<Args>(args)...);
    }

    template <typename... Args>
    void execCommandAsyncWithDeadline(Deadline deadline,
                                      RedisResultCallback &&resultCallback,
                                      RedisExceptionCallback &&exceptionCallback,
                                      std::string command,
                                      Args &&...args)
    {
        auto state = makeState<Args...>(deadline,
                                        std::move(resultCallback),
                                        std::move(exceptionCallback),
                                        std::move(command),
                                        std::forward<Args>(args)...);
        routeState(state);
    }
    template <typename F, typename... Args>
    std::invoke_result_t<F, const RedisResult &> execCommandSync(
        F &&processFunc,
        const std::string &command,
        Args &&...args)
    {
        return execCommandSync(std::forward<F>(processFunc),
                               Deadline::none(),
                               command,
                               std::forward<Args>(args)...);
    }

    template <typename F, typename... Args>
    std::invoke_result_t<F, const RedisResult &> execCommandSync(
        F &&processFunc,
        Deadline deadline,
        const std::string &command,
        Args &&...args)
    {
        using Ret = std::invoke_result_t<F, const RedisResult &>;
        auto prom = std::make_shared<std::promise<Ret>>();
        auto fut = prom->get_future();
        execCommandAsyncWithDeadline(
            deadline,
            [&processFunc, prom](const RedisResult &result) {
                try
                {
                    prom->set_value(processFunc(result));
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
            std::forward<Args>(args)...);
        return fut.get();
    }

#ifdef __cpp_impl_coroutine
    template <typename... Args>
    internal::RedisAwaiter execCommandCoro(std::string command, Args... args)
    {
        return internal::RedisAwaiter(
            [this,
             command = std::move(command),
             args...](RedisResultCallback &&commandCallback,
                      RedisExceptionCallback &&exceptionCallback) mutable {
                execCommandAsync(std::move(commandCallback),
                                 std::move(exceptionCallback),
                                 std::move(command),
                                 args...);
            });
    }

    template <typename... Args>
    internal::RedisAwaiter execCommandCoro(Deadline deadline,
                                           std::string command,
                                           Args... args)
    {
        return internal::RedisAwaiter(
            [this,
             deadline,
             command = std::move(command),
             args...](RedisResultCallback &&commandCallback,
                      RedisExceptionCallback &&exceptionCallback) mutable {
                execCommandAsyncWithDeadline(deadline,
                                             std::move(commandCallback),
                                             std::move(exceptionCallback),
                                             std::move(command),
                                             args...);
            });
    }
#endif
    void refreshAsync(RefreshCallback callback)
    {
        bool kick = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            if (callback)
            {
                refreshWaiters_.push_back(std::move(callback));
            }
            if (!discoveryInFlight_)
            {
                discoveryInFlight_ = true;
                kick = true;
            }
        }
        if (kick)
        {
            attemptSentinel(0);
        }
    }
    bool refreshSync()
    {
        auto prom = std::make_shared<std::promise<bool>>();
        auto fut = prom->get_future();
        refreshAsync([prom](bool ok, const std::string &) {
            try
            {
                prom->set_value(ok);
            }
            catch (const std::future_error &)
            {
            }
        });
        return fut.get();
    }

    bool hasMaster() const noexcept
    {
        std::lock_guard<std::mutex> lock(masterMutex_);
        return static_cast<bool>(masterClient_);
    }
    std::string masterAddress() const
    {
        std::lock_guard<std::mutex> lock(masterMutex_);
        return masterAddress_;
    }
    RedisClientPtr masterClient() const
    {
        std::lock_guard<std::mutex> lock(masterMutex_);
        return masterClient_;
    }

    void setTimeout(double timeoutSeconds)
    {
        options_.commandTimeoutSeconds = timeoutSeconds;
        if (auto master = masterClient())
        {
            master->setTimeout(timeoutSeconds);
        }
    }

    void closeAll()
    {
        RedisClientPtr old;
        {
            std::lock_guard<std::mutex> lock(masterMutex_);
            old = std::move(masterClient_);
            masterClient_.reset();
            masterAddress_.clear();
        }
        if (old)
        {
            old->closeAll();
        }
    }

  private:
    template <typename... Args>
    struct CommandState
    {
        std::shared_ptr<RedisSentinelClient> self;
        std::string format;
        std::tuple<std::decay_t<Args>...> args;
        RedisResultCallback resultCallback;
        RedisExceptionCallback exceptionCallback;
        Deadline deadline;
        bool refreshKicked{false};
    };

    struct PendingItem
    {
        std::function<void()> retry;
        std::function<void(const RedisException &)> fail;
    };

    std::vector<trantor::InetAddress> sentinels_;
    std::string masterName_;
    Options options_;

    mutable std::mutex masterMutex_;
    RedisClientPtr masterClient_;
    std::string masterAddress_;

    std::mutex stateMutex_;
    std::vector<PendingItem> pending_;
    std::vector<RefreshCallback> refreshWaiters_;
    bool discoveryInFlight_{false};
    std::string discoveryLastError_;

    std::thread refreshThread_;
    std::mutex refreshThreadMutex_;
    std::condition_variable refreshThreadCv_;
    bool refreshThreadStop_{false};

    static bool parsePort(std::string_view text, uint16_t &port) noexcept
    {
        if (text.empty())
        {
            return false;
        }
        uint32_t value = 0;
        for (const char ch : text)
        {
            if (ch < '0' || ch > '9')
            {
                return false;
            }
            value = value * 10 + static_cast<uint32_t>(ch - '0');
            if (value > 65535)
            {
                return false;
            }
        }
        if (value == 0)
        {
            return false;
        }
        port = static_cast<uint16_t>(value);
        return true;
    }

    static bool isReadonlyError(std::string_view message) noexcept
    {
        return message.size() >= 8 &&
               message.substr(0, 8) == "READONLY";
    }

    template <typename... Args>
    std::shared_ptr<CommandState<Args...>> makeState(
        Deadline deadline,
        RedisResultCallback &&resultCallback,
        RedisExceptionCallback &&exceptionCallback,
        std::string command,
        Args &&...args)
    {
        auto state = std::make_shared<CommandState<Args...>>();
        state->self = shared_from_this();
        state->format = std::move(command);
        state->args = std::tuple<std::decay_t<Args>...>{std::forward<Args>(
            args)...};
        state->resultCallback = std::move(resultCallback);
        state->exceptionCallback = std::move(exceptionCallback);
        state->deadline = deadline;
        return state;
    }

    template <typename... Args>
    static void deliverError(const std::shared_ptr<CommandState<Args...>> &state,
                             RedisErrorCode code,
                             const std::string &message)
    {
        if (state->exceptionCallback)
        {
            state->exceptionCallback(RedisException(code, message));
        }
    }

    template <typename... Args>
    void routeState(const std::shared_ptr<CommandState<Args...>> &state)
    {
        if (drogon::internal::deadlineExpired(state->deadline))
        {
            deliverError(state, RedisErrorCode::kTimeout,
                         "Command deadline exceeded before dispatch");
            return;
        }
        RedisClientPtr master;
        {
            std::lock_guard<std::mutex> lock(masterMutex_);
            master = masterClient_;
        }
        if (master)
        {
            sendToMaster(state, master);
            return;
        }
        queuePending(state);
    }

    template <typename... Args>
    void queuePending(const std::shared_ptr<CommandState<Args...>> &state)
    {
        PendingItem item;
        item.retry = [state]() { state->self->template routeState<Args...>(state); };
        item.fail = [state](const RedisException &error) {
            if (state->exceptionCallback)
            {
                state->exceptionCallback(error);
            }
        };
        bool kick = false;
        bool rejected = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            if (pending_.size() >= kMaxPendingCommands)
            {
                rejected = true;
            }
            else
            {
                pending_.push_back(std::move(item));
                if (!discoveryInFlight_)
                {
                    discoveryInFlight_ = true;
                    kick = true;
                }
            }
        }
        if (rejected)
        {
            deliverError(state,
                         RedisErrorCode::kQueueFull,
                         "redis sentinel pending queue is full");
            return;
        }
        if (kick)
        {
            attemptSentinel(0);
        }
    }

    template <typename... Args>
    void sendToMaster(const std::shared_ptr<CommandState<Args...>> &state,
                      const RedisClientPtr &master)
    {
        if (drogon::internal::deadlineExpired(state->deadline))
        {
            deliverError(state, RedisErrorCode::kTimeout,
                         "Command deadline exceeded before dispatch");
            return;
        }
        sendToMasterImpl(state,
                         master,
                         std::make_index_sequence<sizeof...(Args)>{});
    }

    template <typename... Args, size_t... I>
    void sendToMasterImpl(const std::shared_ptr<CommandState<Args...>> &state,
                          const RedisClientPtr &master,
                          std::index_sequence<I...>)
    {
        master->execCommandAsyncWithDeadline(
            state->deadline,
            [state](const RedisResult &result) {
                if (state->resultCallback)
                {
                    state->resultCallback(result);
                }
            },
            [state](const RedisException &error) {
                state->self->template handleMasterError<Args...>(state,
                                                                  error);
            },
            state->format,
            std::get<I>(state->args)...);
    }
    template <typename... Args>
    void handleMasterError(const std::shared_ptr<CommandState<Args...>> &state,
                           const RedisException &error)
    {
        const char *what = error.what();
        const bool readonly =
            what != nullptr && isReadonlyError(std::string_view{what});
        if (!state->refreshKicked && readonly)
        {
            // READONLY means the demoted master definitely did not apply
            // the command, so retrying once against the rediscovered
            // master is safe (no duplicate-application risk).
            state->refreshKicked = true;
            refreshAsync([state, error](bool ok, const std::string &) {
                if (ok)
                {
                    state->self->template routeState<Args...>(state);
                }
                else if (state->exceptionCallback)
                {
                    state->exceptionCallback(error);
                }
            });
            return;
        }
        if (!state->refreshKicked &&
            error.code() == RedisErrorCode::kConnectionBroken)
        {
            state->refreshKicked = true;
            refreshAsync([](bool, const std::string &) {});
        }
        if (state->exceptionCallback)
        {
            state->exceptionCallback(error);
        }
    }

    void startPeriodicRediscovery()
    {
        if (options_.rediscoveryPeriodSeconds <= 0.0 ||
            refreshThread_.joinable())
        {
            return;
        }
        const double periodSeconds = options_.rediscoveryPeriodSeconds;
        std::weak_ptr<RedisSentinelClient> weakSelf = weak_from_this();
        try
        {
            refreshThread_ = std::thread([this, weakSelf, periodSeconds]() {
                while (true)
                {
                    {
                        std::unique_lock<std::mutex> lock(
                            refreshThreadMutex_);
                        if (refreshThreadStop_)
                        {
                            return;
                        }
                        refreshThreadCv_.wait_for(
                            lock,
                            std::chrono::duration<double>(periodSeconds),
                            [this]() { return refreshThreadStop_; });
                        if (refreshThreadStop_)
                        {
                            return;
                        }
                    }
                    auto self = weakSelf.lock();
                    if (!self)
                    {
                        return;
                    }
                    self->refreshAsync(
                        [](bool ok, const std::string &error) {
                            if (!ok)
                            {
                                LOG_WARN
                                    << "RedisSentinelClient: periodic "
                                       "master rediscovery failed: "
                                    << error;
                            }
                        });
                }
            });
        }
        catch (...)
        {
            LOG_ERROR << "RedisSentinelClient: failed to start periodic "
                         "rediscovery thread";
        }
    }

    void stopPeriodicRediscovery()
    {
        {
            std::lock_guard<std::mutex> lock(refreshThreadMutex_);
            refreshThreadStop_ = true;
        }
        refreshThreadCv_.notify_all();
        if (refreshThread_.joinable())
        {
            refreshThread_.join();
        }
    }

    void recordDiscoveryError(const std::string &message)
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        discoveryLastError_ = message;
    }

    void attemptSentinel(size_t sentinelIndex)
    {
        if (sentinelIndex >= sentinels_.size())
        {
            std::string error;
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                error = discoveryLastError_;
            }
            if (error.empty())
            {
                error = "no sentinel answered SENTINEL "
                        "get-master-addr-by-name";
            }
            finishDiscovery(false, error);
            return;
        }
        auto sentinelClient = RedisClient::newRedisClient(
            sentinels_[sentinelIndex],
            1,
            options_.sentinelPassword,
            0,
            options_.sentinelUsername);
        sentinelClient->setTimeout(options_.discoveryTimeoutSeconds);
        Deadline deadline = options_.discoveryTimeoutSeconds > 0.0
                                ? Deadline::after(
                                      std::chrono::duration_cast<
                                          std::chrono::milliseconds>(
                                          std::chrono::duration<double>(
                                              options_
                                                  .discoveryTimeoutSeconds)))
                                : Deadline::none();
        std::weak_ptr<RedisSentinelClient> weakSelf = weak_from_this();
        sentinelClient->execCommandAsyncWithDeadline(
            deadline,
            [weakSelf, sentinelIndex, sentinelClient](
                const RedisResult &result) mutable {
                auto self = weakSelf.lock();
                if (!self)
                {
                    sentinelClient->closeAll();
                    return;
                }
                std::string ip;
                uint16_t port = 0;
                std::string error;
                if (parseMasterReply(result, ip, port, error) &&
                    self->installMaster(ip, port))
                {
                    sentinelClient->closeAll();
                    self->finishDiscovery(true, std::string{});
                }
                else
                {
                    sentinelClient->closeAll();
                    if (!error.empty())
                    {
                        self->recordDiscoveryError(error);
                    }
                    self->attemptSentinel(sentinelIndex + 1);
                }
            },
            [weakSelf, sentinelIndex, sentinelClient](
                const RedisException &error) mutable {
                sentinelClient->closeAll();
                auto self = weakSelf.lock();
                if (!self)
                {
                    return;
                }
                self->recordDiscoveryError(error.what() != nullptr
                                               ? error.what()
                                               : "sentinel query failed");
                self->attemptSentinel(sentinelIndex + 1);
            },
            "SENTINEL get-master-addr-by-name %s",
            masterName_.c_str());
    }
    static bool parseMasterReply(const RedisResult &reply,
                                 std::string &ip,
                                 uint16_t &port,
                                 std::string &error)
    {
        try
        {
            if (reply.type() != RedisResultType::kArray)
            {
                error = "SENTINEL reply is not an array";
                return false;
            }
            if (reply.arraySize() < 2)
            {
                error = "SENTINEL reply has fewer than 2 elements";
                return false;
            }
            if (reply.arrayElement(0).type() != RedisResultType::kString &&
                reply.arrayElement(0).type() != RedisResultType::kStatus)
            {
                error = "SENTINEL reply ip is not a string";
                return false;
            }
            ip = reply.arrayElement(0).asString();
            if (reply.arrayElement(1).type() == RedisResultType::kInteger)
            {
                const long long value = reply.arrayElement(1).asInteger();
                if (value <= 0 || value > 65535)
                {
                    error = "SENTINEL reply port out of range";
                    return false;
                }
                port = static_cast<uint16_t>(value);
            }
            else if (!parsePort(reply.arrayElement(1).asStringView(), port))
            {
                error = "SENTINEL reply port is not a number";
                return false;
            }
            return !ip.empty();
        }
        catch (const RedisException &e)
        {
            error = e.what() != nullptr ? e.what()
                                        : "malformed SENTINEL reply";
            return false;
        }
    }

    bool installMaster(const std::string &ip, uint16_t port)
    {
        const bool ipv6 = ip.find(':') != std::string::npos;
        trantor::InetAddress addr{ip, port, ipv6};
        if (addr.isUnspecified())
        {
            recordDiscoveryError("SENTINEL returned an unparseable master "
                                 "address: " +
                                 ip);
            return false;
        }
        auto master = RedisClient::newRedisClient(
            addr,
            options_.connectionsPerMaster,
            options_.password,
            0,
            options_.username);
        if (options_.commandTimeoutSeconds > 0.0)
        {
            master->setTimeout(options_.commandTimeoutSeconds);
        }
        RedisClientPtr oldMaster;
        {
            std::lock_guard<std::mutex> lock(masterMutex_);
            oldMaster = std::move(masterClient_);
            masterClient_ = master;
            masterAddress_ = ip + ":" + std::to_string(port);
        }
        if (oldMaster)
        {
            oldMaster->closeAll();
        }
        return true;
    }

    void finishDiscovery(bool ok, const std::string &error)
    {
        std::vector<RefreshCallback> waiters;
        std::vector<PendingItem> pending;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            discoveryInFlight_ = false;
            waiters.swap(refreshWaiters_);
            pending.swap(pending_);
        }
        for (auto &waiter : waiters)
        {
            if (waiter)
            {
                waiter(ok, ok ? std::string{} : error);
            }
        }
        if (ok)
        {
            for (auto &item : pending)
            {
                if (item.retry)
                {
                    item.retry();
                }
            }
        }
        else
        {
            const RedisException failure(
                RedisErrorCode::kConnectionBroken,
                "sentinel master discovery failed: " + error);
            for (auto &item : pending)
            {
                if (item.fail)
                {
                    item.fail(failure);
                }
            }
        }
    }
};

inline RedisSentinelClient::Options::Options()
    : connectionsPerMaster(1),
      discoveryTimeoutSeconds(5.0),
      commandTimeoutSeconds(-1.0),
      rediscoveryPeriodSeconds(30.0)
{
}

}
}
