#include <drogon/grpc/GrpcServer.h>

#include <drogon/grpc/GrpcException.h>
#include <grpcpp/completion_queue.h>
#include <grpcpp/impl/codegen/service_type.h>
#include <grpcpp/resource_quota.h>
#include <grpcpp/security/server_credentials.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>
#include <grpcpp/server_context.h>
#include <grpcpp/support/interceptor.h>
#include <grpcpp/support/server_interceptor.h>
#include <grpcpp/support/string_ref.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <climits>
#include <unordered_map>
#include <utility>

namespace drogon
{
namespace grpc
{

namespace
{
struct TraceRegistry
{
    mutable std::mutex mutex;
    std::unordered_map<const void *, utils::TraceContext> byContext;
};

TraceRegistry &traceRegistry()
{
    static TraceRegistry registry;
    return registry;
}

bool traceContextMatches(const utils::TraceContext &a,
                         const utils::TraceContext &b)
{
    return a.traceId == b.traceId && a.spanId == b.spanId;
}

void registerTraceContext(const void *context,
                          const utils::TraceContext &value)
{
    auto &registry = traceRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.byContext[context] = value;
}

void unregisterTraceContext(const void *context,
                            const utils::TraceContext &value)
{
    auto &registry = traceRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto it = registry.byContext.find(context);
    if (it != registry.byContext.end() &&
        traceContextMatches(it->second, value))
    {
        registry.byContext.erase(it);
    }
}

std::optional<utils::TraceContext> lookupTraceContext(const void *context)
{
    auto &registry = traceRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto it = registry.byContext.find(context);
    if (it == registry.byContext.end())
    {
        return std::nullopt;
    }
    return it->second;
}
constexpr size_t kMaxServerTracestateSize = 512;
constexpr size_t kMaxServerTraceparentSize = 55 + 16;
template <typename MetadataMap>
bool extractTraceContext(const MetadataMap &metadata,
                         utils::TraceContext &out)
{
    std::string_view traceparent;
    std::string_view tracestate;
    bool haveTraceparent = false;
    bool haveTracestate = false;
    for (const auto &entry : metadata)
    {
        if (entry.first.empty())
        {
            continue;
        }
        const std::string_view key(entry.first.data(), entry.first.size());
        if (!haveTraceparent && key == "traceparent")
        {
            if (!entry.second.empty())
            {
                traceparent =
                    std::string_view(entry.second.data(), entry.second.size());
                haveTraceparent = true;
            }
        }
        else if (!haveTracestate && key == "tracestate")
        {
            if (!entry.second.empty())
            {
                tracestate =
                    std::string_view(entry.second.data(), entry.second.size());
                haveTracestate = true;
            }
        }
        if (haveTraceparent && haveTracestate)
        {
            break;
        }
    }
    if (!haveTraceparent || traceparent.size() > kMaxServerTraceparentSize)
    {
        return false;
    }
    utils::TraceContext parent;
    if (!utils::parseTraceparent(traceparent, parent))
    {
        return false;
    }
    utils::TraceContext child;
    utils::TraceContext value =
        utils::makeChildTraceContext(parent, child) ? std::move(child)
                                                    : std::move(parent);
    if (haveTracestate && tracestate.size() <= kMaxServerTracestateSize)
    {
        value.tracestate.assign(tracestate.data(), tracestate.size());
    }
    out = std::move(value);
    return true;
}
class TraceContextServerInterceptor final
    : public ::grpc::experimental::Interceptor
{
  public:
    explicit TraceContextServerInterceptor(
        ::grpc::ServerContextBase *context)
        : context_(context)
    {
        if (context_ != nullptr)
        {
            utils::TraceContext extracted;
            if (extractTraceContext(context_->client_metadata(), extracted))
            {
                adoptContext(std::move(extracted));
            }
        }
    }

    ~TraceContextServerInterceptor() override
    {
        if (hasContext_)
        {
            unregisterTraceContext(context_, contextValue_);
        }
        restoreThreadLocal();
    }

    TraceContextServerInterceptor(
        const TraceContextServerInterceptor &) = delete;
    TraceContextServerInterceptor &operator=(
        const TraceContextServerInterceptor &) = delete;

    void Intercept(
        ::grpc::experimental::InterceptorBatchMethods *methods) override
    {
        using Hook = ::grpc::experimental::InterceptionHookPoints;
        if (methods->QueryInterceptionHookPoint(
                Hook::POST_RECV_INITIAL_METADATA))
        {
            if (!hasContext_)
            {
                if (auto *metadata = methods->GetRecvInitialMetadata())
                {
                    utils::TraceContext extracted;
                    if (extractTraceContext(*metadata, extracted))
                    {
                        adoptContext(std::move(extracted));
                    }
                }
            }
            applyThreadLocal();
        }
        else if (hasContext_ &&
                 !methods->QueryInterceptionHookPoint(Hook::PRE_SEND_CANCEL))
        {
            applyThreadLocal();
        }
        if (methods->QueryInterceptionHookPoint(Hook::POST_RECV_CLOSE))
        {
            unregisterTraceContext(context_, contextValue_);
            restoreThreadLocal();
        }
        methods->Proceed();
    }

  private:
    void adoptContext(utils::TraceContext value)
    {
        contextValue_ = std::move(value);
        hasContext_ = true;
        registerTraceContext(static_cast<const void *>(context_),
                             contextValue_);
    }
    void applyThreadLocal()
    {
        if (!hasContext_)
        {
            return;
        }
        const utils::TraceContext *current =
            utils::getCurrentTraceContext();
        if (current != nullptr && traceContextMatches(*current, contextValue_))
        {
            return;
        }
        if (!threadLocalApplied_)
        {
            if (current != nullptr)
            {
                savedPrevious_ = *current;
                hasSavedPrevious_ = true;
            }
            threadLocalApplied_ = true;
        }
        utils::setCurrentTraceContext(contextValue_);
    }
    void restoreThreadLocal()
    {
        if (!threadLocalApplied_)
        {
            return;
        }
        threadLocalApplied_ = false;
        const utils::TraceContext *current =
            utils::getCurrentTraceContext();
        if (current != nullptr && traceContextMatches(*current, contextValue_))
        {
            if (hasSavedPrevious_)
            {
                utils::setCurrentTraceContext(savedPrevious_);
            }
            else
            {
                utils::clearCurrentTraceContext();
            }
        }
    }

    ::grpc::ServerContextBase *context_{nullptr};
    utils::TraceContext contextValue_{};
    bool hasContext_{false};
    utils::TraceContext savedPrevious_{};
    bool hasSavedPrevious_{false};
    bool threadLocalApplied_{false};
};

class TraceContextServerInterceptorFactory final
    : public ::grpc::experimental::ServerInterceptorFactoryInterface
{
  public:
    ::grpc::experimental::Interceptor *CreateServerInterceptor(
        ::grpc::experimental::ServerRpcInfo *info) override
    {
        if (info == nullptr)
        {
            return nullptr;
        }
        auto *context = info->server_context();
        if (context == nullptr)
        {
            return nullptr;
        }
        return new TraceContextServerInterceptor(context);
    }
};

int clampMessageSizeToInt(int64_t value)
{
    if (value > INT_MAX)
    {
        return INT_MAX;
    }
    if (value < 0)
    {
        return -1;
    }
    return static_cast<int>(value);
}
uint16_t parsePortFromAddress(const std::string &address)
{
    const size_t colon = address.rfind(':');
    if (colon == std::string::npos || colon + 1 >= address.size())
    {
        return 0;
    }
    uint32_t port = 0;
    for (size_t i = colon + 1; i < address.size(); ++i)
    {
        const char c = address[i];
        if (c < '0' || c > '9')
        {
            return 0;
        }
        port = port * 10 + static_cast<uint32_t>(c - '0');
        if (port > 65535)
        {
            return 0;
        }
    }
    return static_cast<uint16_t>(port);
}

std::shared_ptr<::grpc::ServerCredentials> makeServerCredentials(
    const GrpcServerOptions &options)
{
    if (options.tlsMode == GrpcServerOptions::TlsMode::kInsecure)
    {
        return ::grpc::InsecureServerCredentials();
    }
    ::grpc::SslServerCredentialsOptions sslOptions(
        options.sslForceClientAuth
            ? GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY
            : GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE);
    sslOptions.pem_root_certs = options.tlsRootCertPem;
    ::grpc::SslServerCredentialsOptions::PemKeyCertPair pair;
    pair.private_key = options.tlsPrivateKeyPem;
    pair.cert_chain = options.tlsCertChainPem;
    sslOptions.pem_key_cert_pairs.push_back(std::move(pair));
    auto credentials = ::grpc::SslServerCredentials(sslOptions);
    if (!credentials)
    {
        LOG_ERROR << "gRPC server: failed to build TLS server credentials "
                     "from the configured PEM material";
    }
    return credentials;
}

}

std::optional<utils::TraceContext> traceContextForServerCall(
    const ::grpc::ServerContextBase &context)
{
    return lookupTraceContext(static_cast<const void *>(&context));
}

std::optional<Deadline> deadlineForServerCall(
    const ::grpc::ServerContextBase &context)
{
    const auto deadline = context.deadline();
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    const auto deadlineMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline.time_since_epoch())
            .count();
    constexpr int64_t kHundredYearsMs =
        100LL * 365LL * 24LL * 3600LL * 1000LL;
    if (deadlineMs > nowMs + kHundredYearsMs)
    {
        return std::nullopt;
    }
    const auto remaining = deadline - std::chrono::system_clock::now();
    if (remaining <= std::chrono::system_clock::duration::zero())
    {
        return Deadline::after(std::chrono::milliseconds{0});
    }
    const auto steadyRemaining =
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            remaining);
    return Deadline(std::chrono::steady_clock::now() + steadyRemaining);
}

GrpcServer::GrpcServer(std::string address, GrpcServerOptions options)
    : address_(std::move(address)), options_(std::move(options))
{
    auto reject = [](const std::string &message) {
        throw GrpcException(GrpcErrorCode::kInvalidArgument, message);
    };
    if (address_.empty())
    {
        reject("gRPC server address must not be empty (e.g. "
               "\"0.0.0.0:50051\")");
    }
    for (const char c : address_)
    {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
        {
            reject("gRPC server address must not contain whitespace: " +
                   address_);
        }
    }
    if (options_.numSyncCompletionQueues < 1)
    {
        reject("gRPC server numSyncCompletionQueues must be at least 1");
    }
    if (options_.minSyncPollers < 0 || options_.maxSyncPollers < 0)
    {
        reject("gRPC server minSyncPollers/maxSyncPollers must not be "
               "negative (0 selects the grpc++ default)");
    }
    if (options_.minSyncPollers > 0 && options_.maxSyncPollers > 0 &&
        options_.maxSyncPollers < options_.minSyncPollers)
    {
        reject("gRPC server maxSyncPollers must be >= minSyncPollers");
    }
    if (options_.syncCompletionQueueTimeout.count() < 0)
    {
        reject("gRPC server syncCompletionQueueTimeout must not be "
               "negative");
    }
    if (options_.maxReceiveMessageBytes < -1 ||
        options_.maxReceiveMessageBytes > INT_MAX ||
        options_.maxSendMessageBytes < -1 ||
        options_.maxSendMessageBytes > INT_MAX)
    {
        reject("gRPC server message-size limits must be -1 (grpc++ "
               "default) or between 0 and INT_MAX");
    }
    if (options_.resourceQuotaMaxThreads < 0)
    {
        reject("gRPC server resourceQuotaMaxThreads must not be negative");
    }
    if (options_.http2MaxPingsWithoutData < -1 ||
        options_.initialWindowSize < -1)
    {
        reject("gRPC server http2MaxPingsWithoutData/initialWindowSize "
               "must be -1 (unset) or >= 0");
    }
    if (options_.http2MinTimeBetweenPings.count() < 0)
    {
        reject("gRPC server http2MinTimeBetweenPings must not be negative");
    }
    if (options_.tlsMode == GrpcServerOptions::TlsMode::kSsl)
    {
        const bool hasKey = !options_.tlsPrivateKeyPem.empty();
        const bool hasChain = !options_.tlsCertChainPem.empty();
        if (hasKey != hasChain)
        {
            reject("gRPC server TLS private key and certificate chain "
                   "PEMs must be provided together");
        }
        if (options_.sslForceClientAuth && options_.tlsRootCertPem.empty())
        {
            reject("gRPC server sslForceClientAuth requires "
                   "tlsRootCertPem to verify client certificates against");
        }
    }
}

GrpcServer::~GrpcServer()
{
    try
    {
        shutdown();
    }
    catch (...)
    {
    }
}

bool GrpcServer::addService(::grpc::Service *service)
{
    if (service == nullptr)
    {
        LOG_ERROR << "gRPC server: addService called with a null service";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (server_)
    {
        LOG_ERROR << "gRPC server: addService after start() has no effect; "
                     "register services before start()";
        return false;
    }
    if (std::find(services_.begin(), services_.end(), service) !=
        services_.end())
    {
        LOG_ERROR << "gRPC server: service already registered";
        return false;
    }
    services_.push_back(service);
    return true;
}

bool GrpcServer::setCredentials(
    std::shared_ptr<::grpc::ServerCredentials> credentials)
{
    if (!credentials)
    {
        LOG_ERROR << "gRPC server: setCredentials called with null "
                     "credentials";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (server_)
    {
        LOG_ERROR << "gRPC server: setCredentials after start() has no "
                     "effect; set credentials before start()";
        return false;
    }
    credentials_ = std::move(credentials);
    return true;
}

bool GrpcServer::setMaxThreads(int maxThreads)
{
    if (maxThreads < 0)
    {
        LOG_ERROR << "gRPC server: setMaxThreads called with a negative "
                     "value";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (server_)
    {
        LOG_ERROR << "gRPC server: setMaxThreads after start() has no "
                     "effect; call it before start()";
        return false;
    }
    options_.maxSyncPollers = maxThreads;
    options_.resourceQuotaMaxThreads = maxThreads;
    return true;
}

bool GrpcServer::start()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (server_)
    {
        return true;
    }
    std::shared_ptr<::grpc::ServerCredentials> credentials = credentials_;
    if (!credentials)
    {
        credentials = makeServerCredentials(options_);
        if (!credentials)
        {
            return false;
        }
    }
    try
    {
        ::grpc::ServerBuilder builder;
        for (::grpc::Service *service : services_)
        {
            builder.RegisterService(service);
        }
        // grpc++ refuses to start a server with no frequently-polled
        // completion queue ("At least one of the completion queues must
        // be frequently polled"): its internal sync CQs are only
        // created when a registered service has synchronous methods,
        // and the callback CQ only for callback APIs. A method-less
        // (or empty) service set would therefore never bind. Supply
        // one frequently-polled CQ of our own in exactly that case and
        // keep it alive until shutdown() (see listenerCq_).
        bool anySyncOrCallback = false;
        for (::grpc::Service *service : services_)
        {
            if (service != nullptr &&
                (service->has_synchronous_methods() ||
                 service->has_callback_methods()))
            {
                anySyncOrCallback = true;
                break;
            }
        }
        if (!anySyncOrCallback)
        {
            listenerCq_ = builder.AddCompletionQueue(true);
        }
        int selectedPort = 0;
        builder.AddListeningPort(address_, credentials, &selectedPort);

        if (options_.maxReceiveMessageBytes >= 0)
        {
            builder.SetMaxReceiveMessageSize(
                clampMessageSizeToInt(options_.maxReceiveMessageBytes));
        }
        if (options_.maxSendMessageBytes >= 0)
        {
            builder.SetMaxSendMessageSize(
                clampMessageSizeToInt(options_.maxSendMessageBytes));
        }

        builder.SetSyncServerOption(
            ::grpc::ServerBuilder::NUM_CQS, options_.numSyncCompletionQueues);
        if (options_.minSyncPollers > 0)
        {
            builder.SetSyncServerOption(
                ::grpc::ServerBuilder::MIN_POLLERS, options_.minSyncPollers);
        }
        if (options_.maxSyncPollers > 0)
        {
            builder.SetSyncServerOption(
                ::grpc::ServerBuilder::MAX_POLLERS, options_.maxSyncPollers);
        }
        const int cqTimeoutMs = clampMessageSizeToInt(
            options_.syncCompletionQueueTimeout.count());
        if (cqTimeoutMs > 0)
        {
            builder.SetSyncServerOption(
                ::grpc::ServerBuilder::CQ_TIMEOUT_MSEC, cqTimeoutMs);
        }

        if (options_.http2MaxPingsWithoutData >= 0)
        {
            builder.AddChannelArgument<int>(
                "grpc.http2.max_pings_without_data",
                options_.http2MaxPingsWithoutData);
        }
        if (options_.http2MinTimeBetweenPings.count() > 0)
        {
            builder.AddChannelArgument<int>(
                "grpc.http2.min_time_between_pings_ms",
                clampMessageSizeToInt(
                    options_.http2MinTimeBetweenPings.count()));
        }
        if (options_.initialWindowSize >= 0)
        {
            builder.AddChannelArgument<int>("grpc.initial_window_size",
                                            options_.initialWindowSize);
        }
        if (options_.resourceQuotaBytes > 0 ||
            options_.resourceQuotaMaxThreads > 0)
        {
            resourceQuota_ =
                std::make_unique<::grpc::ResourceQuota>("drogon-grpc-server");
            if (options_.resourceQuotaBytes > 0)
            {
                resourceQuota_->Resize(options_.resourceQuotaBytes);
            }
            if (options_.resourceQuotaMaxThreads > 0)
            {
                resourceQuota_->SetMaxThreads(
                    options_.resourceQuotaMaxThreads);
            }
            builder.SetResourceQuota(*resourceQuota_);
        }

        if (options_.propagateTraceContext)
        {
            std::vector<std::unique_ptr<
                ::grpc::experimental::ServerInterceptorFactoryInterface>>
                factories;
            factories.push_back(
                std::make_unique<TraceContextServerInterceptorFactory>());
            builder.experimental().SetInterceptorCreators(
                std::move(factories));
        }

        auto server = builder.BuildAndStart();
        if (!server)
        {
            LOG_ERROR << "gRPC server: failed to build/start server on "
                      << address_ << " (selectedPort=" << selectedPort
                      << ", services=" << services_.size()
                      << "; bind failure or invalid configuration)";
            resourceQuota_.reset();
            if (listenerCq_)
            {
                listenerCq_->Shutdown();
                listenerCq_.reset();
            }
            return false;
        }
        server_ = std::move(server);
        uint16_t boundPort =
            selectedPort > 0
                ? static_cast<uint16_t>(selectedPort)
                : parsePortFromAddress(address_);
        boundPort_.store(boundPort, std::memory_order_release);
        running_.store(true, std::memory_order_release);
        LOG_INFO << "gRPC server listening on " << address_;
        if (boundPort != 0)
        {
            LOG_INFO << "gRPC server bound port: " << boundPort;
        }
        return true;
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "gRPC server: exception while starting on " << address_
                  << ": " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "gRPC server: unknown exception while starting on "
                  << address_;
    }
    server_.reset();
    resourceQuota_.reset();
    if (listenerCq_)
    {
        listenerCq_->Shutdown();
        listenerCq_.reset();
    }
    running_.store(false, std::memory_order_release);
    return false;
}

void GrpcServer::shutdown(std::chrono::milliseconds grace)
{
    std::unique_ptr<::grpc::Server> server;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        server = std::move(server_);
        running_.store(false, std::memory_order_release);
    }
    if (server)
    {
        const auto systemNow = std::chrono::system_clock::now();
        const int64_t maxSystemMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::duration::max())
                .count();
        const int64_t nowSystemMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                systemNow.time_since_epoch())
                .count();
        const bool noDeadline =
            grace.count() < 0 || grace.count() >= maxSystemMs - nowSystemMs;
        if (noDeadline)
        {
            server->Shutdown();
        }
        else
        {
            server->Shutdown(systemNow + grace);
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (listenerCq_)
        {
            // Must follow the server shutdown (grpc++ requirement) and
            // precede destruction of the Server object: grpc posts
            // internal request tags (e.g. UnimplementedAsyncRequest)
            // whose FinalizeResult dereferences live server state, so
            // draining after server.reset() segfaults (ASan trace:
            // GenericAsyncRequest::FinalizeResult <- AsyncNextInternal
            // <- this drain loop).
            listenerCq_->Shutdown();
            void *tag = nullptr;
            bool ok = false;
            while (listenerCq_->Next(&tag, &ok))
            {
            }
            listenerCq_.reset();
        }
    }
    server.reset();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        resourceQuota_.reset();
    }
}

}
}
