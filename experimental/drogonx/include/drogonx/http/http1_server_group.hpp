#pragma once

#if defined(__linux__)

#include <drogonx/http/http1_server.hpp>
#include <drogonx/runtime/cpu_topology.hpp>
#include <drogonx/runtime/numa_topology.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace drogonx::http {

// Multi-core HTTP/1 listener. Every worker owns an independent Http1Server,
// epoll reactor and fixed connection table. SO_REUSEPORT lets the kernel
// distribute accepted TCP connections among these listener sockets.
//
// The same handler/context (or Router) is visible to all workers: application
// callbacks and shared context must therefore be thread-safe. Configure routes
// before start() and do not mutate the router while workers are running.
//
// worker_count is explicit because each worker owns MaxConnections sets of
// bounded HTTP buffers. Memory usage scales approximately with worker_count *
// MaxConnections * per-connection buffer capacity.
template <std::size_t MaxConnections = 128,
          std::size_t RxCapacity = 64 * 1024,
          std::size_t TxCapacity = 64 * 1024,
          std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 16 * 1024,
          std::size_t AsyncQueueCapacity = 1024,
          std::size_t MaxWebSocketMessageBytes =
              (RxCapacity > 14 ? RxCapacity - 14 : 0)>
class Http1ServerGroup final {
public:
    using Server = Http1Server<MaxConnections, RxCapacity, TxCapacity,
                               MaxHeaders, MaxHeaderBytes, AsyncQueueCapacity,
                               MaxWebSocketMessageBytes>;
    using Handler = typename Server::Handler;
    using WebSocketHandler = typename Server::WebSocketHandler;
    using Router = HttpRouter<MaxHeaders, MaxHeaderBytes,
                              RxCapacity - MaxHeaderBytes>;

    struct WorkerAffinity {
        runtime::CpuId cpu{0};
        runtime::AffinityStatus status{runtime::AffinityStatus::unsupported};
        int native_error{0};
        std::optional<std::uint32_t> numa_node;
        runtime::NumaBindingStatus memory_binding_status{
            runtime::NumaBindingStatus::not_requested};
        int memory_binding_error{0};
    };

    using StatsSnapshot = typename Server::StatsSnapshot;

    explicit Http1ServerGroup(
        Handler handler, void *context, std::size_t worker_count,
        runtime::NumaBindPolicy memory_policy =
            runtime::NumaBindPolicy::best_effort)
        : cpus_(runtime::available_cpus()) {
        if (handler == nullptr)
            throw std::invalid_argument("Http1ServerGroup requires a request handler");
        if (worker_count == 0)
            throw std::invalid_argument("Http1ServerGroup worker_count cannot be zero");
        if (cpus_.empty())
            throw std::runtime_error("no CPUs are available to this process");
        if (worker_count > cpus_.size())
            throw std::invalid_argument(
                "worker_count exceeds the CPUs allowed to this process");

        const auto numa_nodes = runtime::discover_numa_topology();
        if (memory_policy == runtime::NumaBindPolicy::require_bound &&
            numa_nodes.empty())
            throw std::runtime_error(
                "strict NUMA binding requested but no allowed NUMA node is available");

        // Interleave CPUs by NUMA node so a small worker group spans
        // sockets/nodes before consuming additional cores from one node.
        std::vector<runtime::CpuId> worker_cpus;
        worker_cpus.reserve(cpus_.size());
        for (std::size_t offset = 0;
             worker_cpus.size() < cpus_.size(); ++offset) {
            bool advanced = false;
            for (const auto &node : numa_nodes) {
                if (offset >= node.cpus.size())
                    continue;
                const runtime::CpuId cpu = node.cpus[offset];
                if (std::find(worker_cpus.begin(), worker_cpus.end(), cpu) ==
                    worker_cpus.end()) {
                    worker_cpus.push_back(cpu);
                    advanced = true;
                    if (worker_cpus.size() == cpus_.size())
                        break;
                }
            }
            if (!advanced)
                break;
        }
        for (const runtime::CpuId cpu : cpus_) {
            if (worker_cpus.size() == cpus_.size())
                break;
            if (std::find(worker_cpus.begin(), worker_cpus.end(), cpu) ==
                worker_cpus.end())
                worker_cpus.push_back(cpu);
        }
        if (worker_cpus.size() != cpus_.size())
            throw std::runtime_error("could not order all process-allowed CPUs");

        workers_.reserve(worker_count);
        for (std::size_t i = 0; i < worker_count; ++i) {
            auto worker = std::make_unique<Worker>();
            worker->cpu = worker_cpus[i];

            const auto node = std::find_if(
                numa_nodes.begin(), numa_nodes.end(),
                [cpu = worker->cpu](const runtime::NumaNodeInfo &candidate) {
                    return std::find(candidate.cpus.begin(), candidate.cpus.end(),
                                     cpu) != candidate.cpus.end();
                });
            if (node != numa_nodes.end()) {
                worker->numa_node = node->id;
                worker->connection_arena = std::make_unique<runtime::NumaArena>(
                    Server::connection_memory_requirement(), node->id,
                    memory_policy);
                worker->memory_binding_status =
                    worker->connection_arena->binding_status();
                worker->memory_binding_error =
                    worker->connection_arena->binding_error();
                worker->server = std::make_unique<Server>(
                    handler, context, worker->connection_arena.get());
            } else {
                if (memory_policy == runtime::NumaBindPolicy::require_bound)
                    throw std::runtime_error(
                        "strict NUMA binding requested but a worker CPU has no NUMA node mapping");
                worker->memory_binding_status =
                    runtime::NumaBindingStatus::best_effort_fallback;
                worker->memory_binding_error = ENODEV;
                worker->server = std::make_unique<Server>(handler, context);
            }
            worker->server->set_reuse_port(true);
            workers_.push_back(std::move(worker));
        }
    }

    explicit Http1ServerGroup(
        Router &router, std::size_t worker_count,
        runtime::NumaBindPolicy memory_policy =
            runtime::NumaBindPolicy::best_effort)
        : Http1ServerGroup(&Router::dispatch, &router, worker_count,
                           memory_policy) {}

    ~Http1ServerGroup() { stop(); }

    Http1ServerGroup(const Http1ServerGroup &) = delete;
    Http1ServerGroup &operator=(const Http1ServerGroup &) = delete;
    Http1ServerGroup(Http1ServerGroup &&) = delete;
    Http1ServerGroup &operator=(Http1ServerGroup &&) = delete;

    void enable_tls(const net::TlsContext &context) {
        require_configurable();
        for (auto &worker : workers_)
            worker->server->enable_tls(context);
    }

    void enable_websocket(WebSocketHandler handler, void *context = nullptr) {
        require_configurable();
        for (auto &worker : workers_)
            worker->server->enable_websocket(handler, context);
    }

    void set_idle_timeout(std::chrono::milliseconds timeout) {
        require_configurable();
        for (auto &worker : workers_)
            worker->server->set_idle_timeout(timeout);
    }

    void enable_async_workers(std::size_t workers_per_server) {
        require_configurable();
        if (workers_per_server == 0)
            throw std::invalid_argument("workers_per_server cannot be zero");
        for (auto &worker : workers_)
            worker->server->enable_async_workers(workers_per_server);
    }

    // All SO_REUSEPORT sockets are bound before any event-loop thread starts.
    // When port == 0, the first socket chooses an ephemeral port and the others
    // bind that exact port.
    [[nodiscard]] std::uint16_t start(
        std::uint16_t port, std::string_view address = "0.0.0.0") {
        require_configurable();
        std::uint16_t bound_port = port;
        
        try {
            bound_port = workers_.front()->server->start(port, address);
            for (std::size_t i = 1; i < workers_.size(); ++i) {
                (void)workers_[i]->server->start(bound_port, address);
            }
        } catch (...) {
            // Destroying a server which was bound but never run closes its
            // listener and per-server reactor resources.
            workers_.clear();
            stopped_ = true;
            throw;
        }

        port_ = bound_port;
        try {
            for (auto &worker : workers_) {
                Worker *const current = worker.get();
                worker->thread = std::thread([current] {
                    const auto affinity = runtime::pin_current_thread(current->cpu);
                    current->affinity_error.store(affinity.native_error,
                                                  std::memory_order_relaxed);
                    current->affinity_status.store(affinity.status,
                                                   std::memory_order_release);
                    current->server->run();
                });
            }
        } catch (...) {
            request_stop();
            join();
            workers_.clear();
            stopped_ = true;
            throw;
        }

        started_.store(true, std::memory_order_release);
        return port_;
    }

    void request_stop() noexcept {
        stop_requested_.store(true, std::memory_order_release);
        for (auto &worker : workers_)
            worker->server->request_stop();
    }

    void request_graceful_stop(
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000}) noexcept {
        stop_requested_.store(true, std::memory_order_release);
        for (auto &worker : workers_)
            worker->server->request_graceful_stop(timeout);
    }

    void stop_gracefully(
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000}) noexcept {
        if (workers_.empty() || stopped_.load(std::memory_order_acquire))
            return;
        request_graceful_stop(timeout);
        join();
        stopped_.store(true, std::memory_order_release);
    }

    // Call from one controller thread; joins every event loop.
    void join() noexcept {
        for (auto &worker : workers_)
            if (worker->thread.joinable())
                worker->thread.join();
        if (started_.load(std::memory_order_acquire))
            stopped_.store(true, std::memory_order_release);
    }

    void stop() noexcept {
        if (workers_.empty() ||
            stopped_.load(std::memory_order_acquire))
            return;
        request_stop();
        join();
        stopped_.store(true, std::memory_order_release);
    }

    [[nodiscard]] bool running() const noexcept {
        return started_.load(std::memory_order_acquire) &&
               !stopped_.load(std::memory_order_acquire) &&
               !stop_requested_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    [[nodiscard]] std::size_t worker_count() const noexcept {
        return workers_.size();
    }

    [[nodiscard]] std::size_t active_connections() const noexcept {
        std::size_t total = 0;
        for (const auto &worker : workers_)
            total += worker->server->active_connections();
        return total;
    }

    [[nodiscard]] WorkerAffinity worker_affinity(std::size_t index) const noexcept {
        if (index >= workers_.size())
            return {};
        const Worker &worker = *workers_[index];
        return {
            worker.cpu,
            worker.affinity_status.load(std::memory_order_acquire),
            worker.affinity_error.load(std::memory_order_relaxed),
            worker.numa_node,
            worker.memory_binding_status,
            worker.memory_binding_error
        };
    }

    [[nodiscard]] StatsSnapshot stats() const noexcept {
        StatsSnapshot total{};
        for (const auto &worker : workers_) {
            const auto value = worker->server->stats();
            total.accepted_connections += value.accepted_connections;
            total.rejected_connections += value.rejected_connections;
            total.closed_connections += value.closed_connections;
            total.active_connections += value.active_connections;
            total.requests += value.requests;
            total.malformed_requests += value.malformed_requests;
            total.overload_responses += value.overload_responses;
            total.async_completions += value.async_completions;
            total.async_completion_overflows += value.async_completion_overflows;
            total.bytes_received += value.bytes_received;
            total.bytes_sent += value.bytes_sent;
            total.tls_handshakes_completed += value.tls_handshakes_completed;
            total.tls_handshakes_failed += value.tls_handshakes_failed;
            total.websocket_upgrades += value.websocket_upgrades;
            total.websocket_messages += value.websocket_messages;
            total.websocket_pings += value.websocket_pings;
        }
        return total;
    }

private:
    struct Worker {
        // Declared before server so it outlives the server's PMR connection table.
        std::unique_ptr<runtime::NumaArena> connection_arena;
        std::unique_ptr<Server> server;
        runtime::CpuId cpu{0};
        std::optional<std::uint32_t> numa_node;
        runtime::NumaBindingStatus memory_binding_status{
            runtime::NumaBindingStatus::not_requested};
        int memory_binding_error{0};
        std::thread thread;
        std::atomic<runtime::AffinityStatus> affinity_status{
            runtime::AffinityStatus::unsupported};
        std::atomic<int> affinity_error{0};
    };

    void require_configurable() const {
        if (started_.load(std::memory_order_acquire) ||
            stopped_.load(std::memory_order_acquire) ||
            stop_requested_.load(std::memory_order_acquire))
            throw std::logic_error(
                "Http1ServerGroup configuration/start state is no longer mutable");
    }

    std::vector<runtime::CpuId> cpus_;
    std::vector<std::unique_ptr<Worker>> workers_;
    std::atomic<bool> stop_requested_{false};
    std::uint16_t port_{0};
    std::atomic<bool> started_{false};
    std::atomic<bool> stopped_{false};
};

} // namespace drogonx::http

#endif // __linux__
