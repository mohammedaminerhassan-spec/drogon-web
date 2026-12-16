#pragma once

#include <drogon/exports.h>
#include <drogon/utils/Deadline.h>
#include <drogon/grpc/GrpcException.h>
#include <drogon/grpc/GrpcResult.h>
#include <google/protobuf/message_lite.h>
#include <ultrantor/net/EventLoop.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef __cpp_impl_coroutine
#include <drogon/utils/coroutine.h>
#include <ultrantor/utils/Logger.h>
#endif

namespace drogon
{
namespace grpc
{

namespace internal
{
inline std::optional<std::chrono::system_clock::time_point>
grpcDeadlineFromNowSaturating(std::chrono::milliseconds timeout)
{
    if (timeout.count() <= 0)
    {
        return std::nullopt;
    }
    const auto now = std::chrono::system_clock::now();
    const auto headroom = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::duration::max() - now.time_since_epoch());
    if (timeout > headroom)
    {
        return std::nullopt;
    }
    return now + timeout;
}
inline constexpr size_t kGrpcMaxMetadataEntries = 64;
inline constexpr size_t kGrpcMaxMetadataKeyBytes = 128;
inline constexpr size_t kGrpcMaxMetadataValueBytes = 8192;
inline std::optional<std::string> grpcMetadataValidationError(
    const std::map<std::string, std::string> &metadata)
{
    if (metadata.size() > kGrpcMaxMetadataEntries)
    {
        return "too many metadata entries (max " +
               std::to_string(kGrpcMaxMetadataEntries) + ")";
    }
    for (const auto &entry : metadata)
    {
        const std::string &key = entry.first;
        const std::string &value = entry.second;
        if (key.empty() || key.size() > kGrpcMaxMetadataKeyBytes)
        {
            return "invalid metadata key length";
        }
        if (key.front() == ':')
        {
            return "metadata key must not start with ':' "
                   "(pseudo-header): " +
                   key;
        }
        if (key.rfind("grpc-", 0) == 0)
        {
            return "metadata key uses the reserved \"grpc-\" prefix: " +
                   key;
        }
        for (char ch : key)
        {
            const bool ok = (ch >= 'a' && ch <= 'z') ||
                            (ch >= '0' && ch <= '9') || ch == '-' ||
                            ch == '_' || ch == '.';
            if (!ok)
            {
                return "metadata key is not a lowercase token "
                       "[a-z0-9._-]: " +
                       key;
            }
        }
        if (value.size() > kGrpcMaxMetadataValueBytes)
        {
            return "metadata value for key '" + key +
                   "' exceeds the maximum size";
        }
        for (unsigned char ch : value)
        {
            if (ch == '\r' || ch == '\n' || ch == '\0' ||
                (ch < 0x20 && ch != '\t') || ch == 0x7f)
            {
                return "metadata value for key '" + key +
                       "' contains CR/LF/NUL/CTL bytes";
            }
        }
    }
    return std::nullopt;
}
inline bool grpcRequestBytesExceed(int64_t cap, size_t size) noexcept
{
    return cap >= 0 && size > static_cast<size_t>(cap);
}

}
inline constexpr int64_t kGrpcDefaultMaxReceiveMessageBytes = 4 * 1024 * 1024;
struct GrpcCallOptions
{
    std::chrono::milliseconds timeout{0};
    std::chrono::system_clock::time_point deadline{};
    bool hasDeadline{false};
    std::optional<Deadline> drogonDeadline;
    std::map<std::string, std::string> metadata;

    GrpcCallOptions &withTimeout(std::chrono::milliseconds value)
    {
        timeout = value;
        return *this;
    }
    GrpcCallOptions &withDeadline(
        std::chrono::system_clock::time_point value)
    {
        deadline = value;
        hasDeadline = true;
        return *this;
    }
    GrpcCallOptions &withDeadline(const Deadline &value)
    {
        drogonDeadline = value;
        return *this;
    }
    GrpcCallOptions &withMetadata(std::string key, std::string value)
    {
        metadata[std::move(key)] = std::move(value);
        return *this;
    }
    std::optional<std::chrono::system_clock::time_point> effectiveDeadline()
        const
    {
        if (drogonDeadline && !drogonDeadline->isNone())
        {
            if (drogonDeadline->expired())
            {
                return std::chrono::system_clock::time_point::min();
            }
            auto remaining = std::chrono::duration_cast<
                std::chrono::milliseconds>(drogonDeadline->remaining());
            if (remaining.count() <= 0)
            {
                return std::chrono::system_clock::now();
            }
            return internal::grpcDeadlineFromNowSaturating(remaining);
        }
        if (hasDeadline)
        {
            return deadline;
        }
        return internal::grpcDeadlineFromNowSaturating(timeout);
    }
};
struct GrpcChannelOptions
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
    std::chrono::milliseconds keepAliveTime{0};
    std::chrono::milliseconds keepAliveTimeout{0};
    int keepAlivePermitWithoutCalls{-1};
    int http2MaxPingsWithoutData{-1};
    std::chrono::milliseconds http2MinPingIntervalWithoutData{0};
    int initialWindowSize{-1};
    int64_t maxReceiveMessageLength{-1};
    int64_t maxSendMessageLength{-1};
    std::string serviceConfigJson;
    std::string defaultAuthority;
    std::string userAgent;
};

struct GrpcClientOptions
{
    GrpcChannelOptions channel;
    size_t completionQueueCount{2};
    size_t channelCount{1};
    // Default per-call deadline. 0 (the default) means NO deadline: calls
    // never time out on their own, and the synchronous APIs (callUnarySync
    // etc.) then block until the server replies — which is refused on
    // event-loop threads (see guardSyncCallOnLoopThread). Set a nonzero
    // default for defense in depth.
    std::chrono::milliseconds defaultCallTimeout{0};
    int64_t maxRequestBytes{-1};
    int64_t maxResponseBytes{-1};
};
using GrpcBytesResultCallback =
    std::function<void(std::string , const GrpcResult &)>;
using GrpcBytesMessageCallback = std::function<void(std::string)>;
using GrpcFinishedCallback = std::function<void(const GrpcResult &)>;
template <typename Resp>
using GrpcUnaryResultCallback =
    std::function<void(const Resp &, const GrpcResult &)>;
template <typename Resp>
using GrpcMessageCallback = std::function<void(const Resp &)>;
class DROGON_EXPORT GrpcCallHandle
{
  public:
    virtual ~GrpcCallHandle() = default;
    virtual void cancel() = 0;
    virtual bool finished() const noexcept = 0;
};

using GrpcCallHandlePtr = std::shared_ptr<GrpcCallHandle>;
class DROGON_EXPORT GrpcClientStreamHandleBase : public GrpcCallHandle
{
  public:
    virtual bool writeBytes(std::string requestBytes) = 0;
    virtual void writesDone() = 0;
};
class DROGON_EXPORT GrpcBidiStreamHandleBase : public GrpcCallHandle
{
  public:
    virtual bool writeBytes(std::string requestBytes) = 0;
    virtual void writesDone() = 0;
};

namespace internal
{

template <typename Message>
bool serializeGrpcMessage(const Message &message, std::string *out)
{
    static_assert(
        std::is_base_of<::google::protobuf::MessageLite,
                        std::decay_t<Message>>::value,
        "gRPC request/response types must derive from "
        "google::protobuf::MessageLite");
    return message.SerializeToString(out);
}

template <typename Message>
bool parseGrpcMessage(const std::string &bytes, Message *out)
{
    static_assert(
        std::is_base_of<::google::protobuf::MessageLite,
                        std::decay_t<Message>>::value,
        "gRPC request/response types must derive from "
        "google::protobuf::MessageLite");
    return out->ParseFromString(bytes);
}

inline GrpcException makeGrpcLocalException(GrpcErrorCode code,
                                            const std::string &method,
                                            const std::string &detail)
{
    std::string message = detail;
    if (!method.empty())
    {
        message = method + ": " + detail;
    }
    return GrpcException(code, -1, method, std::move(message));
}
inline GrpcExceptionCallback wrapGrpcExceptionCallbackOnce(
    GrpcExceptionCallback callback,
    std::shared_ptr<std::atomic<bool>> delivered)
{
    return [callback = std::move(callback),
            delivered = std::move(delivered)](const GrpcException &error) {
        if (callback && !delivered->exchange(true))
        {
            callback(error);
        }
    };
}

}
template <typename Req, typename Resp>
class GrpcClientStreamHandleT
{
  public:
    GrpcClientStreamHandleT(
        std::shared_ptr<GrpcClientStreamHandleBase> inner,
        GrpcExceptionCallback localErrorCallback = {},
        std::shared_ptr<std::atomic<bool>> errorDelivered = nullptr,
        int64_t maxRequestBytes = -1,
        std::string method = "")
        : inner_(std::move(inner)),
          localErrorCallback_(std::move(localErrorCallback)),
          errorDelivered_(std::move(errorDelivered)),
          maxRequestBytes_(maxRequestBytes),
          method_(std::move(method))
    {
    }
    bool write(const Req &request)
    {
        if (!inner_)
        {
            return false;
        }
        std::string bytes;
        if (!internal::serializeGrpcMessage(request, &bytes))
        {
            if (localErrorCallback_)
            {
                localErrorCallback_(internal::makeGrpcLocalException(
                    GrpcErrorCode::kSerialization,
                    method_,
                    "failed to serialize client-streaming request"));
            }
            inner_->cancel();
            return false;
        }
        if (internal::grpcRequestBytesExceed(maxRequestBytes_, bytes.size()))
        {
            if (localErrorCallback_)
            {
                localErrorCallback_(internal::makeGrpcLocalException(
                    GrpcErrorCode::kResourceExhausted,
                    method_,
                    "serialized request exceeds maxRequestBytes"));
            }
            inner_->cancel();
            return false;
        }
        return inner_->writeBytes(std::move(bytes));
    }
    bool writeBytes(std::string requestBytes)
    {
        if (!inner_ ||
            internal::grpcRequestBytesExceed(maxRequestBytes_,
                                             requestBytes.size()))
        {
            return false;
        }
        return inner_->writeBytes(std::move(requestBytes));
    }

    void failWriteAndCancel(GrpcErrorCode code, const std::string &detail)
    {
        bool deliver = true;
        if (errorDelivered_)
        {
            deliver = !errorDelivered_->exchange(true);
        }
        if (deliver && localErrorCallback_)
        {
            localErrorCallback_(
                internal::makeGrpcLocalException(code, method_, detail));
        }
        if (inner_)
        {
            inner_->cancel();
        }
    }

    void writesDone()
    {
        if (inner_)
        {
            inner_->writesDone();
        }
    }
    void cancel()
    {
        if (inner_)
        {
            inner_->cancel();
        }
    }
    bool finished() const noexcept
    {
        return !inner_ || inner_->finished();
    }
    explicit operator bool() const noexcept
    {
        return inner_ != nullptr;
    }

  private:
    std::shared_ptr<GrpcClientStreamHandleBase> inner_;
    GrpcExceptionCallback localErrorCallback_;
    std::shared_ptr<std::atomic<bool>> errorDelivered_;
    int64_t maxRequestBytes_{-1};
    std::string method_;
};
template <typename Req, typename Resp>
class GrpcBidiStreamHandleT
{
  public:
    explicit GrpcBidiStreamHandleT(
        std::shared_ptr<GrpcBidiStreamHandleBase> inner,
        int64_t maxRequestBytes = -1)
        : inner_(std::move(inner)), maxRequestBytes_(maxRequestBytes)
    {
    }
    bool write(const Req &request)
    {
        if (!inner_)
        {
            return false;
        }
        std::string bytes;
        if (!internal::serializeGrpcMessage(request, &bytes) ||
            internal::grpcRequestBytesExceed(maxRequestBytes_, bytes.size()))
        {
            inner_->cancel();
            return false;
        }
        return inner_->writeBytes(std::move(bytes));
    }

    void writesDone()
    {
        if (inner_)
        {
            inner_->writesDone();
        }
    }
    void cancel()
    {
        if (inner_)
        {
            inner_->cancel();
        }
    }
    bool finished() const noexcept
    {
        return !inner_ || inner_->finished();
    }
    explicit operator bool() const noexcept
    {
        return inner_ != nullptr;
    }

  private:
    std::shared_ptr<GrpcBidiStreamHandleBase> inner_;
    int64_t maxRequestBytes_{-1};
};

#ifdef __cpp_impl_coroutine
namespace internal
{
template <typename Resp>
struct [[nodiscard]] GrpcUnaryAwaiter : public CallbackAwaiter<Resp>
{
    using GrpcFunction = std::function<void(
        GrpcUnaryResultCallback<Resp> &&, GrpcExceptionCallback &&)>;

    explicit GrpcUnaryAwaiter(GrpcFunction &&function)
        : function_(std::move(function))
    {
    }

    void await_suspend(std::coroutine_handle<> handle)
    {
        function_(
            [handle, this](const Resp &response, const GrpcResult &) {
                this->setValue(response);
                handle.resume();
            },
            [handle, this](const GrpcException &e) {
                LOG_ERROR << e.what();
                this->setException(std::make_exception_ptr(e));
                handle.resume();
            });
    }

  private:
    GrpcFunction function_;
};
}
#endif
class DROGON_EXPORT GrpcClient
{
  public:
    static std::shared_ptr<GrpcClient> newGrpcClient(
        const std::string &target, const GrpcClientOptions &options = {});

    virtual ~GrpcClient() = default;

    virtual const std::string &target() const noexcept = 0;
    virtual size_t completionQueueCount() const noexcept = 0;
    virtual size_t channelCount() const noexcept = 0;
    virtual int64_t maxRequestBytes() const noexcept = 0;
    virtual int64_t maxResponseBytes() const noexcept = 0;
    virtual bool waitForConnected(std::chrono::milliseconds timeout) = 0;
    virtual std::shared_ptr<void> channelHandle() const noexcept = 0;
    virtual GrpcCallHandlePtr startUnaryCall(
        const std::string &method,
        std::string requestBytes,
        const GrpcCallOptions &options,
        GrpcBytesResultCallback &&resultCallback,
        GrpcExceptionCallback &&exceptionCallback) = 0;

    virtual GrpcCallHandlePtr startServerStreamCall(
        const std::string &method,
        std::string requestBytes,
        const GrpcCallOptions &options,
        GrpcBytesMessageCallback &&messageCallback,
        GrpcFinishedCallback &&finishedCallback,
        GrpcExceptionCallback &&exceptionCallback) = 0;

    virtual std::shared_ptr<GrpcClientStreamHandleBase> startClientStreamCall(
        const std::string &method,
        const GrpcCallOptions &options,
        GrpcBytesResultCallback &&resultCallback,
        GrpcExceptionCallback &&exceptionCallback) = 0;

    virtual std::shared_ptr<GrpcBidiStreamHandleBase> startBidiStreamCall(
        const std::string &method,
        const GrpcCallOptions &options,
        GrpcBytesMessageCallback &&messageCallback,
        GrpcFinishedCallback &&finishedCallback,
        GrpcExceptionCallback &&exceptionCallback) = 0;
    template <typename Req, typename Resp>
    GrpcCallHandlePtr callUnary(const std::string &method,
                                const Req &request,
                                GrpcUnaryResultCallback<Resp> &&resultCallback,
                                GrpcExceptionCallback &&exceptionCallback,
                                const GrpcCallOptions &options = {})
    {
        std::string requestBytes;
        if (!internal::serializeGrpcMessage(request, &requestBytes))
        {
            failAsync(internal::makeGrpcLocalException(
                          GrpcErrorCode::kSerialization,
                          method,
                          "failed to serialize unary request"),
                      std::move(exceptionCallback));
            return {};
        }
        if (internal::grpcRequestBytesExceed(maxRequestBytes(),
                                             requestBytes.size()))
        {
            failAsync(internal::makeGrpcLocalException(
                          GrpcErrorCode::kResourceExhausted,
                          method,
                          "serialized request exceeds maxRequestBytes"),
                      std::move(exceptionCallback));
            return {};
        }
        auto userExceptionCallback = exceptionCallback;
        auto bytesCallback =
            [resultCallback = std::move(resultCallback),
             userExceptionCallback,
             method](std::string responseBytes, const GrpcResult &result) mutable {
                Resp response;
                if (!internal::parseGrpcMessage(responseBytes, &response))
                {
                    if (userExceptionCallback)
                    {
                        userExceptionCallback(
                            internal::makeGrpcLocalException(
                                GrpcErrorCode::kSerialization,
                                method,
                                "failed to parse unary response"));
                    }
                    return;
                }
                if (resultCallback)
                {
                    resultCallback(response, result);
                }
            };
        return startUnaryCall(method,
                              std::move(requestBytes),
                              options,
                              std::move(bytesCallback),
                              std::move(exceptionCallback));
    }
    template <typename Req, typename Resp>
    GrpcCallHandlePtr callServerStream(
        const std::string &method,
        const Req &request,
        GrpcMessageCallback<Resp> &&messageCallback,
        GrpcFinishedCallback &&finishedCallback,
        GrpcExceptionCallback &&exceptionCallback,
        const GrpcCallOptions &options = {})
    {
        std::string requestBytes;
        if (!internal::serializeGrpcMessage(request, &requestBytes))
        {
            failAsync(internal::makeGrpcLocalException(
                          GrpcErrorCode::kSerialization,
                          method,
                          "failed to serialize server-streaming request"),
                      std::move(exceptionCallback));
            return {};
        }
        if (internal::grpcRequestBytesExceed(maxRequestBytes(),
                                             requestBytes.size()))
        {
            failAsync(internal::makeGrpcLocalException(
                          GrpcErrorCode::kResourceExhausted,
                          method,
                          "serialized request exceeds maxRequestBytes"),
                      std::move(exceptionCallback));
            return {};
        }
        auto dead = std::make_shared<std::atomic<bool>>(false);
        auto onceExceptionFlag = std::make_shared<std::atomic<bool>>(false);
        auto onceException =
            [exceptionCallback = std::move(exceptionCallback),
             onceExceptionFlag,
             dead](const GrpcException &error) mutable {
                dead->store(true);
                if (exceptionCallback && !onceExceptionFlag->exchange(true))
                {
                    exceptionCallback(error);
                }
            };
        auto bytesMessageCallback =
            [messageCallback = std::move(messageCallback),
             onceException,
             method,
             dead](std::string messageBytes) mutable {
                if (dead->load())
                {
                    return;
                }
                Resp response;
                if (!internal::parseGrpcMessage(messageBytes, &response))
                {
                    onceException(internal::makeGrpcLocalException(
                        GrpcErrorCode::kSerialization,
                        method,
                        "failed to parse server-stream message"));
                    return;
                }
                if (messageCallback)
                {
                    messageCallback(response);
                }
            };
        auto finishedOnce = [finishedCallback = std::move(finishedCallback),
                             dead](const GrpcResult &result) mutable {
            if (!dead->exchange(true) && finishedCallback)
            {
                finishedCallback(result);
            }
        };
        return startServerStreamCall(method,
                                     std::move(requestBytes),
                                     options,
                                     std::move(bytesMessageCallback),
                                     std::move(finishedOnce),
                                     std::move(onceException));
    }
    template <typename Req, typename Resp>
    std::shared_ptr<GrpcClientStreamHandleT<Req, Resp>> startClientStream(
        const std::string &method,
        GrpcUnaryResultCallback<Resp> &&resultCallback,
        GrpcExceptionCallback &&exceptionCallback,
        const GrpcCallOptions &options = {})
    {
        auto delivered = std::make_shared<std::atomic<bool>>(false);
        auto onceException = internal::wrapGrpcExceptionCallbackOnce(
            exceptionCallback, delivered);
        auto userExceptionCallback = onceException;
        auto bytesCallback =
            [resultCallback = std::move(resultCallback),
             userExceptionCallback,
             method](std::string responseBytes, const GrpcResult &result) mutable {
                Resp response;
                if (!internal::parseGrpcMessage(responseBytes, &response))
                {
                    if (userExceptionCallback)
                    {
                        userExceptionCallback(
                            internal::makeGrpcLocalException(
                                GrpcErrorCode::kSerialization,
                                method,
                                "failed to parse client-stream response"));
                    }
                    return;
                }
                if (resultCallback)
                {
                    resultCallback(response, result);
                }
            };
        // startClientStreamCall takes the exception callback by rvalue
        // reference; pass a copy so the handle below (and the lambda's
        // captured userExceptionCallback) keep valid copies. The
        // once-wrapper shares its delivered-state across copies, so
        // exactly-once semantics are preserved.
        auto callException = onceException;
        auto inner = startClientStreamCall(method,
                                           options,
                                           std::move(bytesCallback),
                                           std::move(callException));
        if (!inner)
        {
            return {};
        }
        return std::make_shared<GrpcClientStreamHandleT<Req, Resp>>(
            std::move(inner),
            onceException,
            delivered,
            maxRequestBytes(),
            method);
    }
    template <typename Req, typename Resp>
    std::shared_ptr<GrpcClientStreamHandleT<Req, Resp>> callClientStream(
        const std::string &method,
        const std::vector<Req> &requests,
        GrpcUnaryResultCallback<Resp> &&resultCallback,
        GrpcExceptionCallback &&exceptionCallback,
        const GrpcCallOptions &options = {})
    {
        std::vector<std::string> payloads;
        payloads.reserve(requests.size());
        for (const auto &request : requests)
        {
            std::string bytes;
            if (!internal::serializeGrpcMessage(request, &bytes))
            {
                failAsync(internal::makeGrpcLocalException(
                              GrpcErrorCode::kSerialization,
                              method,
                              "failed to serialize client-stream request"),
                          std::move(exceptionCallback));
                return {};
            }
            if (internal::grpcRequestBytesExceed(maxRequestBytes(),
                                                 bytes.size()))
            {
                failAsync(internal::makeGrpcLocalException(
                              GrpcErrorCode::kResourceExhausted,
                              method,
                              "serialized request exceeds "
                              "maxRequestBytes"),
                          std::move(exceptionCallback));
                return {};
            }
            payloads.push_back(std::move(bytes));
        }
        auto handle = startClientStream<Req, Resp>(
            method,
            std::move(resultCallback),
            std::move(exceptionCallback),
            options);
        if (!handle)
        {
            return {};
        }
        for (auto &payload : payloads)
        {
            if (!handle->writeBytes(std::move(payload)))
            {
                handle->failWriteAndCancel(
                    GrpcErrorCode::kResourceExhausted,
                    "client-stream write rejected (pending-write backlog "
                    "full, size limit, or stream terminal); call cancelled "
                    "instead of truncating silently");
                return {};
            }
        }
        handle->writesDone();
        return handle;
    }
    template <typename Req, typename Resp>
    std::shared_ptr<GrpcBidiStreamHandleT<Req, Resp>> callBidiStream(
        const std::string &method,
        GrpcMessageCallback<Resp> &&messageCallback,
        GrpcFinishedCallback &&finishedCallback,
        GrpcExceptionCallback &&exceptionCallback,
        const GrpcCallOptions &options = {})
    {
        auto dead = std::make_shared<std::atomic<bool>>(false);
        auto onceExceptionFlag = std::make_shared<std::atomic<bool>>(false);
        auto onceException =
            [exceptionCallback = std::move(exceptionCallback),
             onceExceptionFlag,
             dead](const GrpcException &error) mutable {
                dead->store(true);
                if (exceptionCallback && !onceExceptionFlag->exchange(true))
                {
                    exceptionCallback(error);
                }
            };
        auto bytesMessageCallback =
            [messageCallback = std::move(messageCallback),
             onceException,
             method,
             dead](std::string messageBytes) mutable {
                if (dead->load())
                {
                    return;
                }
                Resp response;
                if (!internal::parseGrpcMessage(messageBytes, &response))
                {
                    onceException(internal::makeGrpcLocalException(
                        GrpcErrorCode::kSerialization,
                        method,
                        "failed to parse bidi-stream message"));
                    return;
                }
                if (messageCallback)
                {
                    messageCallback(response);
                }
            };
        auto finishedOnce = [finishedCallback = std::move(finishedCallback),
                             dead](const GrpcResult &result) mutable {
            if (!dead->exchange(true) && finishedCallback)
            {
                finishedCallback(result);
            }
        };
        auto inner = startBidiStreamCall(method,
                                         options,
                                         std::move(bytesMessageCallback),
                                         std::move(finishedOnce),
                                         std::move(onceException));
        if (!inner)
        {
            return {};
        }
        return std::make_shared<GrpcBidiStreamHandleT<Req, Resp>>(
            std::move(inner), maxRequestBytes());
    }
    template <typename Req, typename Resp>
    Resp callUnarySync(const std::string &method,
                       const Req &request,
                       const GrpcCallOptions &options = {})
    {
        return syncUnaryCall<Req, Resp>(method, request, options);
    }
    template <typename Req, typename Resp>
    Resp callUnarySync(const std::string &method,
                       const Req &request,
                       Deadline deadline)
    {
        GrpcCallOptions options;
        options.withDeadline(deadline);
        return syncUnaryCall<Req, Resp>(method, request, options);
    }
    template <typename Req, typename Resp>
    std::vector<Resp> callServerStreamSync(
        const std::string &method,
        const Req &request,
        const GrpcCallOptions &options = {},
        size_t maxMessages = 0)
    {
        guardSyncCallOnLoopThread(method, options);
        auto collected = std::make_shared<std::vector<Resp>>();
        auto mutex = std::make_shared<std::mutex>();
        auto handleSlot = std::make_shared<GrpcCallHandlePtr>();
        auto prom = std::make_shared<std::promise<std::vector<Resp>>>();
        auto future = prom->get_future();
        auto completeWithCollected =
            [prom, collected, mutex](const GrpcResult &) {
                try
                {
                    std::lock_guard<std::mutex> lock(*mutex);
                    prom->set_value(*collected);
                }
                catch (const std::future_error &)
                {
                }
            };
        auto handle = callServerStream<Req, Resp>(
            method,
            request,
            [collected, mutex, handleSlot, maxMessages, prom](
                const Resp &message) {
                GrpcCallHandlePtr toCancel;
                {
                    std::lock_guard<std::mutex> lock(*mutex);
                    collected->push_back(message);
                    if (maxMessages == 0 || collected->size() < maxMessages)
                    {
                        return;
                    }
                    toCancel = *handleSlot;
                }
                if (toCancel)
                {
                    toCancel->cancel();
                }
                try
                {
                    std::lock_guard<std::mutex> lock(*mutex);
                    prom->set_value(*collected);
                }
                catch (const std::future_error &)
                {
                }
            },
            completeWithCollected,
            [prom](const GrpcException &error) {
                try
                {
                    prom->set_exception(std::make_exception_ptr(error));
                }
                catch (const std::future_error &)
                {
                }
            },
            options);
        {
            std::lock_guard<std::mutex> lock(*mutex);
            *handleSlot = handle;
            if (maxMessages > 0 && collected->size() >= maxMessages)
            {
                try
                {
                    prom->set_value(*collected);
                }
                catch (const std::future_error &)
                {
                }
            }
        }
        return future.get();
    }

    template <typename Req, typename Resp>
    Resp callClientStreamSync(const std::string &method,
                              const std::vector<Req> &requests,
                              const GrpcCallOptions &options = {})
    {
        guardSyncCallOnLoopThread(method, options);
        std::promise<Resp> prom;
        auto future = prom.get_future();
        auto handle = callClientStream<Req, Resp>(
            method,
            requests,
            [&prom](const Resp &response, const GrpcResult &) {
                prom.set_value(response);
            },
            [&prom](const GrpcException &error) {
                prom.set_exception(std::make_exception_ptr(error));
            },
            options);
        (void)handle;
        return future.get();
    }

#ifdef __cpp_impl_coroutine
    template <typename Req, typename Resp>
    internal::GrpcUnaryAwaiter<Resp> callUnaryCoro(
        const std::string &method,
        const Req &request,
        const GrpcCallOptions &options = {})
    {
        return internal::GrpcUnaryAwaiter<Resp>(
            [this, method, request, options](
                GrpcUnaryResultCallback<Resp> &&cb,
                GrpcExceptionCallback &&ecb) {
                callUnary<Req, Resp>(method,
                                     request,
                                     std::move(cb),
                                     std::move(ecb),
                                     options);
            });
    }
    template <typename Req, typename Resp>
    internal::GrpcUnaryAwaiter<Resp> callUnaryCoro(
        const std::string &method,
        const Req &request,
        Deadline deadline)
    {
        GrpcCallOptions options;
        options.withDeadline(deadline);
        return callUnaryCoro<Req, Resp>(method, request, options);
    }
    template <typename Req, typename Resp>
    internal::GrpcUnaryAwaiter<std::vector<Resp>> callServerStreamCoro(
        const std::string &method,
        const Req &request,
        const GrpcCallOptions &options = {})
    {
        return internal::GrpcUnaryAwaiter<std::vector<Resp>>(
            [this, method, request, options](
                GrpcUnaryResultCallback<std::vector<Resp>> &&cb,
                GrpcExceptionCallback &&ecb) {
                auto collected = std::make_shared<std::vector<Resp>>();
                auto mutex = std::make_shared<std::mutex>();
                callServerStream<Req, Resp>(
                    method,
                    request,
                    [collected, mutex](const Resp &message) {
                        std::lock_guard<std::mutex> lock(*mutex);
                        collected->push_back(message);
                    },
                    [collected, cb = std::move(cb)](const GrpcResult &result) mutable {
                        if (cb)
                        {
                            cb(*collected, result);
                        }
                    },
                    std::move(ecb),
                    options);
            });
    }

    template <typename Req, typename Resp>
    internal::GrpcUnaryAwaiter<Resp> callClientStreamCoro(
        const std::string &method,
        const std::vector<Req> &requests,
        const GrpcCallOptions &options = {})
    {
        return internal::GrpcUnaryAwaiter<Resp>(
            [this, method, requests, options](
                GrpcUnaryResultCallback<Resp> &&cb,
                GrpcExceptionCallback &&ecb) {
                callClientStream<Req, Resp>(method,
                                            requests,
                                            std::move(cb),
                                            std::move(ecb),
                                            options);
            });
    }
#endif

  protected:
    virtual void deliverExceptionAsync(GrpcException &&error,
                                       GrpcExceptionCallback &&callback) = 0;
    void failAsync(GrpcException &&error, GrpcExceptionCallback &&callback)
    {
        deliverExceptionAsync(std::move(error), std::move(callback));
    }

    // Synchronous calls block the calling thread on a future until the
    // server replies. On a drogon event-loop thread that stalls the whole
    // loop, and without an effective deadline (call timeout, Deadline, or
    // the client's defaultCallTimeout) it can stall it FOREVER if the
    // server never answers. Mirror the RedisClientImpl::newTransaction()
    // guard: refuse unbounded sync calls on loop threads; bounded ones are
    // allowed. GrpcClientImpl overrides this to also honor
    // GrpcClientOptions::defaultCallTimeout.
    virtual void guardSyncCallOnLoopThread(const std::string &method,
                                           const GrpcCallOptions &options)
        const
    {
        if (ultrantor::EventLoop::getEventLoopOfCurrentThread() == nullptr ||
            options.effectiveDeadline().has_value())
        {
            return;
        }
        throw GrpcException(
            GrpcErrorCode::kInvalidArgument,
            method + ": synchronous gRPC call on an event-loop thread "
            "without a timeout or deadline would block the loop "
            "indefinitely; set GrpcCallOptions timeout/deadline, "
            "GrpcClientOptions::defaultCallTimeout, or use the "
            "asynchronous API");
    }

  private:
    template <typename Req, typename Resp>
    Resp syncUnaryCall(const std::string &method,
                       const Req &request,
                       const GrpcCallOptions &options)
    {
        guardSyncCallOnLoopThread(method, options);
        std::promise<Resp> prom;
        auto future = prom.get_future();
        callUnary<Req, Resp>(
            method,
            request,
            [&prom](const Resp &response, const GrpcResult &) {
                prom.set_value(response);
            },
            [&prom](const GrpcException &error) {
                prom.set_exception(std::make_exception_ptr(error));
            },
            options);
        return future.get();
    }
};

using GrpcClientPtr = std::shared_ptr<GrpcClient>;

}
}
