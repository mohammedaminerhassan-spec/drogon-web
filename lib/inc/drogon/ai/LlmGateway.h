#pragma once

#include <drogon/exports.h>
#include <drogon/JsonValue.h>
#include <drogon/mcp/McpClient.h>
#include <drogon/utils/CircuitBreaker.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#ifdef __cpp_impl_coroutine
#include <drogon/utils/coroutine.h>
#include <ultrantor/utils/Logger.h>
#endif

namespace ultrantor
{
class EventLoop;
class ConcurrentTaskQueue;
}

namespace drogon
{
namespace ai
{

enum class LlmProvider
{
    OpenAI,
    Anthropic,
    Gemini
};

enum class LlmErrorCode
{
    kNone = 0,
    kUnknown,
    kInvalidArgument,
    kConnection,
    kTimeout,
    kServerError,
    kConversionError,
    kCircuitOpen,
    kInternalError
};

class DROGON_EXPORT LlmException final : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return message_.data();
    }
    LlmErrorCode code() const noexcept
    {
        return code_;
    }
    int httpStatusCode() const noexcept
    {
        return httpStatus_;
    }
    LlmException(LlmErrorCode code,
                 const std::string &message,
                 int httpStatus = 0)
        : message_(message), code_(code), httpStatus_(httpStatus)
    {
    }
    LlmException(LlmErrorCode code, std::string &&message, int httpStatus = 0)
        : message_(std::move(message)), code_(code), httpStatus_(httpStatus)
    {
    }
    LlmException() = delete;

  private:
    std::string message_;
    LlmErrorCode code_{LlmErrorCode::kNone};
    int httpStatus_{0};
};

struct ToolCall
{
    std::string id;
    std::string name;
    JsonValue arguments;
};

struct ChatMessage
{
    std::string role;
    std::string content;
    std::vector<ToolCall> toolCalls;
    std::string toolCallId;
    std::string name;

    static ChatMessage system(std::string text)
    {
        ChatMessage message;
        message.role = "system";
        message.content = std::move(text);
        return message;
    }
    static ChatMessage user(std::string text)
    {
        ChatMessage message;
        message.role = "user";
        message.content = std::move(text);
        return message;
    }
    static ChatMessage assistant(std::string text)
    {
        ChatMessage message;
        message.role = "assistant";
        message.content = std::move(text);
        return message;
    }
    static ChatMessage toolResult(std::string toolCallId,
                                  std::string toolName,
                                  std::string content)
    {
        ChatMessage message;
        message.role = "tool";
        message.toolCallId = std::move(toolCallId);
        message.name = std::move(toolName);
        message.content = std::move(content);
        return message;
    }
};

struct ToolDefinition
{
    std::string name;
    std::string description;
    JsonValue parameters;
};

struct LlmUsage
{
    int64_t promptTokens{0};
    int64_t completionTokens{0};
    int64_t totalTokens{0};
};

struct ChatRequest
{
    std::string model;
    std::vector<ChatMessage> messages;
    std::vector<ToolDefinition> tools;
    double temperature{-1.0};
    int maxTokens{0};
    bool stream{false};
    JsonValue extra;
};

struct ChatResponse
{
    std::string content;
    std::vector<ToolCall> toolCalls;
    std::string finishReason;
    std::string model;
    std::string id;
    LlmUsage usage;
    JsonValue raw;
    int httpStatus{0};
    bool ok{false};
};

using ChatCallback = std::function<void(const ChatResponse &)>;
using LlmExceptionCallback = std::function<void(const LlmException &)>;
using StreamTokenCallback = std::function<void(std::string_view)>;

struct LlmClientOptions
{
    std::string apiKey;
    std::string baseUrl;
    double timeout{60.0};
    int maxRetries{2};
    double retryBaseDelaySeconds{0.2};
    size_t maxResponseBytes{16 * 1024 * 1024};
    bool validateCert{true};
    ultrantor::EventLoop *loop{nullptr};
    std::map<std::string, std::string> headers;
    bool enableCircuitBreaker{true};
    CircuitBreakerConfig circuitBreaker{};
};

#ifdef __cpp_impl_coroutine
namespace internal
{
struct [[nodiscard]] ChatAwaiter : public CallbackAwaiter<ChatResponse>
{
    using ChatFunction =
        std::function<void(ChatCallback &&, LlmExceptionCallback &&)>;
    explicit ChatAwaiter(ChatFunction &&function)
        : function_(std::move(function))
    {
    }
    void await_suspend(std::coroutine_handle<> handle)
    {
        function_(
            [handle, this](const ChatResponse &result) {
                this->setValue(result);
                handle.resume();
            },
            [handle, this](const LlmException &e) {
                LOG_ERROR << e.what();
                this->setException(std::make_exception_ptr(e));
                handle.resume();
            });
    }

  private:
    ChatFunction function_;
};
}
#endif
class DROGON_EXPORT LlmClient
{
  public:
    static std::shared_ptr<LlmClient> newLlmClient(
        LlmProvider provider, const LlmClientOptions &options = {});
    virtual LlmProvider provider() const noexcept = 0;
    virtual void chat(const ChatRequest &request,
                      ChatCallback &&resultCallback,
                      LlmExceptionCallback &&exceptionCallback) = 0;
    virtual void chatStream(const ChatRequest &request,
                            StreamTokenCallback &&tokenCallback,
                            ChatCallback &&resultCallback,
                            LlmExceptionCallback &&exceptionCallback) = 0;
    // Optional: replaces the client's private worker queue with a
    // shared one (LlmGateway installs its own). Default is a no-op
    // for clients that do not dispatch through a queue.
    virtual void setTaskQueue(
        std::shared_ptr<ultrantor::ConcurrentTaskQueue> /*queue*/)
    {
    }
    virtual ~LlmClient() = default;

    ChatResponse chatSync(const ChatRequest &request)
    {
        std::promise<ChatResponse> prom;
        auto future = prom.get_future();
        chat(request,
             [&prom](const ChatResponse &r) { prom.set_value(r); },
             [&prom](const LlmException &e) {
                 prom.set_exception(std::make_exception_ptr(e));
             });
        return future.get();
    }
    ChatResponse chatStreamSync(const ChatRequest &request,
                                StreamTokenCallback &&tokenCallback)
    {
        std::promise<ChatResponse> prom;
        auto future = prom.get_future();
        chatStream(request, std::move(tokenCallback),
                   [&prom](const ChatResponse &r) { prom.set_value(r); },
                   [&prom](const LlmException &e) {
                       prom.set_exception(std::make_exception_ptr(e));
                   });
        return future.get();
    }

#ifdef __cpp_impl_coroutine
    internal::ChatAwaiter chatCoro(const ChatRequest &request)
    {
        return internal::ChatAwaiter(
            [this, request](ChatCallback &&cb, LlmExceptionCallback &&ecb) {
                chat(request, std::move(cb), std::move(ecb));
            });
    }
#endif
};

struct ToolLoopOptions
{
    int maxRounds{5};
    bool fetchToolsFromMcp{true};
};
class DROGON_EXPORT LlmGateway
{
  public:
    LlmGateway();
    ~LlmGateway();

    LlmGateway(const LlmGateway &) = delete;
    LlmGateway &operator=(const LlmGateway &) = delete;

    void registerProvider(LlmProvider provider,
                          const LlmClientOptions &options = {});
    void addClient(LlmProvider provider, std::shared_ptr<LlmClient> client);
    std::shared_ptr<LlmClient> client(LlmProvider provider) const;

    void chat(LlmProvider provider,
              const ChatRequest &request,
              ChatCallback &&resultCallback,
              LlmExceptionCallback &&exceptionCallback);
    void chatStream(LlmProvider provider,
                    const ChatRequest &request,
                    StreamTokenCallback &&tokenCallback,
                    ChatCallback &&resultCallback,
                    LlmExceptionCallback &&exceptionCallback);

    void runToolLoop(LlmProvider provider,
                     ChatRequest request,
                     mcp::McpClientPtr mcpClient,
                     ToolLoopOptions options,
                     ChatCallback &&resultCallback,
                     LlmExceptionCallback &&exceptionCallback);
    ChatResponse runToolLoopSync(LlmProvider provider,
                                 ChatRequest request,
                                 mcp::McpClientPtr mcpClient,
                                 ToolLoopOptions options = {});

    LlmUsage totalUsage() const;
    uint64_t requestCount() const noexcept;
    void resetUsage();

  public:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}
}
