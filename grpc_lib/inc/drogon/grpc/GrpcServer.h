#pragma once

#include <drogon/exports.h>
#include <drogon/plugins/Tracing.h>
#include <drogon/utils/Deadline.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace grpc
{
class Service;
class ServerCredentials;
class Server;
class ServerCompletionQueue;
class ResourceQuota;
class ServerContextBase;
}

namespace drogon
{
namespace grpc
{
struct GrpcServerOptions
{
    enum class TlsMode
    {
        kInsecure,
        kSsl
    };
    TlsMode tlsMode{TlsMode::kInsecure};
    std::string tlsRootCertPem;
    std::string tlsPrivateKeyPem;
    std::string tlsCertChainPem;
    bool sslForceClientAuth{false};
    int numSyncCompletionQueues{1};
    int minSyncPollers{0};
    int maxSyncPollers{0};
    std::chrono::milliseconds syncCompletionQueueTimeout{10000};
    int64_t maxReceiveMessageBytes{-1};
    int64_t maxSendMessageBytes{-1};
    size_t resourceQuotaBytes{0};
    int resourceQuotaMaxThreads{0};
    int http2MaxPingsWithoutData{-1};
    std::chrono::milliseconds http2MinTimeBetweenPings{0};
    int initialWindowSize{-1};
    bool propagateTraceContext{true};
};
class DROGON_EXPORT GrpcServer
{
  public:
    explicit GrpcServer(std::string address,
                        GrpcServerOptions options = {});
    ~GrpcServer();

    GrpcServer(const GrpcServer &) = delete;
    GrpcServer &operator=(const GrpcServer &) = delete;
    GrpcServer(GrpcServer &&) = delete;
    GrpcServer &operator=(GrpcServer &&) = delete;
    // Default graceful-shutdown window for shutdown() and ~GrpcServer:
    // in-flight RPCs get this long to finish; grpc++ then force-cancels
    // what is left. The previous default (milliseconds::max()) blocked
    // until EVERY RPC finished, so ~GrpcServer could hang forever on a
    // stuck stream. Pass std::chrono::milliseconds::max() (or any large
    // value) to restore the wait-forever behavior. Residual: grpc++ cannot
    // force-kill a sync-API handler that is already running (it would
    // leave server state corrupt), so such a handler can still delay
    // shutdown past the deadline.
    static constexpr std::chrono::milliseconds kDefaultShutdownGrace{5000};

    bool addService(::grpc::Service *service);
    bool setCredentials(
        std::shared_ptr<::grpc::ServerCredentials> credentials);
    bool setMaxThreads(int maxThreads);
    bool start();
    void shutdown(std::chrono::milliseconds grace = kDefaultShutdownGrace);

    bool isRunning() const noexcept
    {
        return running_.load(std::memory_order_acquire);
    }
    uint16_t port() const noexcept
    {
        return boundPort_.load(std::memory_order_acquire);
    }

    const std::string &address() const noexcept
    {
        return address_;
    }
    const GrpcServerOptions &options() const noexcept
    {
        return options_;
    }

  private:
    std::string address_;
    GrpcServerOptions options_;
    std::vector<::grpc::Service *> services_;
    std::shared_ptr<::grpc::ServerCredentials> credentials_;
    mutable std::mutex mutex_;
    std::unique_ptr<::grpc::ResourceQuota> resourceQuota_;
    std::unique_ptr<::grpc::Server> server_;
    // Frequently-polled listener CQ supplied by start() only when no
    // registered service has sync/callback methods (grpc++ otherwise
    // refuses to start: "At least one of the completion queues must be
    // frequently polled"). Shut down and drained in shutdown().
    std::unique_ptr<::grpc::ServerCompletionQueue> listenerCq_;
    alignas(64) std::atomic<bool> running_{false};
    alignas(64) std::atomic<uint16_t> boundPort_{0};
};
DROGON_EXPORT std::optional<utils::TraceContext> traceContextForServerCall(
    const ::grpc::ServerContextBase &context);
DROGON_EXPORT std::optional<Deadline> deadlineForServerCall(
    const ::grpc::ServerContextBase &context);

}
}
