#pragma once

#include <drogon/exports.h>
#include <drogon/JsonValue.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#ifdef __cpp_impl_coroutine
#include <drogon/utils/coroutine.h>
#include <ultrantor/utils/Logger.h>
#endif

namespace ultrantor
{
class EventLoop;
}

namespace drogon
{
namespace mcp
{

enum class McpErrorCode
{
    kNone = 0,
    kUnknown,
    kInvalidArgument,
    kConnection,
    kTimeout,
    kTransport,
    kProtocol,
    kInternalError
};

class DROGON_EXPORT McpException final : public std::exception
{
  public:
    const char *what() const noexcept override
    {
        return message_.data();
    }
    McpErrorCode code() const noexcept
    {
        return code_;
    }
    int rpcErrorCode() const noexcept
    {
        return rpcCode_;
    }
    McpException(McpErrorCode code,
                 const std::string &message,
                 int rpcCode = 0)
        : message_(message), code_(code), rpcCode_(rpcCode)
    {
    }
    McpException(McpErrorCode code, std::string &&message, int rpcCode = 0)
        : message_(std::move(message)), code_(code), rpcCode_(rpcCode)
    {
    }
    McpException() = delete;

  private:
    std::string message_;
    McpErrorCode code_{McpErrorCode::kNone};
    int rpcCode_{0};
};

struct McpResult
{
    JsonValue result;
    // Full response envelope with the "result" member moved out
    // into `result` above (the member is not duplicated).
    JsonValue rawResponse;
    int httpStatus{0};
    bool ok{false};
};

using McpResultCallback = std::function<void(const McpResult &)>;
using McpExceptionCallback = std::function<void(const McpException &)>;

struct McpServerInfo
{
    std::string name;
    std::string version;
    std::string negotiatedProtocolVersion;
    JsonValue capabilities;
    JsonValue raw;
};

struct McpToolInfo
{
    std::string name;
    std::string description;
    JsonValue inputSchema;
    JsonValue raw;
};

struct McpResourceInfo
{
    std::string uri;
    std::string name;
    std::string description;
    std::string mimeType;
    JsonValue raw;
};

struct McpPromptInfo
{
    std::string name;
    std::string description;
    JsonValue raw;
};

using McpToolsCallback =
    std::function<void(const std::vector<McpToolInfo> &)>;
using McpResourcesCallback =
    std::function<void(const std::vector<McpResourceInfo> &)>;
using McpPromptsCallback =
    std::function<void(const std::vector<McpPromptInfo> &)>;
class DROGON_EXPORT McpTransport
{
  public:
    using ResponseCallback = std::function<void(const JsonValue &)>;
    using ErrorCallback = std::function<void(const McpException &)>;
    virtual void send(const JsonValue &request,
                      ResponseCallback &&responseCallback,
                      ErrorCallback &&errorCallback) = 0;
    virtual void setProtocolVersion(const std::string & )
    {
    }
    virtual ~McpTransport() = default;
};
class DROGON_EXPORT McpStdioTransport : public McpTransport
{
  public:
    virtual bool writeLine(const std::string &line) = 0;
    virtual bool readLine(std::string &line) = 0;
};

struct HttpMcpTransportOptions
{
    double timeout{30.0};
    std::map<std::string, std::string> headers;
    bool validateCert{true};
    ultrantor::EventLoop *loop{nullptr};
    std::string endpointPath{"/mcp"};
};
class DROGON_EXPORT HttpMcpTransport : public McpTransport
{
  public:
    static std::shared_ptr<HttpMcpTransport> newHttpTransport(
        const std::string &baseUrl,
        const HttpMcpTransportOptions &options = {});
    void send(const JsonValue &request,
              ResponseCallback &&responseCallback,
              ErrorCallback &&errorCallback) override;
    void setProtocolVersion(const std::string &version) override;
    std::string sessionId() const;
    std::string protocolVersion() const;
    struct Impl;

  private:
    HttpMcpTransport(std::string baseUrl, HttpMcpTransportOptions options);
    std::shared_ptr<Impl> impl_;
};

struct McpClientOptions
{
    std::string clientName{"drogon"};
    std::string clientVersion{"1.0"};
    std::string protocolVersion{"2025-03-26"};
};

#ifdef __cpp_impl_coroutine
namespace internal
{
struct [[nodiscard]] McpAwaiter : public CallbackAwaiter<McpResult>
{
    using McpFunction =
        std::function<void(McpResultCallback &&, McpExceptionCallback &&)>;
    explicit McpAwaiter(McpFunction &&function)
        : function_(std::move(function))
    {
    }
    void await_suspend(std::coroutine_handle<> handle)
    {
        function_(
            [handle, this](const McpResult &result) {
                this->setValue(result);
                handle.resume();
            },
            [handle, this](const McpException &e) {
                LOG_ERROR << e.what();
                this->setException(std::make_exception_ptr(e));
                handle.resume();
            });
    }

  private:
    McpFunction function_;
};
}
#endif
class DROGON_EXPORT McpClient
{
  public:
    explicit McpClient(std::shared_ptr<McpTransport> transport,
                       McpClientOptions options = {});
    ~McpClient();

    McpClient(const McpClient &) = delete;
    McpClient &operator=(const McpClient &) = delete;

    void initialize(McpResultCallback &&resultCallback,
                    McpExceptionCallback &&exceptionCallback);
    bool isInitialized() const noexcept;
    McpServerInfo serverInfo() const;

    void request(const std::string &method,
                 const JsonValue &params,
                 McpResultCallback &&resultCallback,
                 McpExceptionCallback &&exceptionCallback);
    void notify(const std::string &method,
                const JsonValue &params,
                McpResultCallback &&resultCallback,
                McpExceptionCallback &&exceptionCallback);

    void listTools(McpToolsCallback &&resultCallback,
                   McpExceptionCallback &&exceptionCallback);
    void callTool(const std::string &name,
                  const JsonValue &arguments,
                  McpResultCallback &&resultCallback,
                  McpExceptionCallback &&exceptionCallback);
    void listResources(McpResourcesCallback &&resultCallback,
                       McpExceptionCallback &&exceptionCallback);
    void readResource(const std::string &uri,
                      McpResultCallback &&resultCallback,
                      McpExceptionCallback &&exceptionCallback);
    void listPrompts(McpPromptsCallback &&resultCallback,
                     McpExceptionCallback &&exceptionCallback);
    void getPrompt(const std::string &name,
                   const JsonValue &arguments,
                   McpResultCallback &&resultCallback,
                   McpExceptionCallback &&exceptionCallback);
    void ping(McpResultCallback &&resultCallback,
              McpExceptionCallback &&exceptionCallback);

    std::vector<McpToolInfo> listToolsSync();
    JsonValue callToolSync(const std::string &name,
                           const JsonValue &arguments);
    std::vector<McpResourceInfo> listResourcesSync();
    JsonValue readResourceSync(const std::string &uri);
    std::vector<McpPromptInfo> listPromptsSync();
    JsonValue getPromptSync(const std::string &name,
                            const JsonValue &arguments);
    McpResult requestSync(const std::string &method, const JsonValue &params);
    McpResult initializeSync();

#ifdef __cpp_impl_coroutine
    internal::McpAwaiter requestCoro(const std::string &method,
                                     const JsonValue &params)
    {
        return internal::McpAwaiter(
            [this, method, params](McpResultCallback &&cb,
                                   McpExceptionCallback &&ecb) mutable {
                request(method, params, std::move(cb), std::move(ecb));
            });
    }
    internal::McpAwaiter initializeCoro()
    {
        return internal::McpAwaiter(
            [this](McpResultCallback &&cb, McpExceptionCallback &&ecb) {
                initialize(std::move(cb), std::move(ecb));
            });
    }
    internal::McpAwaiter callToolCoro(const std::string &name,
                                      const JsonValue &arguments)
    {
        return internal::McpAwaiter(
            [this, name, arguments](McpResultCallback &&cb,
                                    McpExceptionCallback &&ecb) {
                callTool(name, arguments, std::move(cb), std::move(ecb));
            });
    }
#endif

  private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
    void doRequest(const std::string &method,
                   const JsonValue &params,
                   bool isNotification,
                   McpResultCallback &&resultCallback,
                   McpExceptionCallback &&exceptionCallback);
    McpResult doRequestSync(const std::string &method,
                            const JsonValue &params);
};

using McpClientPtr = std::shared_ptr<McpClient>;
using McpTransportPtr = std::shared_ptr<McpTransport>;
}
}
