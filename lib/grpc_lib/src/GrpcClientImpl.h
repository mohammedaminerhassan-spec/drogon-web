#pragma once
#include <drogon/grpc/GrpcClient.h>
#include <drogon/utils/coroutine.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/NonCopyable.h>
#include <grpcpp/channel.h>
#include <grpcpp/client_context.h>
#include <grpcpp/completion_queue.h>
#include <grpcpp/generic/generic_stub.h>
#include <grpcpp/security/credentials.h>
#include <grpcpp/support/async_stream.h>
#include <grpcpp/support/async_unary_call.h>
#include <grpcpp/support/byte_buffer.h>
#include <grpcpp/support/status.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace drogon
{
namespace grpc
{
namespace internal
{

enum class GrpcOpKind
{
    kStart,
    kFinish,
    kRead,
    kWrite,
    kWritesDone
};
class GrpcCallBase
{
  public:
    virtual ~GrpcCallBase() = default;
    virtual void onCompletion(GrpcOpKind kind, bool ok) = 0;
    virtual void cancel() = 0;
    virtual bool finished() const noexcept = 0;

  protected:
    GrpcCallBase() = default;
};

inline constexpr uint32_t kGrpcOpTagMagic = 0x47524354u;

struct GrpcOpTag
{
    uint32_t magic;
    GrpcOpKind kind;
    std::shared_ptr<GrpcCallBase> call;
};

inline void *makeGrpcOpTag(GrpcOpKind kind,
                           const std::shared_ptr<GrpcCallBase> &call)
{
    return new GrpcOpTag{kGrpcOpTagMagic, kind, call};
}
struct GrpcChannelHolder
{
    std::vector<std::shared_ptr<::grpc::Channel>> channels;
    GrpcChannelOptions channelOptions;
};
struct GrpcDeliveryCore
{
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::function<void()>> queue;
    bool stop{false};
    std::atomic<size_t> detachedInFlight{0};
};
std::string normalizeGrpcMethod(const std::string &method);
bool isValidGrpcTarget(const std::string &target) noexcept;

std::unique_ptr<::grpc::ClientContext> makeGrpcClientContext(
    const GrpcCallOptions &options,
    std::chrono::milliseconds defaultTimeout);

::grpc::ByteBuffer byteBufferFromBytes(const std::string &bytes);
std::string bytesFromByteBuffer(const ::grpc::ByteBuffer &buffer);

GrpcResult resultFromGrpcStatus(const ::grpc::Status &status);
GrpcException exceptionFromGrpcStatus(const std::string &method,
                                      const ::grpc::Status &status);
void deliverGrpcBytesResult(const GrpcBytesResultCallback &callback,
                            std::string bytes,
                            const GrpcResult &result);
void deliverGrpcMessage(const GrpcBytesMessageCallback &callback,
                        std::string bytes);
void deliverGrpcFinished(const GrpcFinishedCallback &callback,
                         const GrpcResult &result);
void deliverGrpcException(const GrpcExceptionCallback &callback,
                          const GrpcException &error);
void enqueueGrpcDelivery(const std::shared_ptr<GrpcDeliveryCore> &core,
                         std::function<void()> work);
void deliverGrpcBytesResult(const std::shared_ptr<GrpcDeliveryCore> &core,
                            const GrpcBytesResultCallback &callback,
                            std::string bytes,
                            const GrpcResult &result);
void deliverGrpcMessage(const std::shared_ptr<GrpcDeliveryCore> &core,
                        const GrpcBytesMessageCallback &callback,
                        std::string bytes);
void deliverGrpcFinished(const std::shared_ptr<GrpcDeliveryCore> &core,
                         const GrpcFinishedCallback &callback,
                         const GrpcResult &result);
void deliverGrpcException(const std::shared_ptr<GrpcDeliveryCore> &core,
                          const GrpcExceptionCallback &callback,
                          const GrpcException &error);
class GrpcUnaryCallState final
    : public GrpcCallBase,
      public std::enable_shared_from_this<GrpcUnaryCallState>
{
  public:
    GrpcUnaryCallState(std::shared_ptr<::grpc::Channel> channel,
                       std::shared_ptr<::grpc::CompletionQueue> completionQueue,
                       std::string method,
                       GrpcCallOptions options,
                       std::chrono::milliseconds defaultTimeout,
                       std::shared_ptr<std::atomic<bool>> shuttingDown,
                       int64_t maxResponseBytes,
                       GrpcBytesResultCallback resultCallback,
                       GrpcExceptionCallback exceptionCallback,
                       std::shared_ptr<GrpcDeliveryCore> deliveryCore);
    bool start(std::string requestBytes);
    std::optional<GrpcException> takeStartError()
    {
        auto error = std::move(startError_);
        startError_.reset();
        return error;
    }
    void onCompletion(GrpcOpKind kind, bool ok) override;
    void cancel() override;
    bool finished() const noexcept override
    {
        return finished_.load(std::memory_order_acquire);
    }

  private:
    std::shared_ptr<::grpc::Channel> channel_;
    std::shared_ptr<::grpc::CompletionQueue> completionQueue_;
    std::string method_;
    GrpcCallOptions options_;
    std::chrono::milliseconds defaultTimeout_;
    std::shared_ptr<std::atomic<bool>> shuttingDown_;
    int64_t maxResponseBytes_;
    GrpcBytesResultCallback resultCallback_;
    GrpcExceptionCallback exceptionCallback_;
    std::shared_ptr<GrpcDeliveryCore> deliveryCore_;
    std::optional<GrpcException> startError_;

    std::unique_ptr<::grpc::ClientContext> context_;
    std::unique_ptr<::grpc::ClientAsyncResponseReader<::grpc::ByteBuffer>>
        reader_;
    std::string requestBytes_;
    ::grpc::ByteBuffer requestBuffer_;
    ::grpc::ByteBuffer responseBuffer_;
    ::grpc::Status status_;
    std::atomic<bool> finished_{false};
};
class GrpcServerStreamCallState final
    : public GrpcCallBase,
      public std::enable_shared_from_this<GrpcServerStreamCallState>
{
  public:
    GrpcServerStreamCallState(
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
        std::shared_ptr<GrpcDeliveryCore> deliveryCore);

    bool start(std::string requestBytes);
    std::optional<GrpcException> takeStartError()
    {
        auto error = std::move(startError_);
        startError_.reset();
        return error;
    }
    void onCompletion(GrpcOpKind kind, bool ok) override;
    void cancel() override;
    bool finished() const noexcept override
    {
        return finished_.load(std::memory_order_acquire);
    }

  private:
    enum class Step
    {
        kStarting,
        kWritingRequest,
        kWritesDone,
        kReading,
        kFinishing,
        kDone
    };

    void beginFinish();
    void finishLocally(GrpcException &&error);
    void deliverTerminal(bool ok);

    std::shared_ptr<::grpc::Channel> channel_;
    std::shared_ptr<::grpc::CompletionQueue> completionQueue_;
    std::string method_;
    GrpcCallOptions options_;
    std::chrono::milliseconds defaultTimeout_;
    std::shared_ptr<std::atomic<bool>> shuttingDown_;
    int64_t maxResponseBytes_;
    GrpcBytesMessageCallback messageCallback_;
    GrpcFinishedCallback finishedCallback_;
    GrpcExceptionCallback exceptionCallback_;
    std::shared_ptr<GrpcDeliveryCore> deliveryCore_;
    std::optional<GrpcException> terminalError_;

    std::unique_ptr<::grpc::ClientContext> context_;
    std::unique_ptr<::grpc::ClientAsyncReaderWriter<::grpc::ByteBuffer,
                                                     ::grpc::ByteBuffer>>
        stream_;
    // Owns the request payload that requestBuffer_ views into. The request
    // is written asynchronously after start() returns, so the bytes must
    // outlive start() (see GrpcServerStreamCallState::start).
    std::string requestBytes_;
    ::grpc::ByteBuffer requestBuffer_;
    ::grpc::ByteBuffer currentBuffer_;
    ::grpc::Status status_;
    std::atomic<Step> step_{Step::kStarting};
    std::atomic<bool> finished_{false};
    std::optional<GrpcException> startError_;
};
class GrpcClientStreamCallState final
    : public GrpcCallBase,
      public std::enable_shared_from_this<GrpcClientStreamCallState>
{
  public:
    GrpcClientStreamCallState(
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
        std::shared_ptr<GrpcDeliveryCore> deliveryCore);

    bool start();
    std::optional<GrpcException> takeStartError()
    {
        auto error = std::move(startError_);
        startError_.reset();
        return error;
    }
    bool enqueueWrite(std::string requestBytes);
    void requestWritesDone();
    void onCompletion(GrpcOpKind kind, bool ok) override;
    void cancel() override;
    bool finished() const noexcept override
    {
        return finished_.load(std::memory_order_acquire);
    }

  private:
    void drive();
    void beginFinish();
    void finishLocally(GrpcException &&error);

    std::shared_ptr<::grpc::Channel> channel_;
    std::shared_ptr<::grpc::CompletionQueue> completionQueue_;
    std::string method_;
    GrpcCallOptions options_;
    std::chrono::milliseconds defaultTimeout_;
    std::shared_ptr<std::atomic<bool>> shuttingDown_;
    int64_t maxRequestBytes_;
    int64_t maxResponseBytes_;
    GrpcBytesResultCallback resultCallback_;
    GrpcExceptionCallback exceptionCallback_;
    std::shared_ptr<GrpcDeliveryCore> deliveryCore_;

    std::unique_ptr<::grpc::ClientContext> context_;
    std::unique_ptr<::grpc::ClientAsyncReaderWriter<::grpc::ByteBuffer,
                                                     ::grpc::ByteBuffer>>
        stream_;
    ::grpc::ByteBuffer responseBuffer_;
    std::string responseBytes_;
    bool hasResponse_{false};
    bool responseOversize_{false};
    ::grpc::Status status_;

    std::mutex mutex_;
    std::deque<std::string> pendingWrites_;
    std::size_t pendingWriteBytes_{0};
    // Holds the payload of the in-flight Write() so those bytes outlive the
    // drive() call frame (the ByteBuffer passed to Write is a view into it).
    // Only overwritten by a later drive(), which runs after this write's
    // completion cleared writeOutstanding_; never cleared from the poll
    // thread, so the unlocked read in drive() cannot race.
    std::string writeBytesOutstanding_;
    bool writesDoneRequested_{false};
    bool writesDoneIssued_{false};
    bool writeOutstanding_{false};
    bool started_{false};
    bool finishIssued_{false};
    std::atomic<bool> finished_{false};
    std::optional<GrpcException> startError_;
};
class GrpcBidiStreamCallState final
    : public GrpcCallBase,
      public std::enable_shared_from_this<GrpcBidiStreamCallState>
{
  public:
    GrpcBidiStreamCallState(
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
        std::shared_ptr<GrpcDeliveryCore> deliveryCore);

    bool start();
    std::optional<GrpcException> takeStartError()
    {
        auto error = std::move(startError_);
        startError_.reset();
        return error;
    }
    bool enqueueWrite(std::string requestBytes);
    void requestWritesDone();
    void onCompletion(GrpcOpKind kind, bool ok) override;
    void cancel() override;
    bool finished() const noexcept override
    {
        return finished_.load(std::memory_order_acquire);
    }

  private:
    void issueRead();
    void driveWrite();
    void maybeFinish();
    void finishLocally(GrpcException &&error);

    std::shared_ptr<::grpc::Channel> channel_;
    std::shared_ptr<::grpc::CompletionQueue> completionQueue_;
    std::string method_;
    GrpcCallOptions options_;
    std::chrono::milliseconds defaultTimeout_;
    std::shared_ptr<std::atomic<bool>> shuttingDown_;
    int64_t maxRequestBytes_;
    int64_t maxResponseBytes_;
    GrpcBytesMessageCallback messageCallback_;
    GrpcFinishedCallback finishedCallback_;
    GrpcExceptionCallback exceptionCallback_;
    std::shared_ptr<GrpcDeliveryCore> deliveryCore_;

    std::unique_ptr<::grpc::ClientContext> context_;
    std::unique_ptr<::grpc::ClientAsyncReaderWriter<::grpc::ByteBuffer,
                                                     ::grpc::ByteBuffer>>
        stream_;
    ::grpc::ByteBuffer currentBuffer_;
    ::grpc::Status status_;

    std::mutex mutex_;
    std::optional<GrpcException> terminalError_;
    std::deque<std::string> pendingWrites_;
    std::size_t pendingWriteBytes_{0};
    // Holds the payload of the in-flight Write() so those bytes outlive the
    // driveWrite() call frame (the ByteBuffer passed to Write is a view into
    // it). Only overwritten by a later driveWrite(), which runs after this
    // write's completion cleared writeOutstanding_; never cleared from the
    // poll thread, so the unlocked read in driveWrite() cannot race.
    std::string writeBytesOutstanding_;
    bool started_{false};
    bool readOutstanding_{false};
    bool writeOutstanding_{false};
    bool writesDoneRequested_{false};
    bool writesDoneIssued_{false};
    bool readDone_{false};
    bool writeSideDone_{false};
    bool finishIssued_{false};
    std::atomic<bool> finished_{false};
    std::optional<GrpcException> startError_;
};
template <typename State>
class GrpcCallHandleImpl final : public GrpcCallHandle
{
  public:
    explicit GrpcCallHandleImpl(std::shared_ptr<State> state)
        : state_(std::move(state))
    {
    }
    void cancel() override
    {
        if (state_)
        {
            state_->cancel();
        }
    }
    bool finished() const noexcept override
    {
        return !state_ || state_->finished();
    }

  private:
    std::shared_ptr<State> state_;
};

class GrpcClientStreamHandleImpl final : public GrpcClientStreamHandleBase
{
  public:
    explicit GrpcClientStreamHandleImpl(
        std::shared_ptr<GrpcClientStreamCallState> state)
        : state_(std::move(state))
    {
    }
    bool writeBytes(std::string requestBytes) override
    {
        return state_ && state_->enqueueWrite(std::move(requestBytes));
    }
    void writesDone() override
    {
        if (state_)
        {
            state_->requestWritesDone();
        }
    }
    void cancel() override
    {
        if (state_)
        {
            state_->cancel();
        }
    }
    bool finished() const noexcept override
    {
        return !state_ || state_->finished();
    }

  private:
    std::shared_ptr<GrpcClientStreamCallState> state_;
};

class GrpcBidiStreamHandleImpl final : public GrpcBidiStreamHandleBase
{
  public:
    explicit GrpcBidiStreamHandleImpl(
        std::shared_ptr<GrpcBidiStreamCallState> state)
        : state_(std::move(state))
    {
    }
    bool writeBytes(std::string requestBytes) override
    {
        return state_ && state_->enqueueWrite(std::move(requestBytes));
    }
    void writesDone() override
    {
        if (state_)
        {
            state_->requestWritesDone();
        }
    }
    void cancel() override
    {
        if (state_)
        {
            state_->cancel();
        }
    }
    bool finished() const noexcept override
    {
        return !state_ || state_->finished();
    }

  private:
    std::shared_ptr<GrpcBidiStreamCallState> state_;
};

}
class GrpcClientImpl final
    : public GrpcClient,
      public ultrantor::NonCopyable,
      public std::enable_shared_from_this<GrpcClientImpl>
{
  public:
    GrpcClientImpl(const std::string &target, const GrpcClientOptions &options);
    ~GrpcClientImpl() override;

    const std::string &target() const noexcept override
    {
        return target_;
    }
    size_t completionQueueCount() const noexcept override
    {
        return completionQueues_.size();
    }
    size_t channelCount() const noexcept override
    {
        return channelHolder_ ? channelHolder_->channels.size() : 0;
    }
    int64_t maxRequestBytes() const noexcept override
    {
        if (options_.maxRequestBytes >= 0)
        {
            return options_.maxRequestBytes;
        }
        return options_.channel.maxSendMessageLength;
    }
    int64_t maxResponseBytes() const noexcept override
    {
        if (options_.maxResponseBytes >= 0)
        {
            return options_.maxResponseBytes;
        }
        if (options_.channel.maxReceiveMessageLength >= 0)
        {
            return options_.channel.maxReceiveMessageLength;
        }
        return kGrpcDefaultMaxReceiveMessageBytes;
    }
    bool waitForConnected(std::chrono::milliseconds timeout) override;
    std::shared_ptr<void> channelHandle() const noexcept override;

    GrpcCallHandlePtr startUnaryCall(
        const std::string &method,
        std::string requestBytes,
        const GrpcCallOptions &options,
        GrpcBytesResultCallback &&resultCallback,
        GrpcExceptionCallback &&exceptionCallback) override;
    GrpcCallHandlePtr startServerStreamCall(
        const std::string &method,
        std::string requestBytes,
        const GrpcCallOptions &options,
        GrpcBytesMessageCallback &&messageCallback,
        GrpcFinishedCallback &&finishedCallback,
        GrpcExceptionCallback &&exceptionCallback) override;
    std::shared_ptr<GrpcClientStreamHandleBase> startClientStreamCall(
        const std::string &method,
        const GrpcCallOptions &options,
        GrpcBytesResultCallback &&resultCallback,
        GrpcExceptionCallback &&exceptionCallback) override;
    std::shared_ptr<GrpcBidiStreamHandleBase> startBidiStreamCall(
        const std::string &method,
        const GrpcCallOptions &options,
        GrpcBytesMessageCallback &&messageCallback,
        GrpcFinishedCallback &&finishedCallback,
        GrpcExceptionCallback &&exceptionCallback) override;

    void deliverExceptionAsync(GrpcException &&error,
                               GrpcExceptionCallback &&callback) override;
    void guardSyncCallOnLoopThread(const std::string &method,
                                   const GrpcCallOptions &options)
        const override;

  private:
    static void pollLoop(
        std::shared_ptr<::grpc::CompletionQueue> queue);
    static void deliveryLoop(
        std::shared_ptr<internal::GrpcDeliveryCore> core);
    void shutdownInternal();
    void registerCall(const std::shared_ptr<internal::GrpcCallBase> &call);
    void cancelAllLiveCalls();
    std::shared_ptr<::grpc::CompletionQueue> nextCompletionQueue();
    std::shared_ptr<::grpc::Channel> nextChannel();
    bool validateStart(const std::string &method,
                       const GrpcCallOptions &options,
                       GrpcExceptionCallback &exceptionCallback);
    bool validateRequestSize(const std::string &method,
                             size_t requestBytes,
                             GrpcExceptionCallback &exceptionCallback);

    std::string target_;
    GrpcClientOptions options_;
    std::shared_ptr<internal::GrpcChannelHolder> channelHolder_;

    std::vector<std::shared_ptr<::grpc::CompletionQueue>> completionQueues_;
    std::vector<std::thread> pollThreads_;
    std::atomic<size_t> nextQueue_{0};
    std::atomic<size_t> nextChannelIndex_{0};

    std::shared_ptr<std::atomic<bool>> shuttingDownFlag_{
        std::make_shared<std::atomic<bool>>(false)};
    std::atomic<bool> shutdownStarted_{false};

    std::mutex liveMutex_;
    std::vector<std::weak_ptr<internal::GrpcCallBase>> liveCalls_;
    std::shared_ptr<internal::GrpcDeliveryCore> deliveryCore_{
        std::make_shared<internal::GrpcDeliveryCore>()};
    std::thread deliveryThread_;
};

}
}
