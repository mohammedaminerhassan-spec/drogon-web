#pragma once

#include <drogon/nosql/RedisClient.h>
#include <drogon/nosql/RedisException.h>
#include <drogon/nosql/RedisResult.h>
#include <drogon/orm/QueryDeadline.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/utils/Logger.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace drogon
{
namespace nosql
{
class RedisClusterClient
    : public std::enable_shared_from_this<RedisClusterClient>
{
  public:
    static constexpr size_t kSlotCount = 16384;
    static constexpr size_t kDefaultMaxRedirects = 5;
    static constexpr size_t kMaxPendingCommands = 100000;
    // Bound on the number of distinct ASK-redirect node clients kept alive
    // (see askNodes_). ASK targets get dedicated single-connection clients
    // because ASKING is a per-connection flag; the map is bounded by the
    // number of distinct node addresses ever seen in an ASK redirect.
    static constexpr size_t kMaxAskNodes = 1024;

    struct Options
    {
        Options();
        size_t connectionsPerNode;
        std::string password;
        std::string username;
        double commandTimeoutSeconds;
        size_t maxRedirects;
        double slotsRefreshTimeoutSeconds;
        double slotsRefreshPeriodSeconds;
        // Caps forwarded to every node client (per-connection defaults;
        // see RedisClient::setPendingLimits). 0 selects the library hard
        // cap for that limit; larger values clamp down to it.
        size_t maxPendingCommands{10000};
        size_t maxQueuedBytes{16 * 1024 * 1024};
        size_t maxCommandBytes{64 * 1024 * 1024};
        // Byte budget for the cluster-level pending queue (commands queued
        // while slot discovery is in flight / down). The count bound above
        // alone retained up to kMaxPendingCommands * maxCommandBytes (each
        // queued command may be up to maxCommandBytes) — terabytes in the
        // worst case. 0 disables the byte budget (count bound only); the
        // first command is always accepted so a single oversized command
        // is not rejected before the queue has anything in it.
        size_t maxPendingBytes{64 * 1024 * 1024};
    };
    using RefreshCallback =
        std::function<void(bool ok, const std::string &errorMessage)>;
    static uint16_t crc16(std::string_view data) noexcept
    {
        uint16_t crc = 0;
        for (const char ch : data)
        {
            const auto byte = static_cast<unsigned char>(ch);
            const size_t idx = static_cast<size_t>((crc >> 8) ^ byte) & 0xFF;
            crc = static_cast<uint16_t>((crc << 8) ^ crcTable().values[idx]);
        }
        return crc;
    }
    static uint16_t keySlot(std::string_view key) noexcept
    {
        std::string_view hashed = key;
        const size_t open = key.find('{');
        if (open != std::string_view::npos)
        {
            const size_t close = key.find('}', open + 1);
            if (close != std::string_view::npos && close > open + 1)
            {
                hashed = key.substr(open + 1, close - open - 1);
            }
        }
        return static_cast<uint16_t>(crc16(hashed) % kSlotCount);
    }
    static ultrantor::InetAddress parseEndpoint(const std::string &endpoint)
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
                    "malformed cluster endpoint (expected [ipv6]:port): " +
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
                    "malformed cluster endpoint (expected host:port): " +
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
                "malformed port in cluster endpoint: " + endpoint);
        }
        ultrantor::InetAddress addr{host, port, ipv6};
        if (addr.isUnspecified())
        {
            throw std::invalid_argument(
                "unparseable host in cluster endpoint (IP literal "
                "required): " +
                endpoint);
        }
        return addr;
    }

    explicit RedisClusterClient(std::vector<ultrantor::InetAddress> seedNodes,
                                Options options = {})
        : seeds_(std::move(seedNodes)), options_(std::move(options))
    {
        if (seeds_.empty())
        {
            throw std::invalid_argument(
                "RedisClusterClient requires at least one seed node");
        }
        slots_ =
            std::make_unique<std::array<RedisClientPtr, kSlotCount>>();
        for (const auto &seed : seeds_)
        {
            (void)getOrCreateNodeByAddr(seed);
        }
    }

    ~RedisClusterClient()
    {
        stopPeriodicRefresh();
        try
        {
            closeAll();
        }
        catch (...)
        {
        }
    }

    RedisClusterClient(const RedisClusterClient &) = delete;
    RedisClusterClient &operator=(const RedisClusterClient &) = delete;
    static std::shared_ptr<RedisClusterClient> newClusterClient(
        std::vector<ultrantor::InetAddress> seedNodes, Options options = {})
    {
        auto client = std::make_shared<RedisClusterClient>(
            std::move(seedNodes), std::move(options));
        client->refreshSlotsAsync(
            [](bool, const std::string &) {});
        client->startPeriodicRefresh();
        return client;
    }
    static std::shared_ptr<RedisClusterClient> newClusterClient(
        const std::vector<std::string> &seedEndpoints, Options options = {})
    {
        std::vector<ultrantor::InetAddress> seeds;
        seeds.reserve(seedEndpoints.size());
        for (const auto &endpoint : seedEndpoints)
        {
            seeds.push_back(parseEndpoint(endpoint));
        }
        return newClusterClient(std::move(seeds), std::move(options));
    }
    template <typename... Args>
    void execCommandOnKey(std::string_view key,
                          RedisResultCallback &&resultCallback,
                          RedisExceptionCallback &&exceptionCallback,
                          std::string command,
                          Args &&...args)
    {
        execCommandOnKeyWithDeadline(drogon::internal::currentQueryDeadline(),
                                     key,
                                     std::move(resultCallback),
                                     std::move(exceptionCallback),
                                     std::move(command),
                                     std::forward<Args>(args)...);
    }

    template <typename... Args>
    void execCommandOnKeyWithDeadline(Deadline deadline,
                                      std::string_view key,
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
        state->slot = keySlot(key);
        state->hasSlot = true;
        routeState(state);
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
        state->hasSlot = false;
        routeState(state);
    }
    template <typename... Args>
    void execCommandOnKeys(const std::vector<std::string_view> &keys,
                           RedisResultCallback &&resultCallback,
                           RedisExceptionCallback &&exceptionCallback,
                           std::string command,
                           Args &&...args)
    {
        execCommandOnKeysWithDeadline(drogon::internal::currentQueryDeadline(),
                                      keys,
                                      std::move(resultCallback),
                                      std::move(exceptionCallback),
                                      std::move(command),
                                      std::forward<Args>(args)...);
    }

    template <typename... Args>
    void execCommandOnKeysWithDeadline(
        Deadline deadline,
        const std::vector<std::string_view> &keys,
        RedisResultCallback &&resultCallback,
        RedisExceptionCallback &&exceptionCallback,
        std::string command,
        Args &&...args)
    {
        if (keys.empty())
        {
            replyError(exceptionCallback,
                       RedisErrorCode::kRedisError,
                       "CROSSSLOT multi-key command requires at least "
                       "one key");
            return;
        }
        const uint16_t slot = keySlot(keys.front());
        for (size_t i = 1; i < keys.size(); ++i)
        {
            if (keySlot(keys[i]) != slot)
            {
                replyError(exceptionCallback,
                           RedisErrorCode::kRedisError,
                           "CROSSSLOT Keys in request don't hash to the "
                           "same slot");
                return;
            }
        }
        auto state = makeState<Args...>(deadline,
                                        std::move(resultCallback),
                                        std::move(exceptionCallback),
                                        std::move(command),
                                        std::forward<Args>(args)...);
        state->slot = slot;
        state->hasSlot = true;
        routeState(state);
    }
    void execCommandsBatch(
        const std::vector<std::vector<std::string>> &commands,
        RedisBatchResultCallback &&resultCallback,
        RedisBatchExceptionCallback &&exceptionCallback)
    {
        struct SeqState
        {
            std::shared_ptr<RedisClusterClient> self;
            std::vector<std::vector<std::string>> commands;
            RedisBatchResultCallback resultCallback;
            RedisBatchExceptionCallback exceptionCallback;
            std::function<void(size_t)> step;
        };
        auto state = std::make_shared<SeqState>();
        state->self = shared_from_this();
        state->commands = commands;
        state->resultCallback = std::move(resultCallback);
        state->exceptionCallback = std::move(exceptionCallback);
        state->step = [state](size_t index) {
            if (index >= state->commands.size())
            {
                state->step = nullptr;
                return;
            }
            state->self->execCommandAsync(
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
                        for (size_t j = index;
                             j < state->commands.size();
                             ++j)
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

    template <typename F, typename... Args>
    std::invoke_result_t<F, const RedisResult &> execCommandOnKeySync(
        F &&processFunc,
        std::string_view key,
        const std::string &command,
        Args &&...args)
    {
        return execCommandOnKeySync(std::forward<F>(processFunc),
                                    Deadline::none(),
                                    key,
                                    command,
                                    std::forward<Args>(args)...);
    }

    template <typename F, typename... Args>
    std::invoke_result_t<F, const RedisResult &> execCommandOnKeySync(
        F &&processFunc,
        Deadline deadline,
        std::string_view key,
        const std::string &command,
        Args &&...args)
    {
        using Ret = std::invoke_result_t<F, const RedisResult &>;
        auto prom = std::make_shared<std::promise<Ret>>();
        auto fut = prom->get_future();
        execCommandOnKeyWithDeadline(
            deadline,
            key,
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
    internal::RedisAwaiter execCommandOnKeyCoro(std::string key,
                                                std::string command,
                                                Args... args)
    {
        return internal::RedisAwaiter(
            [this,
             key = std::move(key),
             command = std::move(command),
             args...](RedisResultCallback &&commandCallback,
                      RedisExceptionCallback &&exceptionCallback) mutable {
                execCommandOnKey(key,
                                 std::move(commandCallback),
                                 std::move(exceptionCallback),
                                 std::move(command),
                                 args...);
            });
    }

    template <typename... Args>
    internal::RedisAwaiter execCommandOnKeyCoro(Deadline deadline,
                                                std::string key,
                                                std::string command,
                                                Args... args)
    {
        return internal::RedisAwaiter(
            [this,
             deadline,
             key = std::move(key),
             command = std::move(command),
             args...](RedisResultCallback &&commandCallback,
                      RedisExceptionCallback &&exceptionCallback) mutable {
                execCommandOnKeyWithDeadline(deadline,
                                             key,
                                             std::move(commandCallback),
                                             std::move(exceptionCallback),
                                             std::move(command),
                                             args...);
            });
    }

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
    void refreshSlotsAsync(RefreshCallback callback)
    {
        bool kick = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            if (callback)
            {
                refreshWaiters_.push_back(std::move(callback));
            }
            if (!refreshInFlight_)
            {
                refreshInFlight_ = true;
                kick = true;
            }
        }
        if (kick)
        {
            attemptRefreshSeed(0);
        }
    }
    bool refreshSlotsSync()
    {
        auto prom = std::make_shared<std::promise<bool>>();
        auto fut = prom->get_future();
        refreshSlotsAsync([prom](bool ok, const std::string &) {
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

    bool slotsReady() const noexcept
    {
        return slotsReady_.load();
    }

    size_t knownNodeCount() const
    {
        std::lock_guard<std::mutex> lock(nodesMutex_);
        return nodes_.size();
    }
    RedisClientPtr nodeForKey(std::string_view key) const
    {
        return lookupSlot(keySlot(key));
    }

    void setTimeout(double timeoutSeconds)
    {
        options_.commandTimeoutSeconds = timeoutSeconds;
        std::vector<RedisClientPtr> clients;
        {
            std::lock_guard<std::mutex> lock(nodesMutex_);
            clients.reserve(nodes_.size());
            for (const auto &entry : nodes_)
            {
                clients.push_back(entry.second);
            }
        }
        for (const auto &client : clients)
        {
            client->setTimeout(timeoutSeconds);
        }
    }

    void setPendingLimits(size_t maxPendingCommands,
                          size_t maxQueuedBytes,
                          size_t maxCommandBytes)
    {
        options_.maxPendingCommands = maxPendingCommands;
        options_.maxQueuedBytes = maxQueuedBytes;
        options_.maxCommandBytes = maxCommandBytes;
        std::vector<RedisClientPtr> clients;
        {
            std::lock_guard<std::mutex> lock(nodesMutex_);
            clients.reserve(nodes_.size());
            for (const auto &entry : nodes_)
            {
                clients.push_back(entry.second);
            }
        }
        for (const auto &client : clients)
        {
            client->setPendingLimits(maxPendingCommands,
                                     maxQueuedBytes,
                                     maxCommandBytes);
        }
    }

    void closeAll()
    {
        slotsReady_.store(false);
        std::vector<RedisClientPtr> clients;
        {
            std::lock_guard<std::mutex> lock(nodesMutex_);
            clients.reserve(nodes_.size() + askNodes_.size());
            for (const auto &entry : nodes_)
            {
                clients.push_back(entry.second);
            }
            for (const auto &entry : askNodes_)
            {
                clients.push_back(entry.second);
            }
        }
        for (const auto &client : clients)
        {
            client->closeAll();
        }
    }

  private:
    struct CrcTable
    {
        uint16_t values[256];
        constexpr CrcTable()
        {
            for (uint32_t i = 0; i < 256; ++i)
            {
                uint16_t crc = static_cast<uint16_t>(i << 8);
                for (int bit = 0; bit < 8; ++bit)
                {
                    crc = (crc & 0x8000) != 0
                              ? static_cast<uint16_t>((crc << 1) ^ 0x1021)
                              : static_cast<uint16_t>(crc << 1);
                }
                values[i] = crc;
            }
        }
    };
    static const CrcTable &crcTable()
    {
        static constexpr CrcTable table{};
        return table;
    }

    struct Redirect
    {
        bool isAsk{false};
        uint16_t slot{0};
        std::string_view host;
        uint16_t port{0};
        bool ipv6{false};
    };

    template <typename T>
    using StoredRedisArg_t = std::conditional_t<
        std::is_same_v<std::decay_t<T>, std::string_view> ||
            std::is_same_v<std::decay_t<T>, std::string> ||
            std::is_same_v<std::decay_t<T>, const char *> ||
            std::is_same_v<std::decay_t<T>, char *>,
        std::string,
        std::decay_t<T>>;

    template <typename T>
    static StoredRedisArg_t<T> storedRedisArg(T &&arg)
    {
        using Stored = StoredRedisArg_t<T>;
        if constexpr (std::is_same_v<Stored, std::string>)
        {
            using Decayed = std::decay_t<T>;
            if constexpr (std::is_same_v<Decayed, std::string_view>)
            {
                return arg.empty()
                           ? std::string{}
                           : std::string{arg.data(), arg.size()};
            }
            else if constexpr (std::is_same_v<Decayed, std::string>)
            {
                return std::string(arg);
            }
            else
            {
                return arg ? std::string{arg} : std::string{};
            }
        }
        else
        {
            return Stored(std::forward<T>(arg));
        }
    }

    template <typename... Args>
    struct CommandState
    {
        std::shared_ptr<RedisClusterClient> self;
        std::string format;
        std::tuple<StoredRedisArg_t<Args>...> args;
        RedisResultCallback resultCallback;
        RedisExceptionCallback exceptionCallback;
        Deadline deadline;
        size_t redirectsUsed{0};
        uint16_t slot{0};
        bool hasSlot{false};

        // Rough serialized size used for the pending-queue byte budget:
        // format text + one byte per string argument (NUL-terminated
        // worst case) + sizeof() per arithmetic argument, plus a small
        // per-command framing allowance. Estimate only — the authoritative
        // per-command cap is still enforced at send time.
        size_t estimatedBytes() const
        {
            size_t total = format.size() + 16;
            sumArgBytes(total, std::make_index_sequence<sizeof...(Args)>{});
            return total;
        }

      private:
        template <size_t... I>
        void sumArgBytes(size_t &total, std::index_sequence<I...>) const
        {
            (addArgBytes(total, std::get<I>(args)), ...);
        }
        template <typename T>
        static void addArgBytes(size_t &total, const T &arg)
        {
            if constexpr (std::is_same_v<std::decay_t<T>, std::string>)
            {
                total += arg.size() + 1;
            }
            else
            {
                total += sizeof(std::decay_t<T>);
            }
        }
    };

    struct PendingItem
    {
        std::function<void()> retry;
        std::function<void(const RedisException &)> fail;
    };

    std::vector<ultrantor::InetAddress> seeds_;
    Options options_;

    mutable std::shared_mutex slotsMutex_;
    std::unique_ptr<std::array<RedisClientPtr, kSlotCount>> slots_;
    std::atomic<bool> slotsReady_{false};

    mutable std::mutex nodesMutex_;
    std::unordered_map<std::string, RedisClientPtr> nodes_;
    // Dedicated single-connection clients for ASK redirects. ASKING is a
    // per-connection flag that only applies to the NEXT command on THAT
    // connection: with connectionsPerNode > 1 the two execCommandAsync
    // calls (ASKING, then the redirected command) round-robin across
    // different connections and the redirect deterministically fails.
    // ASK targets therefore get their own connectionsPerNode==1 client so
    // ASKING and the command always land on the same connection. Bounded
    // by kMaxAskNodes; closed by closeAll().
    std::unordered_map<std::string, RedisClientPtr> askNodes_;

    std::mutex stateMutex_;
    std::vector<PendingItem> pending_;
    // Estimated bytes held by pending_ (see Options::maxPendingBytes);
    // guarded by stateMutex_ together with pending_.
    size_t pendingBytes_{0};
    std::vector<RefreshCallback> refreshWaiters_;
    bool refreshInFlight_{false};
    std::string refreshLastError_;

    std::thread refreshThread_;
    std::mutex refreshThreadMutex_;
    std::condition_variable refreshThreadCv_;
    bool refreshThreadStop_{false};

    static void replyError(RedisExceptionCallback &callback,
                           RedisErrorCode code,
                           const std::string &message)
    {
        if (callback)
        {
            callback(RedisException(code, message));
        }
    }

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

    static bool makeInetAddress(std::string_view ip,
                                uint16_t port,
                                bool ipv6,
                                ultrantor::InetAddress &addr)
    {
        if (ip.empty() || port == 0)
        {
            return false;
        }
        addr = ultrantor::InetAddress{
            std::string{ip.data(), ip.size()}, port, ipv6};
        return !addr.isUnspecified();
    }

    static bool startsWith(std::string_view text,
                           std::string_view prefix) noexcept
    {
        return text.size() >= prefix.size() &&
               text.substr(0, prefix.size()) == prefix;
    }
    static bool parseRedirect(std::string_view message,
                              Redirect &out) noexcept
    {
        size_t pos = 0;
        if (startsWith(message, "MOVED "))
        {
            out.isAsk = false;
            pos = 6;
        }
        else if (startsWith(message, "ASK "))
        {
            out.isAsk = true;
            pos = 4;
        }
        else
        {
            return false;
        }
        uint32_t slot = 0;
        bool anyDigit = false;
        while (pos < message.size() && message[pos] >= '0' &&
               message[pos] <= '9')
        {
            anyDigit = true;
            slot = slot * 10 + static_cast<uint32_t>(message[pos] - '0');
            if (slot >= kSlotCount)
            {
                return false;
            }
            ++pos;
        }
        if (!anyDigit || pos >= message.size() || message[pos] != ' ')
        {
            return false;
        }
        ++pos;
        const std::string_view target = message.substr(pos);
        if (target.empty())
        {
            return false;
        }
        std::string_view host;
        std::string_view portText;
        bool ipv6 = false;
        if (target.front() == '[')
        {
            const size_t close = target.find(']');
            if (close == std::string_view::npos || close < 2 ||
                close + 1 >= target.size() || target[close + 1] != ':')
            {
                return false;
            }
            host = target.substr(1, close - 1);
            portText = target.substr(close + 2);
            ipv6 = true;
        }
        else
        {
            const size_t colon = target.rfind(':');
            if (colon == std::string_view::npos || colon == 0 ||
                colon + 1 >= target.size())
            {
                return false;
            }
            host = target.substr(0, colon);
            portText = target.substr(colon + 1);
            ipv6 = host.find(':') != std::string_view::npos;
        }
        uint16_t port = 0;
        if (host.empty() || !parsePort(portText, port))
        {
            return false;
        }
        out.slot = static_cast<uint16_t>(slot);
        out.host = host;
        out.port = port;
        out.ipv6 = ipv6;
        return true;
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
        state->args = std::tuple<StoredRedisArg_t<Args>...>{
            storedRedisArg(std::forward<Args>(args))...};
        state->resultCallback = std::move(resultCallback);
        state->exceptionCallback = std::move(exceptionCallback);
        state->deadline = deadline;
        return state;
    }

    RedisClientPtr lookupSlot(uint16_t slot) const
    {
        std::shared_lock<std::shared_mutex> lock(slotsMutex_);
        return (*slots_)[slot];
    }

    RedisClientPtr anyKnownNode() const
    {
        if (auto node = lookupSlot(0))
        {
            return node;
        }
        std::lock_guard<std::mutex> lock(nodesMutex_);
        if (!nodes_.empty())
        {
            return nodes_.begin()->second;
        }
        return nullptr;
    }

    void updateSlot(uint16_t slot, const RedisClientPtr &node)
    {
        std::unique_lock<std::shared_mutex> lock(slotsMutex_);
        (*slots_)[slot] = node;
    }

    RedisClientPtr getOrCreateNodeByAddr(const ultrantor::InetAddress &addr)
    {
        const bool ipv6 = addr.isIpV6();
        const std::string ip = addr.toIp();
        return getOrCreateNode(ip, addr.toPort(), ipv6);
    }
    RedisClientPtr getOrCreateNode(std::string_view ip,
                                   uint16_t port,
                                   bool ipv6)
    {
        ultrantor::InetAddress addr;
        if (!makeInetAddress(ip, port, ipv6, addr))
        {
            LOG_WARN << "RedisClusterClient: ignoring unparseable node "
                        "address "
                     << ip << ":" << port;
            return nullptr;
        }
        std::string key;
        key.reserve(ip.size() + 6);
        key.append(ip.data(), ip.size());
        key.push_back(':');
        char portBuf[8];
        const int portLen = std::snprintf(portBuf,
                                          sizeof(portBuf),
                                          "%u",
                                          static_cast<unsigned>(port));
        if (portLen > 0)
        {
            key.append(portBuf, static_cast<size_t>(portLen));
        }
        {
            std::lock_guard<std::mutex> lock(nodesMutex_);
            const auto found = nodes_.find(key);
            if (found != nodes_.end())
            {
                return found->second;
            }
        }
        auto created = RedisClient::newRedisClient(
            addr, options_.connectionsPerNode, options_.password, 0,
            options_.username);
        if (options_.commandTimeoutSeconds > 0.0)
        {
            created->setTimeout(options_.commandTimeoutSeconds);
        }
        created->setPendingLimits(options_.maxPendingCommands,
                                  options_.maxQueuedBytes,
                                  options_.maxCommandBytes);
        std::lock_guard<std::mutex> lock(nodesMutex_);
        const auto inserted =
            nodes_.emplace(std::move(key), created).first;
        return inserted->second;
    }

    static std::string nodeKeyOf(std::string_view ip, uint16_t port)
    {
        std::string key;
        key.reserve(ip.size() + 6);
        key.append(ip.data(), ip.size());
        key.push_back(':');
        char portBuf[8];
        const int portLen = std::snprintf(portBuf,
                                          sizeof(portBuf),
                                          "%u",
                                          static_cast<unsigned>(port));
        if (portLen > 0)
        {
            key.append(portBuf, static_cast<size_t>(portLen));
        }
        return key;
    }

    // Dedicated single-connection client for an ASK redirect target (see
    // askNodes_). ASKING only applies to the next command on the SAME
    // connection, so the ASKING primer and the redirected command must
    // share one connection; a connectionsPerNode==1 client guarantees
    // that regardless of the user's node-client configuration. Returns
    // nullptr for unparseable addresses or when the bounded cache is full
    // (the caller then fails the command with the original redirect
    // error rather than growing the cache without bound).
    RedisClientPtr getOrCreateAskNode(std::string_view ip,
                                      uint16_t port,
                                      bool ipv6)
    {
        ultrantor::InetAddress addr;
        if (!makeInetAddress(ip, port, ipv6, addr))
        {
            LOG_WARN << "RedisClusterClient: ignoring unparseable ASK node "
                        "address "
                     << ip << ":" << port;
            return nullptr;
        }
        const std::string key = nodeKeyOf(ip, port);
        {
            std::lock_guard<std::mutex> lock(nodesMutex_);
            const auto found = askNodes_.find(key);
            if (found != askNodes_.end())
            {
                return found->second;
            }
            if (askNodes_.size() >= kMaxAskNodes)
            {
                LOG_WARN << "RedisClusterClient: ASK node cache is full ("
                         << kMaxAskNodes
                         << " nodes); refusing new ASK redirect targets";
                return nullptr;
            }
        }
        auto created = RedisClient::newRedisClient(
            addr, 1, options_.password, 0, options_.username);
        if (options_.commandTimeoutSeconds > 0.0)
        {
            created->setTimeout(options_.commandTimeoutSeconds);
        }
        created->setPendingLimits(options_.maxPendingCommands,
                                  options_.maxQueuedBytes,
                                  options_.maxCommandBytes);
        std::lock_guard<std::mutex> lock(nodesMutex_);
        const auto inserted =
            askNodes_.emplace(std::move(key), created).first;
        return inserted->second;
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
        RedisClientPtr node = state->hasSlot ? lookupSlot(state->slot)
                                             : anyKnownNode();
        if (node)
        {
            sendToNode(state, std::move(node), false);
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
        const size_t estimated = state->estimatedBytes();
        bool kick = false;
        bool rejected = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            // Count bound PLUS a byte budget: a queued command can be up
            // to maxCommandBytes, so a count-only bound retained up to
            // kMaxPendingCommands * maxCommandBytes while discovery was
            // down. The first command is always accepted (matching the
            // per-command cap semantics); the budget bounds the total.
            if (pending_.size() >= kMaxPendingCommands ||
                (options_.maxPendingBytes > 0 && !pending_.empty() &&
                 pendingBytes_ + estimated > options_.maxPendingBytes))
            {
                rejected = true;
            }
            else
            {
                pendingBytes_ += estimated;
                pending_.push_back(std::move(item));
                if (!refreshInFlight_)
                {
                    refreshInFlight_ = true;
                    kick = true;
                }
            }
        }
        if (rejected)
        {
            deliverError(state,
                         RedisErrorCode::kQueueFull,
                         "redis cluster pending queue is full");
            return;
        }
        if (kick)
        {
            attemptRefreshSeed(0);
        }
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
    void sendToNode(const std::shared_ptr<CommandState<Args...>> &state,
                    RedisClientPtr node,
                    bool sendAskingFirst)
    {
        if (!sendAskingFirst)
        {
            sendCommand(state, std::move(node));
            return;
        }
        // ASK path: send ASKING, then the real command on completion. The
        // node here is always a dedicated single-connection client (see
        // getOrCreateAskNode / askNodes_), so both commands execute on the
        // SAME connection — required because ASKING is a per-connection
        // flag that only applies to the next command on that connection.
        node->execCommandAsyncWithDeadline(
            state->deadline,
            [state, node](const RedisResult &) {
                state->self->template sendCommand<Args...>(state, node);
            },
            [state](const RedisException &error) {
                state->self->template handleServerError<Args...>(state,
                                                                  error);
            },
            "ASKING");
    }

    template <typename... Args>
    void sendCommand(const std::shared_ptr<CommandState<Args...>> &state,
                     const RedisClientPtr &node)
    {
        if (drogon::internal::deadlineExpired(state->deadline))
        {
            deliverError(state, RedisErrorCode::kTimeout,
                         "Command deadline exceeded before dispatch");
            return;
        }
        sendCommandImpl(state,
                        node,
                        std::make_index_sequence<sizeof...(Args)>{});
    }

    template <typename... Args, size_t... I>
    void sendCommandImpl(const std::shared_ptr<CommandState<Args...>> &state,
                         const RedisClientPtr &node,
                         std::index_sequence<I...>)
    {
        node->execCommandAsyncWithDeadline(
            state->deadline,
            [state](const RedisResult &result) {
                if (state->resultCallback)
                {
                    state->resultCallback(result);
                }
            },
            [state](const RedisException &error) {
                state->self->template handleServerError<Args...>(state,
                                                                  error);
            },
            state->format,
            std::get<I>(state->args)...);
    }

    template <typename... Args>
    void handleServerError(const std::shared_ptr<CommandState<Args...>> &state,
                           const RedisException &error)
    {
        Redirect redirect;
        const char *what = error.what();
        if (what == nullptr ||
            !parseRedirect(std::string_view{what}, redirect) ||
            state->redirectsUsed >= options_.maxRedirects)
        {
            if (state->exceptionCallback)
            {
                state->exceptionCallback(error);
            }
            return;
        }
        ++state->redirectsUsed;
        // ASK targets use a dedicated single-connection client (see
        // askNodes_): ASKING is a per-connection flag, so the ASKING
        // primer and the redirected command must execute on the SAME
        // connection. A multi-connection node client would round-robin
        // them across connections and the redirect would fail.
        auto target = redirect.isAsk
                          ? getOrCreateAskNode(redirect.host,
                                               redirect.port,
                                               redirect.ipv6)
                          : getOrCreateNode(redirect.host,
                                            redirect.port,
                                            redirect.ipv6);
        if (!target)
        {
            if (state->exceptionCallback)
            {
                state->exceptionCallback(error);
            }
            return;
        }
        state->slot = redirect.slot;
        state->hasSlot = true;
        if (redirect.isAsk)
        {
            sendToNode(state, std::move(target), true);
        }
        else
        {
            updateSlot(redirect.slot, target);
            sendToNode(state, std::move(target), false);
        }
    }

    void startPeriodicRefresh()
    {
        if (options_.slotsRefreshPeriodSeconds <= 0.0 ||
            refreshThread_.joinable())
        {
            return;
        }
        const double periodSeconds = options_.slotsRefreshPeriodSeconds;
        std::weak_ptr<RedisClusterClient> weakSelf = weak_from_this();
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
                    self->refreshSlotsAsync(
                        [](bool ok, const std::string &error) {
                            if (!ok)
                            {
                                LOG_WARN
                                    << "RedisClusterClient: periodic "
                                       "CLUSTER SLOTS refresh failed: "
                                    << error;
                            }
                        });
                }
            });
        }
        catch (...)
        {
            LOG_ERROR << "RedisClusterClient: failed to start periodic "
                         "slots refresh thread";
        }
    }

    void stopPeriodicRefresh()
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

    void attemptRefreshSeed(size_t seedIndex)
    {
        if (seedIndex >= seeds_.size())
        {
            std::string error;
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                error = refreshLastError_;
            }
            if (error.empty())
            {
                error = "no seed node answered CLUSTER SLOTS";
            }
            finishRefresh(false, error);
            return;
        }
        auto seedClient = getOrCreateNodeByAddr(seeds_[seedIndex]);
        if (!seedClient)
        {
            recordRefreshError("unparseable seed node address");
            attemptRefreshSeed(seedIndex + 1);
            return;
        }
        Deadline deadline = options_.slotsRefreshTimeoutSeconds > 0.0
                                ? Deadline::after(
                                      std::chrono::duration_cast<
                                          std::chrono::milliseconds>(
                                          std::chrono::duration<double>(
                                              options_
                                                  .slotsRefreshTimeoutSeconds)))
                                : Deadline::none();
        std::weak_ptr<RedisClusterClient> weakSelf = weak_from_this();
        seedClient->execCommandAsyncWithDeadline(
            deadline,
            [weakSelf, seedIndex](const RedisResult &result) {
                auto self = weakSelf.lock();
                if (!self)
                {
                    return;
                }
                std::string error;
                if (self->installSlots(result, error))
                {
                    self->finishRefresh(true, std::string{});
                }
                else
                {
                    self->recordRefreshError(
                        error.empty() ? "malformed CLUSTER SLOTS reply"
                                      : error);
                    self->attemptRefreshSeed(seedIndex + 1);
                }
            },
            [weakSelf, seedIndex](const RedisException &error) {
                auto self = weakSelf.lock();
                if (!self)
                {
                    return;
                }
                self->recordRefreshError(error.what() != nullptr
                                             ? error.what()
                                             : "CLUSTER SLOTS failed");
                self->attemptRefreshSeed(seedIndex + 1);
            },
            "CLUSTER SLOTS");
    }

    void recordRefreshError(const std::string &message)
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        refreshLastError_ = message;
    }

    void finishRefresh(bool ok, const std::string &error)
    {
        std::vector<RefreshCallback> waiters;
        std::vector<PendingItem> pending;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            refreshInFlight_ = false;
            waiters.swap(refreshWaiters_);
            pending.swap(pending_);
            // pending_ was swapped out; the byte accounting travels with it.
            pendingBytes_ = 0;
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
                "CLUSTER SLOTS refresh failed: " + error);
            for (auto &item : pending)
            {
                if (item.fail)
                {
                    item.fail(failure);
                }
            }
        }
    }
    bool installSlots(const RedisResult &reply, std::string &error)
    {
        auto table =
            std::make_unique<std::array<RedisClientPtr, kSlotCount>>();
        try
        {
            if (reply.type() != RedisResultType::kArray)
            {
                error = "CLUSTER SLOTS reply is not an array";
                return false;
            }
            const size_t rangeCount = reply.arraySize();
            if (rangeCount == 0)
            {
                error = "CLUSTER SLOTS reply has no slot ranges";
                return false;
            }
            for (size_t rangeIndex = 0; rangeIndex < rangeCount;
                 ++rangeIndex)
            {
                const RedisResult range = reply.arrayElement(rangeIndex);
                if (range.arraySize() < 3)
                {
                    error = "CLUSTER SLOTS range has fewer than 3 elements";
                    return false;
                }
                const long long start = range.arrayElement(0).asInteger();
                const long long end = range.arrayElement(1).asInteger();
                if (start < 0 || end < start ||
                    end >= static_cast<long long>(kSlotCount))
                {
                    error = "CLUSTER SLOTS range out of bounds";
                    return false;
                }
                const RedisResult master = range.arrayElement(2);
                if (master.arraySize() < 2)
                {
                    error = "CLUSTER SLOTS master node is truncated";
                    return false;
                }
                if (master.arrayElement(0).type() !=
                        RedisResultType::kString &&
                    master.arrayElement(0).type() !=
                        RedisResultType::kStatus)
                {
                    error = "CLUSTER SLOTS master ip is not a string";
                    return false;
                }
                const std::string_view ip =
                    master.arrayElement(0).asStringView();
                uint16_t port = 0;
                if (master.arrayElement(1).type() ==
                    RedisResultType::kInteger)
                {
                    const long long value =
                        master.arrayElement(1).asInteger();
                    if (value <= 0 || value > 65535)
                    {
                        error = "CLUSTER SLOTS master port out of range";
                        return false;
                    }
                    port = static_cast<uint16_t>(value);
                }
                else if (!parsePort(master.arrayElement(1).asStringView(),
                                    port))
                {
                    error = "CLUSTER SLOTS master port is not a number";
                    return false;
                }
                const bool ipv6 =
                    ip.find(':') != std::string_view::npos;
                auto node = getOrCreateNode(ip, port, ipv6);
                if (!node)
                {
                    error = "CLUSTER SLOTS master address unparseable";
                    return false;
                }
                for (long long slot = start; slot <= end; ++slot)
                {
                    (*table)[static_cast<size_t>(slot)] = node;
                }
            }
        }
        catch (const RedisException &e)
        {
            error = e.what() != nullptr ? e.what()
                                        : "malformed CLUSTER SLOTS reply";
            return false;
        }
        {
            std::unique_lock<std::shared_mutex> lock(slotsMutex_);
            slots_.swap(table);
        }
        slotsReady_.store(true);
        return true;
    }
};

inline RedisClusterClient::Options::Options()
    : connectionsPerNode(1),
      commandTimeoutSeconds(-1.0),
      maxRedirects(5),
      slotsRefreshTimeoutSeconds(10.0),
      slotsRefreshPeriodSeconds(30.0)
{
}

}
}
