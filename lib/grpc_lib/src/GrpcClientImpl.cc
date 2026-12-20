#include "GrpcClientImpl.h"

#include <drogon/plugins/Tracing.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/support/channel_arguments.h>
#include <algorithm>
#include <climits>
#include <map>
#include <system_error>

namespace drogon
{
namespace grpc
{
namespace
{
constexpr std::size_t kMaxPendingWriteBytes = 16u << 20;

struct ChannelCache
{
    std::mutex mutex;
    std::map<std::string, std::weak_ptr<internal::GrpcChannelHolder>> byKey;
};

ChannelCache &channelCache()
{
    static ChannelCache cache;
    return cache;
}

uint64_t fnv1a64(uint64_t hash, const std::string &data)
{
    for (unsigned char c : data)
    {
        hash ^= c;
        hash *= 1099511628211ull;
    }
    return hash;
}

std::string channelCacheKey(const std::string &target,
                            const GrpcChannelOptions &options)
{
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](const std::string &value) {
        hash = fnv1a64(hash, value);
        hash = fnv1a64(hash, "\x1f");
    };
    mix(std::to_string(static_cast<int>(options.tlsMode)));
    mix(options.tlsRootCertPem);
    mix(options.tlsPrivateKeyPem);
    mix(options.tlsCertChainPem);
    mix(std::to_string(options.keepAliveTime.count()));
    mix(std::to_string(options.keepAliveTimeout.count()));
    mix(std::to_string(options.keepAlivePermitWithoutCalls));
    mix(std::to_string(options.http2MaxPingsWithoutData));
    mix(std::to_string(options.http2MinPingIntervalWithoutData.count()));
    mix(std::to_string(options.initialWindowSize));
    mix(std::to_string(options.maxReceiveMessageLength));
    mix(std::to_string(options.maxSendMessageLength));
    mix(options.serviceConfigJson);
    mix(options.defaultAuthority);
    mix(options.userAgent);
    return target + "#" + std::to_string(hash);
}

int clampToInt(int64_t value)
{
    if (value > INT_MAX)
    {
        return INT_MAX;
    }
    if (value < INT_MIN)
    {
        return INT_MIN;
    }
    return static_cast<int>(value);
}

::grpc::ChannelArguments buildGrpcChannelArguments(
    const GrpcChannelOptions &options)
{
    ::grpc::ChannelArguments args;
    if (options.keepAliveTime.count() > 0)
    {
        args.SetInt("grpc.keepalive_time_ms",
                    clampToInt(options.keepAliveTime.count()));
    }
    if (options.keepAliveTimeout.count() > 0)
    {
        args.SetInt("grpc.keepalive_timeout_ms",
                    clampToInt(options.keepAliveTimeout.count()));
    }
    if (options.keepAlivePermitWithoutCalls >= 0)
    {
        args.SetInt("grpc.keepalive_permit_without_calls",
                    options.keepAlivePermitWithoutCalls);
    }
    if (options.http2MaxPingsWithoutData >= 0)
    {
        args.SetInt("grpc.http2.max_pings_without_data",
                    options.http2MaxPingsWithoutData);
    }
    if (options.http2MinPingIntervalWithoutData.count() > 0)
    {
        args.SetInt(
            "grpc.http2.min_ping_interval_without_data_ms",
            clampToInt(options.http2MinPingIntervalWithoutData.count()));
    }
    if (options.initialWindowSize >= 0)
    {
        args.SetInt("grpc.initial_window_size", options.initialWindowSize);
    }
    if (options.maxReceiveMessageLength >= 0)
    {
        args.SetInt("grpc.max_receive_message_length",
                    clampToInt(options.maxReceiveMessageLength));
    }
    if (options.maxSendMessageLength >= 0)
    {
        args.SetInt("grpc.max_send_message_length",
                    clampToInt(options.maxSendMessageLength));
    }
    if (!options.serviceConfigJson.empty())
    {
        args.SetString("grpc.service_config", options.serviceConfigJson);
    }
    if (!options.defaultAuthority.empty())
    {
        args.SetString("grpc.defaultauthority", options.defaultAuthority);
    }
    if (!options.userAgent.empty())
    {
        args.SetString("grpc.primary_user_agent_string", options.userAgent);
    }
    return args;
}
bool grpcChannelOptionsEqual(const GrpcChannelOptions &a,
                             const GrpcChannelOptions &b)
{
    return a.tlsMode == b.tlsMode &&
           a.tlsRootCertPem == b.tlsRootCertPem &&
           a.tlsPrivateKeyPem == b.tlsPrivateKeyPem &&
           a.tlsCertChainPem == b.tlsCertChainPem &&
           a.keepAliveTime == b.keepAliveTime &&
           a.keepAliveTimeout == b.keepAliveTimeout &&
           a.keepAlivePermitWithoutCalls ==
               b.keepAlivePermitWithoutCalls &&
           a.http2MaxPingsWithoutData == b.http2MaxPingsWithoutData &&
           a.http2MinPingIntervalWithoutData ==
               b.http2MinPingIntervalWithoutData &&
           a.initialWindowSize == b.initialWindowSize &&
           a.maxReceiveMessageLength == b.maxReceiveMessageLength &&
           a.maxSendMessageLength == b.maxSendMessageLength &&
           a.serviceConfigJson == b.serviceConfigJson &&
           a.defaultAuthority == b.defaultAuthority &&
           a.userAgent == b.userAgent;
}

void lowerAsciiInPlace(std::string &value)
{
    for (char &c : value)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
}
std::string stripAuthorityPort(const std::string &hostPort)
{
    if (!hostPort.empty() && hostPort.front() == '[')
    {
        const size_t close = hostPort.find(']');
        return close == std::string::npos ? hostPort
                                          : hostPort.substr(0, close + 1);
    }
    const size_t first = hostPort.find(':');
    if (first == std::string::npos || hostPort.rfind(':') != first)
    {
        return hostPort;
    }
    return hostPort.substr(0, first);
}

std::vector<std::string> targetHostList(const std::string &target)
{
    std::string rest = target;
    const size_t scheme = rest.find("://");
    if (scheme != std::string::npos)
    {
        rest = rest.substr(scheme + 3);
    }
    const size_t slash = rest.find('/');
    if (slash != std::string::npos)
    {
        rest = rest.substr(0, slash);
    }
    std::vector<std::string> hosts;
    size_t begin = 0;
    for (;;)
    {
        const size_t comma = rest.find(',', begin);
        std::string entry = rest.substr(
            begin, comma == std::string::npos ? std::string::npos
                                              : comma - begin);
        const size_t at = entry.rfind('@');
        if (at != std::string::npos)
        {
            entry = entry.substr(at + 1);
        }
        std::string host = stripAuthorityPort(entry);
        lowerAsciiInPlace(host);
        if (!host.empty())
        {
            hosts.push_back(std::move(host));
        }
        if (comma == std::string::npos)
        {
            break;
        }
        begin = comma + 1;
    }
    return hosts;
}
void validateChannelAuthority(const std::string &target,
                              const GrpcChannelOptions &options)
{
    const std::string &authority = options.defaultAuthority;
    if (authority.empty())
    {
        return;
    }
    for (unsigned char c : authority)
    {
        if (c == '/' || c == '@' || c < 0x20 || c == 0x7f)
        {
            throw GrpcException(
                GrpcErrorCode::kInvalidArgument,
                "gRPC defaultAuthority must be a bare host[:port] "
                "authority");
        }
    }
    if (authority.front() == ':')
    {
        throw GrpcException(
            GrpcErrorCode::kInvalidArgument,
            "gRPC defaultAuthority must not start with ':'");
    }
    if (options.tlsMode != GrpcChannelOptions::TlsMode::kSsl)
    {
        return;
    }
    std::string authorityHost = stripAuthorityPort(authority);
    lowerAsciiInPlace(authorityHost);
    for (const auto &host : targetHostList(target))
    {
        if (host == authorityHost)
        {
            return;
        }
    }
    throw GrpcException(
        GrpcErrorCode::kInvalidArgument,
        "gRPC defaultAuthority '" + authority +
            "' does not match any host in target '" + target +
            "'; refusing TLS authority override");
}

std::shared_ptr<::grpc::ChannelCredentials> makeGrpcChannelCredentials(
    const GrpcChannelOptions &options)
{
    if (options.tlsMode == GrpcChannelOptions::TlsMode::kInsecure)
    {
        return ::grpc::InsecureChannelCredentials();
    }
    const bool hasKey = !options.tlsPrivateKeyPem.empty();
    const bool hasChain = !options.tlsCertChainPem.empty();
    if (hasKey != hasChain)
    {
        throw GrpcException(
            GrpcErrorCode::kInvalidArgument,
            "TLS private key and certificate chain PEMs must be "
            "provided together");
    }
    ::grpc::SslCredentialsOptions sslOptions;
    sslOptions.pem_root_certs = options.tlsRootCertPem;
    sslOptions.pem_private_key = options.tlsPrivateKeyPem;
    sslOptions.pem_cert_chain = options.tlsCertChainPem;
    auto credentials = ::grpc::SslCredentials(sslOptions);
    if (!credentials)
    {
        throw GrpcException(
            GrpcErrorCode::kInvalidArgument,
            "failed to build TLS channel credentials from the provided "
            "PEM material");
    }
    return credentials;
}

std::shared_ptr<internal::GrpcChannelHolder> acquireGrpcChannels(
    const std::string &target,
    const GrpcChannelOptions &options,
    size_t channelCount)
{
    const std::string key = channelCacheKey(target, options);
    auto &cache = channelCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    for (auto it = cache.byKey.begin(); it != cache.byKey.end();)
    {
        if (it->second.expired())
        {
            it = cache.byKey.erase(it);
        }
        else
        {
            ++it;
        }
    }
    auto found = cache.byKey.find(key);
    if (found != cache.byKey.end())
    {
        if (auto holder = found->second.lock())
        {
            if (grpcChannelOptionsEqual(holder->channelOptions, options))
            {
                return holder;
            }
        }
    }
    auto credentials = makeGrpcChannelCredentials(options);
    auto channelArgs = buildGrpcChannelArguments(options);
    auto holder = std::make_shared<internal::GrpcChannelHolder>();
    holder->channelOptions = options;
    holder->channels.reserve(channelCount);
    for (size_t i = 0; i < channelCount; ++i)
    {
        auto channel =
            ::grpc::CreateCustomChannel(target, credentials, channelArgs);
        if (!channel)
        {
            throw GrpcException(
                GrpcErrorCode::kConnection,
                "failed to create gRPC channel for target '" + target +
                    "'");
        }
        holder->channels.push_back(std::move(channel));
    }
    cache.byKey[key] = holder;
    return holder;
}

GrpcException makeShutdownException(const std::string &method)
{
    return internal::makeGrpcLocalException(
        GrpcErrorCode::kUnavailable, method, "gRPC client is shut down");
}

}

namespace internal
{

std::string normalizeGrpcMethod(const std::string &method)
{
    if (method.empty() || method.front() == '/')
    {
        return method;
    }
    return "/" + method;
}

bool isValidGrpcTarget(const std::string &target) noexcept
{
    if (target.empty())
    {
        return false;
    }
    for (char c : target)
    {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
        {
            return false;
        }
    }
    return true;
}

static bool isTraceparentKey(const std::string &key)
{
    static constexpr char kTarget[] = "traceparent";
    const char *p = key.c_str();
    for (const char *t = kTarget; *t != '\0'; ++p, ++t)
    {
        if (*p == '\0')
        {
            return false;
        }
        char c = *p;
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
        if (c != *t)
        {
            return false;
        }
    }
    return *p == '\0';
}

std::unique_ptr<::grpc::ClientContext> makeGrpcClientContext(
    const GrpcCallOptions &options, std::chrono::milliseconds defaultTimeout)
{
    auto context = std::make_unique<::grpc::ClientContext>();
    auto deadline = options.effectiveDeadline();
    if (!deadline)
    {
        deadline = grpcDeadlineFromNowSaturating(defaultTimeout);
    }
    if (deadline)
    {
        context->set_deadline(*deadline);
    }
    for (const auto &entry : options.metadata)
    {
        context->AddMetadata(entry.first, entry.second);
    }
    bool hasTraceparent = false;
    for (const auto &entry : options.metadata)
    {
        if (isTraceparentKey(entry.first))
        {
            hasTraceparent = true;
            break;
        }
    }
    if (!hasTraceparent)
    {
        if (const auto *current = drogon::utils::getCurrentTraceContext();
            current != nullptr && current->isValid())
        {
            context->AddMetadata(
                "traceparent",
                drogon::utils::formatTraceparent(*current));
            if (!current->tracestate.empty())
                context->AddMetadata("tracestate", current->tracestate);
        }
    }
    return context;
}

::grpc::ByteBuffer byteBufferFromBytes(const std::string &bytes)
{
    ::grpc::Slice slice(bytes.data(), bytes.size());
    return ::grpc::ByteBuffer(&slice, 1);
}

std::string bytesFromByteBuffer(const ::grpc::ByteBuffer &buffer)
{
    std::vector<::grpc::Slice> slices;
    if (!buffer.Dump(&slices).ok())
    {
        LOG_ERROR << "gRPC: failed to dump response ByteBuffer";
        return {};
    }
    std::string out;
    out.reserve(buffer.Length());
    for (const auto &slice : slices)
    {
        out.append(reinterpret_cast<const char *>(slice.begin()),
                   slice.size());
    }
    return out;
}

GrpcResult resultFromGrpcStatus(const ::grpc::Status &status)
{
    return GrpcResult::fromStatusCode(
        static_cast<int>(status.error_code()), status.error_message());
}

GrpcException exceptionFromGrpcStatus(const std::string &method,
                                      const ::grpc::Status &status)
{
    const int raw = static_cast<int>(status.error_code());
    const GrpcErrorCode code = grpcErrorCodeFromRawStatusCode(raw);
    std::string message = method + ": " + status.error_message() +
                          " (grpc_code=" + grpcErrorCodeName(code) + ")";
    return GrpcException(code, raw, method, std::move(message));
}

void deliverGrpcBytesResult(const GrpcBytesResultCallback &callback,
                            std::string bytes,
                            const GrpcResult &result)
{
    if (!callback)
    {
        return;
    }
    try
    {
        callback(std::move(bytes), result);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "gRPC: exception escaped result callback: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "gRPC: unknown exception escaped result callback";
    }
}

void deliverGrpcMessage(const GrpcBytesMessageCallback &callback,
                        std::string bytes)
{
    if (!callback)
    {
        return;
    }
    try
    {
        callback(std::move(bytes));
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "gRPC: exception escaped message callback: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "gRPC: unknown exception escaped message callback";
    }
}

void deliverGrpcFinished(const GrpcFinishedCallback &callback,
                         const GrpcResult &result)
{
    if (!callback)
    {
        return;
    }
    try
    {
        callback(result);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "gRPC: exception escaped finished callback: "
                  << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "gRPC: unknown exception escaped finished callback";
    }
}

void deliverGrpcException(const GrpcExceptionCallback &callback,
                          const GrpcException &error)
{
    if (!callback)
    {
        return;
    }
    try
    {
        callback(error);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "gRPC: exception escaped exception callback: "
                  << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "gRPC: unknown exception escaped exception callback";
    }
}

void enqueueGrpcDelivery(const std::shared_ptr<GrpcDeliveryCore> &core,
                         std::function<void()> work)
{
    if (!core)
    {
        work();
        return;
    }
    bool stopped = false;
    {
        std::lock_guard<std::mutex> lock(core->mutex);
        stopped = core->stop;
        if (!stopped)
        {
            core->queue.push_back(std::move(work));
        }
    }
    if (!stopped)
    {
        core->cv.notify_one();
        return;
    }
    constexpr size_t kMaxDetachedShutdownDeliveries = 64;
    if (core->detachedInFlight.fetch_add(1, std::memory_order_relaxed) <
        kMaxDetachedShutdownDeliveries)
    {
        std::thread spawned;
        try
        {
            spawned = std::thread([core, work = std::move(work)]() {
                struct DetachedGuard
                {
                    std::atomic<size_t> *counter;
                    ~DetachedGuard()
                    {
                        counter->fetch_sub(1, std::memory_order_relaxed);
                    }
                } guard{&core->detachedInFlight};
                try
                {
                    work();
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR << "gRPC: exception escaped late shutdown "
                                 "delivery: "
                              << e.what();
                }
                catch (...)
                {
                    LOG_ERROR << "gRPC: unknown exception escaped late "
                                 "shutdown delivery";
                }
            });
        }
        catch (...)
        {
            core->detachedInFlight.fetch_sub(1, std::memory_order_relaxed);
        }
        if (spawned.joinable())
        {
            spawned.detach();
            return;
        }
        LOG_ERROR << "gRPC: failed to deliver callback during shutdown";
        return;
    }
    core->detachedInFlight.fetch_sub(1, std::memory_order_relaxed);
    try
    {
        work();
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "gRPC: exception escaped late shutdown delivery: "
                  << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "gRPC: unknown exception escaped late shutdown "
                     "delivery";
    }
}

void deliverGrpcBytesResult(const std::shared_ptr<GrpcDeliveryCore> &core,
                            const GrpcBytesResultCallback &callback,
                            std::string bytes,
                            const GrpcResult &result)
{
    enqueueGrpcDelivery(core,
                        [callback, bytes = std::move(bytes), result]() mutable {
                            deliverGrpcBytesResult(callback,
                                                   std::move(bytes),
                                                   result);
                        });
}

void deliverGrpcMessage(const std::shared_ptr<GrpcDeliveryCore> &core,
                        const GrpcBytesMessageCallback &callback,
                        std::string bytes)
{
    enqueueGrpcDelivery(core,
                        [callback, bytes = std::move(bytes)]() mutable {
                            deliverGrpcMessage(callback, std::move(bytes));
                        });
}

void deliverGrpcFinished(const std::shared_ptr<GrpcDeliveryCore> &core,
                         const GrpcFinishedCallback &callback,
                         const GrpcResult &result)
{
    enqueueGrpcDelivery(core, [callback, result]() {
        deliverGrpcFinished(callback, result);
    });
}

void deliverGrpcException(const std::shared_ptr<GrpcDeliveryCore> &core,
                          const GrpcExceptionCallback &callback,
                          const GrpcException &error)
{
    enqueueGrpcDelivery(core, [callback, error]() {
        deliverGrpcException(callback, error);
    });
}
GrpcUnaryCallState::GrpcUnaryCallState(
    std::shared_ptr<::grpc::Channel> channel,
    std::shared_ptr<::grpc::CompletionQueue> completionQueue,
    std::string method,
    GrpcCallOptions options,
    std::chrono::milliseconds defaultTimeout,
    std::shared_ptr<std::atomic<bool>> shuttingDown,
    int64_t maxResponseBytes,
    GrpcBytesResultCallback resultCallback,
    GrpcExceptionCallback exceptionCallback,
    std::shared_ptr<GrpcDeliveryCore> deliveryCore)
    : channel_(std::move(channel)),
      completionQueue_(std::move(completionQueue)),
      method_(std::move(method)),
      options_(std::move(options)),
      defaultTimeout_(defaultTimeout),
      shuttingDown_(std::move(shuttingDown)),
      maxResponseBytes_(maxResponseBytes),
      resultCallback_(std::move(resultCallback)),
      exceptionCallback_(std::move(exceptionCallback)),
      deliveryCore_(std::move(deliveryCore))
{
}

bool GrpcUnaryCallState::start(std::string requestBytes)
{
    requestBytes_ = std::move(requestBytes);
    ::grpc::Slice requestSlice(requestBytes_.data(),
                               requestBytes_.size(),
                               ::grpc::Slice::STATIC_SLICE);
    requestBuffer_ = ::grpc::ByteBuffer(&requestSlice, 1);
    context_ = makeGrpcClientContext(options_, defaultTimeout_);
    ::grpc::GenericStub stub(channel_);
    reader_ = stub.PrepareUnaryCall(context_.get(),
                                    method_,
                                    requestBuffer_,
                                    completionQueue_.get());
    if (!reader_)
    {
        finished_.store(true, std::memory_order_release);
        startError_ = makeGrpcLocalException(
            GrpcErrorCode::kInternalError,
            method_,
            "failed to prepare unary call");
        return false;
    }
    reader_->StartCall();
    reader_->Finish(&responseBuffer_,
                    &status_,
                    makeGrpcOpTag(GrpcOpKind::kFinish, shared_from_this()));
    return true;
}

void GrpcUnaryCallState::onCompletion(GrpcOpKind kind, bool ok)
{
    if (kind != GrpcOpKind::kFinish)
    {
        return;
    }
    if (finished_.exchange(true))
    {
        return;
    }
    if (ok && status_.ok())
    {
        std::string bytes = bytesFromByteBuffer(responseBuffer_);
        if (grpcRequestBytesExceed(maxResponseBytes_,
                                   bytes.size()))
        {
            deliverGrpcException(
                deliveryCore_,
                exceptionCallback_,
                makeGrpcLocalException(
                    GrpcErrorCode::kResourceExhausted,
                    method_,
                    "response exceeds maxResponseBytes"));
            return;
        }
        deliverGrpcBytesResult(deliveryCore_,
                               resultCallback_,
                               std::move(bytes),
                               resultFromGrpcStatus(status_));
    }
    else if (status_.ok())
    {
        deliverGrpcException(
            deliveryCore_,
            exceptionCallback_,
            makeGrpcLocalException(
                GrpcErrorCode::kCancelled,
                method_,
                "unary call completed without a server status"));
    }
    else
    {
        deliverGrpcException(deliveryCore_,
                             exceptionCallback_,
                             exceptionFromGrpcStatus(method_, status_));
    }
}

void GrpcUnaryCallState::cancel()
{
    if (context_)
    {
        context_->TryCancel();
    }
}
GrpcServerStreamCallState::GrpcServerStreamCallState(
    std::shared_ptr<::grpc::Channel> channel,
    std::shared_ptr<::grpc::CompletionQueue> completionQueue,
    std::string method,
    GrpcCallOptions options,
    std::chrono::milliseconds defaultTimeout,
    std::shared_ptr<std::atomic<bool>> shuttingDown,
    int64_t maxResponseBytes,
    GrpcBytesMessageCallback messageCallback,
    GrpcFinishedCallback finishedCallback,
    GrpcExceptionCallback exceptionCallback,
    std::shared_ptr<GrpcDeliveryCore> deliveryCore)
    : channel_(std::move(channel)),
      completionQueue_(std::move(completionQueue)),
      method_(std::move(method)),
      options_(std::move(options)),
      defaultTimeout_(defaultTimeout),
      shuttingDown_(std::move(shuttingDown)),
      maxResponseBytes_(maxResponseBytes),
      messageCallback_(std::move(messageCallback)),
      finishedCallback_(std::move(finishedCallback)),
      exceptionCallback_(std::move(exceptionCallback)),
      deliveryCore_(std::move(deliveryCore))
{
}

void GrpcServerStreamCallState::finishLocally(GrpcException &&error)
{
    if (finished_.exchange(true))
    {
        return;
    }
    step_.store(Step::kDone);
    deliverGrpcException(deliveryCore_, exceptionCallback_, error);
}

bool GrpcServerStreamCallState::start(std::string requestBytes)
{
    // Own the request payload in a member: requestBuffer_ below is a view
    // into it, and the request is written asynchronously after start()
    // returns (on the kStart completion on the poll thread), so the bytes
    // must outlive this stack frame. Mirrors GrpcUnaryCallState::start.
    requestBytes_ = std::move(requestBytes);
    ::grpc::Slice requestSlice(requestBytes_.data(),
                               requestBytes_.size(),
                               ::grpc::Slice::STATIC_SLICE);
    requestBuffer_ = ::grpc::ByteBuffer(&requestSlice, 1);
    context_ = makeGrpcClientContext(options_, defaultTimeout_);
    ::grpc::GenericStub stub(channel_);
    stream_ = stub.PrepareCall(context_.get(),
                               method_,
                               completionQueue_.get());
    if (!stream_)
    {
        finished_.store(true, std::memory_order_release);
        step_.store(Step::kDone);
        startError_ = makeGrpcLocalException(
            GrpcErrorCode::kInternalError,
            method_,
            "failed to prepare server-streaming call");
        return false;
    }
    step_.store(Step::kStarting);
    stream_->StartCall(makeGrpcOpTag(GrpcOpKind::kStart, shared_from_this()));
    return true;
}

void GrpcServerStreamCallState::beginFinish()
{
    if (finished_.load() || step_.load() == Step::kFinishing ||
        step_.load() == Step::kDone)
    {
        return;
    }
    step_.store(Step::kFinishing);
    if (shuttingDown_->load())
    {
        finishLocally(makeShutdownException(method_));
        return;
    }
    stream_->Finish(&status_,
                    makeGrpcOpTag(GrpcOpKind::kFinish, shared_from_this()));
}

void GrpcServerStreamCallState::deliverTerminal(bool ok)
{
    if (finished_.exchange(true))
    {
        return;
    }
    step_.store(Step::kDone);
    if (terminalError_)
    {
        deliverGrpcException(deliveryCore_,
                             exceptionCallback_,
                             std::move(*terminalError_));
        return;
    }
    if (ok && status_.ok())
    {
        deliverGrpcFinished(deliveryCore_,
                            finishedCallback_,
                            resultFromGrpcStatus(status_));
    }
    else if (status_.ok())
    {
        deliverGrpcException(
            deliveryCore_,
            exceptionCallback_,
            makeGrpcLocalException(
                GrpcErrorCode::kCancelled,
                method_,
                "stream completed without a server status"));
    }
    else
    {
        deliverGrpcException(deliveryCore_,
                             exceptionCallback_,
                             exceptionFromGrpcStatus(method_, status_));
    }
}

void GrpcServerStreamCallState::onCompletion(GrpcOpKind kind, bool ok)
{
    if (finished_.load())
    {
        return;
    }
    switch (kind)
    {
        case GrpcOpKind::kStart:
            if (!ok || shuttingDown_->load())
            {
                beginFinish();
                break;
            }
            step_.store(Step::kWritingRequest);
            stream_->Write(requestBuffer_,
                           makeGrpcOpTag(GrpcOpKind::kWrite,
                                         shared_from_this()));
            break;
        case GrpcOpKind::kWrite:
            if (!ok || shuttingDown_->load())
            {
                beginFinish();
                break;
            }
            step_.store(Step::kWritesDone);
            stream_->WritesDone(makeGrpcOpTag(GrpcOpKind::kWritesDone,
                                              shared_from_this()));
            break;
        case GrpcOpKind::kWritesDone:
            if (!ok || shuttingDown_->load())
            {
                beginFinish();
                break;
            }
            step_.store(Step::kReading);
            stream_->Read(&currentBuffer_,
                          makeGrpcOpTag(GrpcOpKind::kRead,
                                        shared_from_this()));
            break;
        case GrpcOpKind::kRead:
            if (!ok)
            {
                beginFinish();
                break;
            }
            {
                std::string bytes = bytesFromByteBuffer(currentBuffer_);
                if (grpcRequestBytesExceed(maxResponseBytes_, bytes.size()))
                {
                    terminalError_ = makeGrpcLocalException(
                        GrpcErrorCode::kResourceExhausted,
                        method_,
                        "stream message exceeds maxResponseBytes");
                    if (context_)
                    {
                        context_->TryCancel();
                    }
                    beginFinish();
                    break;
                }
                deliverGrpcMessage(deliveryCore_,
                                   messageCallback_,
                                   std::move(bytes));
            }
            if (finished_.load())
            {
                break;
            }
            if (shuttingDown_->load())
            {
                finishLocally(makeShutdownException(method_));
                break;
            }
            stream_->Read(&currentBuffer_,
                          makeGrpcOpTag(GrpcOpKind::kRead,
                                        shared_from_this()));
            break;
        case GrpcOpKind::kFinish:
            deliverTerminal(ok);
            break;
    }
}

void GrpcServerStreamCallState::cancel()
{
    if (context_)
    {
        context_->TryCancel();
    }
}
GrpcClientStreamCallState::GrpcClientStreamCallState(
    std::shared_ptr<::grpc::Channel> channel,
    std::shared_ptr<::grpc::CompletionQueue> completionQueue,
    std::string method,
    GrpcCallOptions options,
    std::chrono::milliseconds defaultTimeout,
    std::shared_ptr<std::atomic<bool>> shuttingDown,
    int64_t maxRequestBytes,
    int64_t maxResponseBytes,
    GrpcBytesResultCallback resultCallback,
    GrpcExceptionCallback exceptionCallback,
    std::shared_ptr<GrpcDeliveryCore> deliveryCore)
    : channel_(std::move(channel)),
      completionQueue_(std::move(completionQueue)),
      method_(std::move(method)),
      options_(std::move(options)),
      defaultTimeout_(defaultTimeout),
      shuttingDown_(std::move(shuttingDown)),
      maxRequestBytes_(maxRequestBytes),
      maxResponseBytes_(maxResponseBytes),
      resultCallback_(std::move(resultCallback)),
      exceptionCallback_(std::move(exceptionCallback)),
      deliveryCore_(std::move(deliveryCore))
{
}

void GrpcClientStreamCallState::finishLocally(GrpcException &&error)
{
    if (finished_.exchange(true))
    {
        return;
    }
    deliverGrpcException(deliveryCore_, exceptionCallback_, error);
}

bool GrpcClientStreamCallState::start()
{
    context_ = makeGrpcClientContext(options_, defaultTimeout_);
    ::grpc::GenericStub stub(channel_);
    stream_ = stub.PrepareCall(context_.get(),
                               method_,
                               completionQueue_.get());
    if (!stream_)
    {
        finished_.store(true, std::memory_order_release);
        startError_ = makeGrpcLocalException(
            GrpcErrorCode::kInternalError,
            method_,
            "failed to prepare client-streaming call");
        return false;
    }
    stream_->StartCall(makeGrpcOpTag(GrpcOpKind::kStart, shared_from_this()));
    return true;
}

bool GrpcClientStreamCallState::enqueueWrite(std::string requestBytes)
{
    if (grpcRequestBytesExceed(maxRequestBytes_, requestBytes.size()))
    {
        cancel();
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (finished_.load() || writesDoneRequested_ || finishIssued_)
        {
            return false;
        }
        if (pendingWriteBytes_ != 0 &&
            requestBytes.size() >
                kMaxPendingWriteBytes - pendingWriteBytes_)
        {
            return false;
        }
        pendingWriteBytes_ += requestBytes.size();
        pendingWrites_.push_back(std::move(requestBytes));
    }
    drive();
    return true;
}

void GrpcClientStreamCallState::requestWritesDone()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        writesDoneRequested_ = true;
    }
    drive();
}

void GrpcClientStreamCallState::drive()
{
    if (shuttingDown_->load(std::memory_order_acquire))
    {
        return;
    }
    bool doWrite = false;
    bool doWritesDone = false;
    ::grpc::ByteBuffer writeBuffer;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || writeOutstanding_ || finishIssued_ ||
            finished_.load())
        {
            return;
        }
        if (!pendingWrites_.empty())
        {
            pendingWriteBytes_ -= pendingWrites_.front().size();
            // Keep the payload alive in a member until the write completes:
            // writeBuffer below is a view into writeBytesOutstanding_, and
            // grpc references it until the kWrite completion. The next drive()
            // only overwrites it after this write's completion cleared
            // writeOutstanding_, so the view never dangles.
            writeBytesOutstanding_ = std::move(pendingWrites_.front());
            pendingWrites_.pop_front();
            writeOutstanding_ = true;
            writeBuffer = byteBufferFromBytes(writeBytesOutstanding_);
            doWrite = true;
        }
        else if (writesDoneRequested_ && !writesDoneIssued_)
        {
            writesDoneIssued_ = true;
            writeOutstanding_ = true;
            doWritesDone = true;
        }
        else
        {
            return;
        }
    }
    if (doWrite)
    {
        stream_->Write(writeBuffer,
                       makeGrpcOpTag(GrpcOpKind::kWrite, shared_from_this()));
    }
    else if (doWritesDone)
    {
        stream_->WritesDone(
            makeGrpcOpTag(GrpcOpKind::kWritesDone, shared_from_this()));
    }
}

void GrpcClientStreamCallState::beginFinish()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (finishIssued_ || finished_.load())
        {
            return;
        }
        finishIssued_ = true;
    }
    if (shuttingDown_->load())
    {
        finishLocally(makeShutdownException(method_));
        return;
    }
    stream_->Finish(&status_,
                    makeGrpcOpTag(GrpcOpKind::kFinish, shared_from_this()));
}

void GrpcClientStreamCallState::onCompletion(GrpcOpKind kind, bool ok)
{
    if (finished_.load())
    {
        return;
    }
    switch (kind)
    {
        case GrpcOpKind::kStart:
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                started_ = true;
            }
            if (!ok)
            {
                beginFinish();
                break;
            }
            drive();
            break;
        }
        case GrpcOpKind::kWrite:
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                writeOutstanding_ = false;
            }
            if (!ok)
            {
                if (shuttingDown_->load())
                {
                    beginFinish();
                    break;
                }
                stream_->Read(&responseBuffer_,
                              makeGrpcOpTag(GrpcOpKind::kRead,
                                            shared_from_this()));
                break;
            }
            drive();
            break;
        }
        case GrpcOpKind::kWritesDone:
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                writeOutstanding_ = false;
            }
            if (shuttingDown_->load())
            {
                beginFinish();
                break;
            }
            stream_->Read(&responseBuffer_,
                          makeGrpcOpTag(GrpcOpKind::kRead,
                                        shared_from_this()));
            break;
        }
        case GrpcOpKind::kRead:
            if (ok)
            {
                responseBytes_ = bytesFromByteBuffer(responseBuffer_);
                if (grpcRequestBytesExceed(maxResponseBytes_,
                                           responseBytes_.size()))
                {
                    responseOversize_ = true;
                }
                else
                {
                    hasResponse_ = true;
                }
            }
            beginFinish();
            break;
        case GrpcOpKind::kFinish:
            if (finished_.exchange(true))
            {
                return;
            }
            if (responseOversize_)
            {
                deliverGrpcException(
                    deliveryCore_,
                    exceptionCallback_,
                    makeGrpcLocalException(
                        GrpcErrorCode::kResourceExhausted,
                        method_,
                        "response exceeds maxResponseBytes"));
            }
            else if (status_.ok() && hasResponse_)
            {
                deliverGrpcBytesResult(deliveryCore_,
                                       resultCallback_,
                                       responseBytes_,
                                       resultFromGrpcStatus(status_));
            }
            else if (status_.ok())
            {
                deliverGrpcException(
                    deliveryCore_,
                    exceptionCallback_,
                    makeGrpcLocalException(
                        GrpcErrorCode::kUnknown,
                        method_,
                        "client-streaming call ended without a response"));
            }
            else
            {
                deliverGrpcException(deliveryCore_,
                                     exceptionCallback_,
                                     exceptionFromGrpcStatus(method_, status_));
            }
            break;
    }
}

void GrpcClientStreamCallState::cancel()
{
    bool idle = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        writesDoneRequested_ = true;
        idle = started_ && !writeOutstanding_ && !finishIssued_ &&
               !finished_.load();
    }
    if (context_)
    {
        context_->TryCancel();
    }
    if (idle)
    {
        beginFinish();
    }
}
GrpcBidiStreamCallState::GrpcBidiStreamCallState(
    std::shared_ptr<::grpc::Channel> channel,
    std::shared_ptr<::grpc::CompletionQueue> completionQueue,
    std::string method,
    GrpcCallOptions options,
    std::chrono::milliseconds defaultTimeout,
    std::shared_ptr<std::atomic<bool>> shuttingDown,
    int64_t maxRequestBytes,
    int64_t maxResponseBytes,
    GrpcBytesMessageCallback messageCallback,
    GrpcFinishedCallback finishedCallback,
    GrpcExceptionCallback exceptionCallback,
    std::shared_ptr<GrpcDeliveryCore> deliveryCore)
    : channel_(std::move(channel)),
      completionQueue_(std::move(completionQueue)),
      method_(std::move(method)),
      options_(std::move(options)),
      defaultTimeout_(defaultTimeout),
      shuttingDown_(std::move(shuttingDown)),
      maxRequestBytes_(maxRequestBytes),
      maxResponseBytes_(maxResponseBytes),
      messageCallback_(std::move(messageCallback)),
      finishedCallback_(std::move(finishedCallback)),
      exceptionCallback_(std::move(exceptionCallback)),
      deliveryCore_(std::move(deliveryCore))
{
}

void GrpcBidiStreamCallState::finishLocally(GrpcException &&error)
{
    if (finished_.exchange(true))
    {
        return;
    }
    deliverGrpcException(deliveryCore_, exceptionCallback_, error);
}

bool GrpcBidiStreamCallState::start()
{
    context_ = makeGrpcClientContext(options_, defaultTimeout_);
    ::grpc::GenericStub stub(channel_);
    stream_ = stub.PrepareCall(context_.get(),
                               method_,
                               completionQueue_.get());
    if (!stream_)
    {
        finished_.store(true, std::memory_order_release);
        startError_ = makeGrpcLocalException(
            GrpcErrorCode::kInternalError,
            method_,
            "failed to prepare bidirectional-streaming call");
        return false;
    }
    stream_->StartCall(makeGrpcOpTag(GrpcOpKind::kStart, shared_from_this()));
    return true;
}

bool GrpcBidiStreamCallState::enqueueWrite(std::string requestBytes)
{
    if (grpcRequestBytesExceed(maxRequestBytes_, requestBytes.size()))
    {
        cancel();
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (finished_.load() || writesDoneRequested_ || finishIssued_)
        {
            return false;
        }
        if (pendingWriteBytes_ != 0 &&
            requestBytes.size() >
                kMaxPendingWriteBytes - pendingWriteBytes_)
        {
            return false;
        }
        pendingWriteBytes_ += requestBytes.size();
        pendingWrites_.push_back(std::move(requestBytes));
    }
    driveWrite();
    return true;
}

void GrpcBidiStreamCallState::requestWritesDone()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        writesDoneRequested_ = true;
    }
    driveWrite();
}

void GrpcBidiStreamCallState::issueRead()
{
    stream_->Read(&currentBuffer_,
                  makeGrpcOpTag(GrpcOpKind::kRead, shared_from_this()));
}

void GrpcBidiStreamCallState::driveWrite()
{
    if (shuttingDown_->load(std::memory_order_acquire))
    {
        return;
    }
    bool doWrite = false;
    bool doWritesDone = false;
    ::grpc::ByteBuffer writeBuffer;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || writeOutstanding_ || finishIssued_ ||
            writeSideDone_ || terminalError_.has_value() ||
            finished_.load())
        {
            return;
        }
        if (!pendingWrites_.empty())
        {
            pendingWriteBytes_ -= pendingWrites_.front().size();
            // Keep the payload alive in a member until the write completes:
            // writeBuffer below is a view into writeBytesOutstanding_, and
            // grpc references it until the kWrite completion. The next
            // driveWrite() only overwrites it after this write's completion
            // cleared writeOutstanding_, so the view never dangles.
            writeBytesOutstanding_ = std::move(pendingWrites_.front());
            pendingWrites_.pop_front();
            writeOutstanding_ = true;
            writeBuffer = byteBufferFromBytes(writeBytesOutstanding_);
            doWrite = true;
        }
        else if (writesDoneRequested_ && !writesDoneIssued_)
        {
            writesDoneIssued_ = true;
            writeOutstanding_ = true;
            doWritesDone = true;
        }
        else
        {
            return;
        }
    }
    if (doWrite)
    {
        stream_->Write(writeBuffer,
                       makeGrpcOpTag(GrpcOpKind::kWrite, shared_from_this()));
    }
    else if (doWritesDone)
    {
        stream_->WritesDone(
            makeGrpcOpTag(GrpcOpKind::kWritesDone, shared_from_this()));
    }
}

void GrpcBidiStreamCallState::maybeFinish()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || finishIssued_ || finished_.load() ||
            readOutstanding_ || writeOutstanding_ || !readDone_ ||
            !writeSideDone_)
        {
            return;
        }
        finishIssued_ = true;
    }
    if (shuttingDown_->load())
    {
        finishLocally(makeShutdownException(method_));
        return;
    }
    stream_->Finish(&status_,
                    makeGrpcOpTag(GrpcOpKind::kFinish, shared_from_this()));
}

void GrpcBidiStreamCallState::onCompletion(GrpcOpKind kind, bool ok)
{
    if (finished_.load())
    {
        return;
    }
    switch (kind)
    {
        case GrpcOpKind::kStart:
        {
            bool failed = !ok;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                started_ = true;
                if (failed)
                {
                    readDone_ = true;
                    writeSideDone_ = true;
                }
                else
                {
                    readOutstanding_ = true;
                }
            }
            if (failed)
            {
                maybeFinish();
                break;
            }
            if (shuttingDown_->load())
            {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    readOutstanding_ = false;
                    readDone_ = true;
                    writeSideDone_ = true;
                }
                maybeFinish();
                break;
            }
            issueRead();
            driveWrite();
            break;
        }
        case GrpcOpKind::kRead:
        {
            bool reissue = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                readOutstanding_ = false;
                if (!ok)
                {
                    readDone_ = true;
                }
            }
            if (ok)
            {
                std::string bytes = bytesFromByteBuffer(currentBuffer_);
                if (grpcRequestBytesExceed(maxResponseBytes_, bytes.size()))
                {
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        terminalError_ = makeGrpcLocalException(
                            GrpcErrorCode::kResourceExhausted,
                            method_,
                            "stream message exceeds maxResponseBytes");
                        readDone_ = true;
                    }
                    if (context_)
                    {
                        context_->TryCancel();
                    }
                    maybeFinish();
                    break;
                }
                deliverGrpcMessage(deliveryCore_,
                                   messageCallback_,
                                   std::move(bytes));
                std::lock_guard<std::mutex> lock(mutex_);
                if (!readDone_ && !finishIssued_ && !finished_.load() &&
                    !shuttingDown_->load())
                {
                    readOutstanding_ = true;
                    reissue = true;
                }
                else if (shuttingDown_->load() && !finished_.load())
                {
                    readDone_ = true;
                }
            }
            if (reissue)
            {
                issueRead();
            }
            else
            {
                maybeFinish();
            }
            break;
        }
        case GrpcOpKind::kWrite:
        {
            bool stopWrite = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                writeOutstanding_ = false;
                stopWrite = !ok || terminalError_.has_value();
                if (stopWrite)
                {
                    writeSideDone_ = true;
                }
            }
            if (!stopWrite)
            {
                driveWrite();
            }
            else
            {
                maybeFinish();
            }
            break;
        }
        case GrpcOpKind::kWritesDone:
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                writeOutstanding_ = false;
                writeSideDone_ = true;
            }
            maybeFinish();
            break;
        }
        case GrpcOpKind::kFinish:
            if (finished_.exchange(true))
            {
                return;
            }
            {
                std::optional<GrpcException> terminalError;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    terminalError = terminalError_;
                }
                if (terminalError)
                {
                    deliverGrpcException(deliveryCore_,
                                         exceptionCallback_,
                                         std::move(*terminalError));
                    break;
                }
            }
            if (ok && status_.ok())
            {
                deliverGrpcFinished(deliveryCore_,
                                    finishedCallback_,
                                    resultFromGrpcStatus(status_));
            }
            else if (status_.ok())
            {
                deliverGrpcException(
                    deliveryCore_,
                    exceptionCallback_,
                    makeGrpcLocalException(
                        GrpcErrorCode::kCancelled,
                        method_,
                        "stream completed without a server status"));
            }
            else
            {
                deliverGrpcException(deliveryCore_,
                                     exceptionCallback_,
                                     exceptionFromGrpcStatus(method_, status_));
            }
            break;
    }
}

void GrpcBidiStreamCallState::cancel()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        writeSideDone_ = true;
        writesDoneRequested_ = true;
    }
    if (context_)
    {
        context_->TryCancel();
    }
    maybeFinish();
}

}
std::shared_ptr<GrpcClient> GrpcClient::newGrpcClient(
    const std::string &target, const GrpcClientOptions &options)
{
    return std::make_shared<GrpcClientImpl>(target, options);
}

GrpcClientImpl::GrpcClientImpl(const std::string &target,
                               const GrpcClientOptions &options)
    : target_(target), options_(options)
{
    if (!internal::isValidGrpcTarget(target_))
    {
        throw GrpcException(
            GrpcErrorCode::kInvalidTarget,
            "gRPC target must be a non-empty libgrpc target without "
            "whitespace (e.g. \"dns:///host:50051\")");
    }
    if (options_.channelCount == 0)
    {
        throw GrpcException(GrpcErrorCode::kInvalidArgument,
                            "gRPC channelCount must be at least 1");
    }
    if (options_.channel.maxReceiveMessageLength > INT_MAX ||
        options_.channel.maxSendMessageLength > INT_MAX)
    {
        throw GrpcException(
            GrpcErrorCode::kInvalidArgument,
            "gRPC message length limits must fit in INT_MAX bytes");
    }
    if (options_.defaultCallTimeout.count() < 0)
    {
        throw GrpcException(GrpcErrorCode::kInvalidArgument,
                            "gRPC defaultCallTimeout must not be negative");
    }
    if (options_.maxRequestBytes < -1 || options_.maxResponseBytes < -1)
    {
        throw GrpcException(
            GrpcErrorCode::kInvalidArgument,
            "gRPC maxRequestBytes/maxResponseBytes must be -1 or >= 0");
    }
    validateChannelAuthority(target_, options_.channel);
    const size_t queueCount =
        std::max<size_t>(1, std::min<size_t>(options_.completionQueueCount, 64));
    options_.completionQueueCount = queueCount;

    channelHolder_ = acquireGrpcChannels(
        target_, options_.channel, options_.channelCount);

    try
    {
        completionQueues_.reserve(queueCount);
        for (size_t i = 0; i < queueCount; ++i)
        {
            completionQueues_.push_back(
                std::make_shared<::grpc::CompletionQueue>());
        }
        deliveryThread_ = std::thread(
            [core = deliveryCore_]() { deliveryLoop(core); });
        pollThreads_.reserve(queueCount);
        for (const auto &queue : completionQueues_)
        {
            pollThreads_.emplace_back(
                [queue]() { pollLoop(queue); });
        }
    }
    catch (const std::exception &e)
    {
        shutdownInternal();
        throw GrpcException(
            GrpcErrorCode::kInternalError,
            std::string("failed to start gRPC completion threads: ") +
                e.what());
    }
    catch (...)
    {
        shutdownInternal();
        throw GrpcException(
            GrpcErrorCode::kInternalError,
            "failed to start gRPC completion threads");
    }
}

GrpcClientImpl::~GrpcClientImpl()
{
    shutdownInternal();
}

void GrpcClientImpl::shutdownInternal()
{
    if (shutdownStarted_.exchange(true))
    {
        return;
    }
    shuttingDownFlag_->store(true, std::memory_order_release);
    LOG_DEBUG << "gRPC client shutting down target=" << target_;
    cancelAllLiveCalls();
    for (const auto &queue : completionQueues_)
    {
        if (queue)
        {
            queue->Shutdown();
        }
    }
    for (auto &thread : pollThreads_)
    {
        if (!thread.joinable())
        {
            continue;
        }
        if (thread.get_id() == std::this_thread::get_id())
        {
            LOG_ERROR << "gRPC client destroyed on its own poll thread; "
                         "detaching poll thread for target="
                      << target_;
            thread.detach();
        }
        else
        {
            thread.join();
        }
    }
    pollThreads_.clear();
    {
        std::lock_guard<std::mutex> lock(deliveryCore_->mutex);
        deliveryCore_->stop = true;
    }
    deliveryCore_->cv.notify_all();
    if (deliveryThread_.joinable())
    {
        if (deliveryThread_.get_id() == std::this_thread::get_id())
        {
            LOG_ERROR << "gRPC client destroyed on its delivery thread; "
                         "detaching delivery thread for target="
                      << target_;
            deliveryThread_.detach();
        }
        else
        {
            deliveryThread_.join();
        }
    }
}

void GrpcClientImpl::pollLoop(
    std::shared_ptr<::grpc::CompletionQueue> queue)
{
    void *tag = nullptr;
    bool ok = false;
    while (queue->Next(&tag, &ok))
    {
        if (!tag)
        {
            continue;
        }
        auto *raw = static_cast<internal::GrpcOpTag *>(tag);
        if (raw->magic != internal::kGrpcOpTagMagic)
        {
            LOG_ERROR << "gRPC poll thread received a foreign completion "
                         "tag on a drogon gRPC completion queue";
            continue;
        }
        std::unique_ptr<internal::GrpcOpTag> holder(raw);
        try
        {
            if (holder->call)
            {
                holder->call->onCompletion(holder->kind, ok);
            }
        }
        catch (const std::exception &e)
        {
            LOG_ERROR << "gRPC: exception escaped completion handler: "
                      << e.what();
        }
        catch (...)
        {
            LOG_ERROR << "gRPC: unknown exception escaped completion "
                         "handler";
        }
    }
}

void GrpcClientImpl::deliveryLoop(
    std::shared_ptr<internal::GrpcDeliveryCore> core)
{
    for (;;)
    {
        std::function<void()> work;
        {
            std::unique_lock<std::mutex> lock(core->mutex);
            core->cv.wait(lock, [&core]() {
                return core->stop || !core->queue.empty();
            });
            if (!core->queue.empty())
            {
                work = std::move(core->queue.front());
                core->queue.pop_front();
            }
            else if (core->stop)
            {
                return;
            }
        }
        if (work)
        {
            try
            {
                work();
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "gRPC: exception escaped async delivery: "
                          << e.what();
            }
            catch (...)
            {
                LOG_ERROR << "gRPC: unknown exception escaped async "
                             "delivery";
            }
        }
    }
}

void GrpcClientImpl::deliverExceptionAsync(GrpcException &&error,
                                           GrpcExceptionCallback &&callback)
{
    if (!callback)
    {
        return;
    }
    auto work = [callback = std::move(callback),
                 error = std::move(error)]() mutable {
        internal::deliverGrpcException(callback, error);
    };
    internal::enqueueGrpcDelivery(deliveryCore_, std::move(work));
}

void GrpcClientImpl::guardSyncCallOnLoopThread(
    const std::string &method,
    const GrpcCallOptions &options) const
{
    if (ultrantor::EventLoop::getEventLoopOfCurrentThread() == nullptr ||
        options.effectiveDeadline().has_value() ||
        options_.defaultCallTimeout.count() > 0)
    {
        return;
    }
    GrpcClient::guardSyncCallOnLoopThread(method, options);
}

void GrpcClientImpl::registerCall(
    const std::shared_ptr<internal::GrpcCallBase> &call)
{
    std::lock_guard<std::mutex> lock(liveMutex_);
    liveCalls_.erase(
        std::remove_if(liveCalls_.begin(),
                       liveCalls_.end(),
                       [](const std::weak_ptr<internal::GrpcCallBase> &weak) {
                           return weak.expired();
                       }),
        liveCalls_.end());
    liveCalls_.emplace_back(call);
}

void GrpcClientImpl::cancelAllLiveCalls()
{
    std::vector<std::weak_ptr<internal::GrpcCallBase>> live;
    {
        std::lock_guard<std::mutex> lock(liveMutex_);
        live = liveCalls_;
    }
    for (const auto &weak : live)
    {
        if (auto call = weak.lock())
        {
            call->cancel();
        }
    }
}

std::shared_ptr<::grpc::CompletionQueue>
GrpcClientImpl::nextCompletionQueue()
{
    const size_t index =
        nextQueue_.fetch_add(1, std::memory_order_relaxed) %
        completionQueues_.size();
    return completionQueues_[index];
}

std::shared_ptr<::grpc::Channel> GrpcClientImpl::nextChannel()
{
    const size_t index =
        nextChannelIndex_.fetch_add(1, std::memory_order_relaxed) %
        channelHolder_->channels.size();
    return channelHolder_->channels[index];
}

bool GrpcClientImpl::validateStart(const std::string &method,
                                   const GrpcCallOptions &options,
                                   GrpcExceptionCallback &exceptionCallback)
{
    const std::string normalized = internal::normalizeGrpcMethod(method);
    const size_t slash = normalized.find('/', 1);
    const bool shapeOk = slash != std::string::npos && slash > 1 &&
                         slash + 1 < normalized.size();
    auto reject = [this, &exceptionCallback](
                      GrpcException &&error) {
        GrpcExceptionCallback callback = exceptionCallback;
        deliverExceptionAsync(std::move(error), std::move(callback));
        return false;
    };
    if (shuttingDownFlag_->load(std::memory_order_acquire))
    {
        return reject(makeShutdownException(method));
    }
    if (method.empty() || !shapeOk)
    {
        return reject(internal::makeGrpcLocalException(
            GrpcErrorCode::kInvalidArgument,
            method,
            "method must have the form "
            "package.Service/Method (leading '/' optional)"));
    }
    if (options.timeout.count() < 0)
    {
        return reject(internal::makeGrpcLocalException(
            GrpcErrorCode::kInvalidArgument,
            method,
            "timeout must not be negative"));
    }
    if (options.drogonDeadline && !options.drogonDeadline->isNone() &&
        options.drogonDeadline->expired())
    {
        return reject(internal::makeGrpcLocalException(
            GrpcErrorCode::kDeadlineExceeded,
            method,
            "deadline exceeded before call start"));
    }
    if (auto metadataError =
            internal::grpcMetadataValidationError(options.metadata))
    {
        return reject(internal::makeGrpcLocalException(
            GrpcErrorCode::kInvalidArgument, method, *metadataError));
    }
    return true;
}

bool GrpcClientImpl::validateRequestSize(
    const std::string &method,
    size_t requestBytes,
    GrpcExceptionCallback &exceptionCallback)
{
    if (!internal::grpcRequestBytesExceed(maxRequestBytes(), requestBytes))
    {
        return true;
    }
    GrpcExceptionCallback callback = exceptionCallback;
    deliverExceptionAsync(
        internal::makeGrpcLocalException(
            GrpcErrorCode::kResourceExhausted,
            method,
            "serialized request exceeds maxRequestBytes"),
        std::move(callback));
    return false;
}

bool GrpcClientImpl::waitForConnected(std::chrono::milliseconds timeout)
{
    if (!channelHolder_ || channelHolder_->channels.empty())
    {
        return false;
    }
    const auto startedAt = std::chrono::steady_clock::now();
    auto backoff = std::chrono::milliseconds(100);
    for (;;)
    {
        bool allReady = true;
        for (const auto &channel : channelHolder_->channels)
        {
            const auto state = channel->GetState(true);
            if (state == GRPC_CHANNEL_READY)
            {
                continue;
            }
            if (state == GRPC_CHANNEL_SHUTDOWN)
            {
                return false;
            }
            allReady = false;
        }
        if (allReady)
        {
            return true;
        }
        const auto elapsed = std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                       startedAt);
        if (elapsed >= timeout)
        {
            return false;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                timeout - elapsed);
        std::this_thread::sleep_for(
            std::min(backoff,
                     remaining > std::chrono::milliseconds(0)
                         ? remaining
                         : std::chrono::milliseconds(1)));
        backoff = std::min(backoff * 2, std::chrono::milliseconds(1000));
    }
}

std::shared_ptr<void> GrpcClientImpl::channelHandle() const noexcept
{
    if (!channelHolder_ || channelHolder_->channels.empty())
    {
        return {};
    }
    return std::static_pointer_cast<void>(
        channelHolder_->channels.front());
}

GrpcCallHandlePtr GrpcClientImpl::startUnaryCall(
    const std::string &method,
    std::string requestBytes,
    const GrpcCallOptions &options,
    GrpcBytesResultCallback &&resultCallback,
    GrpcExceptionCallback &&exceptionCallback)
{
    if (!validateStart(method, options, exceptionCallback))
    {
        return {};
    }
    if (!validateRequestSize(method, requestBytes.size(), exceptionCallback))
    {
        return {};
    }
    auto exceptionCallbackCopy = exceptionCallback;
    auto state = std::make_shared<internal::GrpcUnaryCallState>(
        nextChannel(),
        nextCompletionQueue(),
        internal::normalizeGrpcMethod(method),
        options,
        options_.defaultCallTimeout,
        shuttingDownFlag_,
        maxResponseBytes(),
        std::move(resultCallback),
        std::move(exceptionCallback),
        deliveryCore_);
    registerCall(state);
    if (!state->start(std::move(requestBytes)))
    {
        if (auto error = state->takeStartError())
        {
            deliverExceptionAsync(std::move(*error),
                                  std::move(exceptionCallbackCopy));
        }
    }
    return std::make_shared<internal::GrpcCallHandleImpl<
        internal::GrpcUnaryCallState>>(state);
}

GrpcCallHandlePtr GrpcClientImpl::startServerStreamCall(
    const std::string &method,
    std::string requestBytes,
    const GrpcCallOptions &options,
    GrpcBytesMessageCallback &&messageCallback,
    GrpcFinishedCallback &&finishedCallback,
    GrpcExceptionCallback &&exceptionCallback)
{
    if (!validateStart(method, options, exceptionCallback))
    {
        return {};
    }
    if (!validateRequestSize(method, requestBytes.size(), exceptionCallback))
    {
        return {};
    }
    auto exceptionCallbackCopy = exceptionCallback;
    auto state = std::make_shared<internal::GrpcServerStreamCallState>(
        nextChannel(),
        nextCompletionQueue(),
        internal::normalizeGrpcMethod(method),
        options,
        options_.defaultCallTimeout,
        shuttingDownFlag_,
        maxResponseBytes(),
        std::move(messageCallback),
        std::move(finishedCallback),
        std::move(exceptionCallback),
        deliveryCore_);
    registerCall(state);
    if (!state->start(std::move(requestBytes)))
    {
        if (auto error = state->takeStartError())
        {
            deliverExceptionAsync(std::move(*error),
                                  std::move(exceptionCallbackCopy));
        }
    }
    return std::make_shared<internal::GrpcCallHandleImpl<
        internal::GrpcServerStreamCallState>>(state);
}

std::shared_ptr<GrpcClientStreamHandleBase>
GrpcClientImpl::startClientStreamCall(
    const std::string &method,
    const GrpcCallOptions &options,
    GrpcBytesResultCallback &&resultCallback,
    GrpcExceptionCallback &&exceptionCallback)
{
    if (!validateStart(method, options, exceptionCallback))
    {
        return {};
    }
    auto exceptionCallbackCopy = exceptionCallback;
    auto state = std::make_shared<internal::GrpcClientStreamCallState>(
        nextChannel(),
        nextCompletionQueue(),
        internal::normalizeGrpcMethod(method),
        options,
        options_.defaultCallTimeout,
        shuttingDownFlag_,
        maxRequestBytes(),
        maxResponseBytes(),
        std::move(resultCallback),
        std::move(exceptionCallback),
        deliveryCore_);
    registerCall(state);
    if (!state->start())
    {
        if (auto error = state->takeStartError())
        {
            deliverExceptionAsync(std::move(*error),
                                  std::move(exceptionCallbackCopy));
        }
    }
    return std::make_shared<internal::GrpcClientStreamHandleImpl>(state);
}

std::shared_ptr<GrpcBidiStreamHandleBase> GrpcClientImpl::startBidiStreamCall(
    const std::string &method,
    const GrpcCallOptions &options,
    GrpcBytesMessageCallback &&messageCallback,
    GrpcFinishedCallback &&finishedCallback,
    GrpcExceptionCallback &&exceptionCallback)
{
    if (!validateStart(method, options, exceptionCallback))
    {
        return {};
    }
    auto exceptionCallbackCopy = exceptionCallback;
    auto state = std::make_shared<internal::GrpcBidiStreamCallState>(
        nextChannel(),
        nextCompletionQueue(),
        internal::normalizeGrpcMethod(method),
        options,
        options_.defaultCallTimeout,
        shuttingDownFlag_,
        maxRequestBytes(),
        maxResponseBytes(),
        std::move(messageCallback),
        std::move(finishedCallback),
        std::move(exceptionCallback),
        deliveryCore_);
    registerCall(state);
    if (!state->start())
    {
        if (auto error = state->takeStartError())
        {
            deliverExceptionAsync(std::move(*error),
                                  std::move(exceptionCallbackCopy));
        }
    }
    return std::make_shared<internal::GrpcBidiStreamHandleImpl>(state);
}

}
}
