#include <drogon/mcp/McpClient.h>

#include <drogon/HttpClient.h>
#include <drogon/Sse.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/ConcurrentTaskQueue.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <future>
#include <thread>
#include <utility>

namespace drogon
{
namespace mcp
{
namespace
{
constexpr size_t kMaxErrorExcerpt = 512;

std::string excerpt(std::string_view body)
{
    if (body.size() > kMaxErrorExcerpt)
    {
        body = body.substr(0, kMaxErrorExcerpt);
    }
    return std::string(body);
}

[[noreturn]] void throwTransport(ReqResult res)
{
    auto msg = std::string(to_string_view(res));
    switch (res)
    {
        case ReqResult::Timeout:
            throw McpException(McpErrorCode::kTimeout, msg);
        case ReqResult::NetworkFailure:
        case ReqResult::BadServerAddress:
        case ReqResult::HandshakeError:
        case ReqResult::InvalidCertificate:
        case ReqResult::EncryptionFailure:
            throw McpException(McpErrorCode::kConnection, msg);
        case ReqResult::BadResponse:
            throw McpException(McpErrorCode::kTransport, msg);
        default:
            throw McpException(McpErrorCode::kTransport, msg);
    }
}

void invokeResult(const McpResultCallback &cb, const McpResult &result)
{
    if (!cb)
    {
        return;
    }
    try
    {
        cb(result);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "MCP result callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "MCP result callback threw unknown exception";
    }
}

void invokeError(const McpExceptionCallback &cb, const McpException &e)
{
    if (!cb)
    {
        return;
    }
    try
    {
        cb(e);
    }
    catch (const std::exception &err)
    {
        LOG_ERROR << "MCP exception callback threw: " << err.what();
    }
    catch (...)
    {
        LOG_ERROR << "MCP exception callback threw unknown exception";
    }
}

void invokeTransportError(const McpTransport::ErrorCallback &cb,
                          const McpException &e)
{
    if (!cb)
    {
        return;
    }
    try
    {
        cb(e);
    }
    catch (const std::exception &err)
    {
        LOG_ERROR << "MCP transport callback threw: " << err.what();
    }
    catch (...)
    {
        LOG_ERROR << "MCP transport callback threw unknown exception";
    }
}

void invokeTransportResponse(const McpTransport::ResponseCallback &cb,
                             const JsonValue &response)
{
    if (!cb)
    {
        return;
    }
    try
    {
        cb(response);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "MCP transport callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "MCP transport callback threw unknown exception";
    }
}

std::string stringField(const JsonValue &object, const char *key)
{
    if (object.isObject() && object.isMember(key) &&
        object[key].isString())
    {
        return object[key].asString();
    }
    return {};
}

std::vector<McpToolInfo> parseTools(const JsonValue &result)
{
    std::vector<McpToolInfo> tools;
    if (!result.isObject() || !result.isMember("tools") ||
        !result["tools"].isArray())
    {
        throw McpException(McpErrorCode::kProtocol,
                           "tools/list result has no tools array");
    }
    for (const auto &item : result["tools"])
    {
        McpToolInfo tool;
        tool.name = stringField(item, "name");
        tool.description = stringField(item, "description");
        if (item.isMember("inputSchema"))
        {
            tool.inputSchema = item["inputSchema"];
        }
        tool.raw = item;
        tools.push_back(std::move(tool));
    }
    return tools;
}

std::vector<McpResourceInfo> parseResources(const JsonValue &result)
{
    std::vector<McpResourceInfo> resources;
    if (!result.isObject() || !result.isMember("resources") ||
        !result["resources"].isArray())
    {
        throw McpException(McpErrorCode::kProtocol,
                           "resources/list result has no resources array");
    }
    for (const auto &item : result["resources"])
    {
        McpResourceInfo resource;
        resource.uri = stringField(item, "uri");
        resource.name = stringField(item, "name");
        resource.description = stringField(item, "description");
        resource.mimeType = stringField(item, "mimeType");
        resource.raw = item;
        resources.push_back(std::move(resource));
    }
    return resources;
}

std::vector<McpPromptInfo> parsePrompts(const JsonValue &result)
{
    std::vector<McpPromptInfo> prompts;
    if (!result.isObject() || !result.isMember("prompts") ||
        !result["prompts"].isArray())
    {
        throw McpException(McpErrorCode::kProtocol,
                           "prompts/list result has no prompts array");
    }
    for (const auto &item : result["prompts"])
    {
        McpPromptInfo prompt;
        prompt.name = stringField(item, "name");
        prompt.description = stringField(item, "description");
        prompt.raw = item;
        prompts.push_back(std::move(prompt));
    }
    return prompts;
}

std::string jsonText(const JsonValue &value)
{
    JsonValueWriteOptions options;
    options.emitUTF8 = true;
    return value.toJsonString(options);
}

bool hasControlChar(const std::string &s)
{
    for (unsigned char c : s)
    {
        if (c < 0x20 || c == 0x7f)
        {
            return true;
        }
    }
    return false;
}
}

struct HttpMcpTransport::Impl
{
    std::string baseUrl;
    HttpMcpTransportOptions options;
    HttpClientPtr httpClient;
    // Bounded worker pool for the blocking sync HTTP calls
    // (replaces one detached thread per request).
    std::shared_ptr<ultrantor::ConcurrentTaskQueue> taskQueue;
    mutable std::mutex mutex;
    std::string sessionId;
    std::string protocolVersion;
};

namespace
{
JsonValue doHttpSend(const std::shared_ptr<HttpMcpTransport::Impl> &impl,
                     const JsonValue &request)
{
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(Post);
    req->setPath(impl->options.endpointPath);
    req->setBody(jsonText(request));
    req->setContentTypeString(std::string_view("application/json"));
    req->addHeader("Accept", "application/json, text/event-stream");
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (!impl->sessionId.empty())
        {
            req->addHeader("Mcp-Session-Id", impl->sessionId);
        }
        if (!impl->protocolVersion.empty())
        {
            req->addHeader("MCP-Protocol-Version", impl->protocolVersion);
        }
    }
    auto [res, resp] = impl->httpClient->sendRequest(req, impl->options.timeout);
    if (res != ReqResult::Ok || !resp)
    {
        throwTransport(res == ReqResult::Ok ? ReqResult::NetworkFailure : res);
    }
    {
        const std::string &session = resp->getHeader("mcp-session-id");
        if (!session.empty())
        {
            std::lock_guard<std::mutex> lock(impl->mutex);
            impl->sessionId = session;
        }
    }
    const int status = static_cast<int>(resp->statusCode());
    if (status == 202)
    {
        return JsonValue();
    }
    if (status >= 400)
    {
        throw McpException(McpErrorCode::kTransport,
                           "MCP HTTP " + std::to_string(status) + ": " +
                               excerpt(resp->body()),
                           status);
    }
    const std::string_view body = resp->body();
    if (body.empty())
    {
        return JsonValue();
    }
    const std::string &contentType = resp->getHeader("content-type");
    const bool isStream =
        contentType.find("text/event-stream") != std::string::npos;
    if (!isStream)
    {
        JsonValue value;
        std::string errs;
        if (!JsonValue::tryParse(body, value, &errs))
        {
            throw McpException(McpErrorCode::kProtocol,
                               "invalid JSON in MCP response: " +
                                   excerpt(errs));
        }
        return value;
    }
    const bool hasId = request.isMember("id");
    const JsonValue requestId = hasId ? request["id"] : JsonValue();
    SseParser parser;
    std::optional<JsonValue> matched;
    parser.feed(
        body, [&matched, &requestId, hasId](const SseEventView &event) {
            if (matched || event.data.empty())
            {
                return;
            }
            JsonValue value;
            if (!JsonValue::tryParse(event.data, value))
            {
                return;
            }
            if (!value.isObject())
            {
                return;
            }
            if (!hasId || (value.isMember("id") &&
                           value["id"] == requestId))
            {
                matched = std::move(value);
            }
        });
    if (matched)
    {
        return *matched;
    }
    if (!hasId)
    {
        return JsonValue();
    }
    throw McpException(McpErrorCode::kProtocol,
                       "SSE response contained no message with the "
                       "request id");
}
}

HttpMcpTransport::HttpMcpTransport(std::string baseUrl,
                                   HttpMcpTransportOptions options)
    : impl_(std::make_shared<Impl>())
{
    impl_->baseUrl = std::move(baseUrl);
    impl_->options = std::move(options);
    auto invalid = [](const std::string &message) {
        return McpException(McpErrorCode::kInvalidArgument, message);
    };
    auto lowerPrefix = [base = impl_->baseUrl](const char *prefix) {
        const size_t n = std::strlen(prefix);
        if (base.size() < n)
        {
            return false;
        }
        for (size_t i = 0; i < n; ++i)
        {
            if (std::tolower(static_cast<unsigned char>(base[i])) != prefix[i])
            {
                return false;
            }
        }
        return true;
    };
    size_t schemeLen = 0;
    if (lowerPrefix("https://"))
    {
        schemeLen = 8;
    }
    else if (lowerPrefix("http://"))
    {
        schemeLen = 7;
    }
    else
    {
        throw invalid("MCP baseUrl must start with http:// or https://");
    }
    while (impl_->baseUrl.size() > schemeLen &&
           impl_->baseUrl.back() == '/')
    {
        impl_->baseUrl.pop_back();
    }
    const std::string authority = impl_->baseUrl.substr(schemeLen);
    if (authority.empty() ||
        authority.find_first_of("/?#@") != std::string::npos)
    {
        throw invalid(
            "MCP baseUrl must be an origin like http://host:8080 (no path "
            "or userinfo); pass the path through endpointPath");
    }
    if (!std::isfinite(impl_->options.timeout) || impl_->options.timeout <= 0)
    {
        throw invalid("MCP timeout must be positive");
    }
    if (impl_->options.endpointPath.empty() ||
        impl_->options.endpointPath.front() != '/' ||
        hasControlChar(impl_->options.endpointPath))
    {
        throw invalid("MCP endpointPath must start with /");
    }
    for (const auto &[field, value] : impl_->options.headers)
    {
        (void)value;
        if (field.empty() || hasControlChar(field))
        {
            throw invalid("invalid MCP header name");
        }
    }
    try
    {
        impl_->httpClient = HttpClient::newHttpClient(impl_->baseUrl,
                                                      impl_->options.loop,
                                                      impl_->options.validateCert);
    }
    catch (const std::exception &e)
    {
        throw McpException(McpErrorCode::kConnection,
                           std::string("failed to create HTTP client: ") +
                               e.what());
    }
    for (const auto &[field, value] : impl_->options.headers)
    {
        impl_->httpClient->addHeader(field, value);
    }
    impl_->taskQueue = std::make_shared<ultrantor::ConcurrentTaskQueue>(
        4, "mcp-http");
}

std::shared_ptr<HttpMcpTransport> HttpMcpTransport::newHttpTransport(
    const std::string &baseUrl, const HttpMcpTransportOptions &options)
{
    return std::shared_ptr<HttpMcpTransport>(
        new HttpMcpTransport(baseUrl, options));
}

void HttpMcpTransport::send(const JsonValue &request,
                            ResponseCallback &&responseCallback,
                            ErrorCallback &&errorCallback)
{
    auto impl = impl_;
    try
    {
        // Bounded pool instead of a detached thread per request.
        // The task captures the queue so it stays alive while queued.
        auto queue = impl->taskQueue;
        if (!queue)
        {
            throw McpException(McpErrorCode::kInternalError,
                               "MCP transport has no task queue");
        }
        std::function<void()> task =
            [impl, queue, request,
             responseCallback = std::move(responseCallback),
             errorCallback = std::move(errorCallback)]() mutable {
                try
                {
                    JsonValue response = doHttpSend(impl, request);
                    invokeTransportResponse(responseCallback, response);
                }
                catch (const McpException &e)
                {
                    invokeTransportError(errorCallback, e);
                }
                catch (const std::exception &e)
                {
                    invokeTransportError(
                        errorCallback,
                        McpException(McpErrorCode::kInternalError, e.what()));
                }
                catch (...)
                {
                    invokeTransportError(
                        errorCallback,
                        McpException(McpErrorCode::kInternalError,
                                     "unknown error during MCP HTTP request"));
                }
            };
        queue->runTaskInQueue(std::move(task));
    }
    catch (const std::exception &e)
    {
        invokeTransportError(
            errorCallback,
            McpException(McpErrorCode::kInternalError,
                         std::string("failed to queue MCP worker task: ") +
                             e.what()));
    }
    catch (...)
    {
        invokeTransportError(
            errorCallback,
            McpException(McpErrorCode::kInternalError,
                         "failed to queue MCP worker task"));
    }
}

void HttpMcpTransport::setProtocolVersion(const std::string &version)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->protocolVersion = version;
}

std::string HttpMcpTransport::sessionId() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->sessionId;
}

std::string HttpMcpTransport::protocolVersion() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->protocolVersion;
}

struct McpClient::Impl
    : std::enable_shared_from_this<McpClient::Impl>
{
    std::shared_ptr<McpTransport> transport;
    McpClientOptions options;
    std::atomic<int64_t> nextId{0};
    mutable std::mutex mutex;
    McpServerInfo serverInfo;
    bool initialized{false};

    // Lives on Impl (not McpClient) so async completion chains can
    // hold a shared_ptr<Impl> instead of a raw McpClient*.
    void doRequest(const std::string &method,
                   const JsonValue &params,
                   bool isNotification,
                   McpResultCallback &&resultCallback,
                   McpExceptionCallback &&exceptionCallback);
};

McpClient::McpClient(std::shared_ptr<McpTransport> transport,
                     McpClientOptions options)
    : impl_(std::make_shared<Impl>())
{
    if (!transport)
    {
        throw McpException(McpErrorCode::kInvalidArgument,
                           "McpClient needs a transport");
    }
    impl_->transport = std::move(transport);
    impl_->options = std::move(options);
}

McpClient::~McpClient() = default;

bool McpClient::isInitialized() const noexcept
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->initialized;
}

McpServerInfo McpClient::serverInfo() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->serverInfo;
}

void McpClient::doRequest(const std::string &method,
                          const JsonValue &params,
                          bool isNotification,
                          McpResultCallback &&resultCallback,
                          McpExceptionCallback &&exceptionCallback)
{
    impl_->doRequest(method,
                     params,
                     isNotification,
                     std::move(resultCallback),
                     std::move(exceptionCallback));
}

void McpClient::Impl::doRequest(const std::string &method,
                                const JsonValue &params,
                                bool isNotification,
                                McpResultCallback &&resultCallback,
                                McpExceptionCallback &&exceptionCallback)
{
    auto impl = shared_from_this();
    JsonValue rpc(JsonValue::Type::Object);
    rpc.insertOrAssign("jsonrpc", JsonValue("2.0"));
    JsonValue requestId;
    if (!isNotification)
    {
        requestId = JsonValue(impl->nextId.fetch_add(1) + 1);
        rpc.insertOrAssign("id", requestId);
    }
    rpc.insertOrAssign("method", JsonValue(method));
    rpc.insertOrAssign("params", params.isNull()
                                     ? JsonValue(JsonValue::Type::Object)
                                     : params);
    impl->transport->send(
        rpc,
        [impl, isNotification, requestId,
         resultCallback = std::move(resultCallback),
         exceptionCallback = std::move(exceptionCallback)](
            const JsonValue &response) mutable {
            auto fail = [&exceptionCallback](McpErrorCode code,
                                             const std::string &message,
                                             int rpcCode = 0) {
                invokeError(exceptionCallback,
                            McpException(code, message, rpcCode));
            };
            if (response.isNull())
            {
                if (isNotification)
                {
                    McpResult result;
                    result.ok = true;
                    invokeResult(resultCallback, result);
                }
                else
                {
                    fail(McpErrorCode::kProtocol,
                         "empty response to a JSON-RPC request");
                }
                return;
            }
            if (!response.isObject())
            {
                fail(McpErrorCode::kProtocol,
                     "JSON-RPC response is not an object");
                return;
            }
            // One copy into a mutable local; from here the result
            // member is moved out (no second deep copy for raw).
            JsonValue owned = response;
            if (owned.isMember("jsonrpc") && owned["jsonrpc"].isString() &&
                owned["jsonrpc"].asStringView() != "2.0")
            {
                fail(McpErrorCode::kProtocol,
                     "JSON-RPC response has wrong jsonrpc version");
                return;
            }
            if (owned.isMember("error"))
            {
                const JsonValue &error = owned["error"];
                int rpcCode = 0;
                std::string message = "MCP server error";
                if (error.isObject())
                {
                    if (error.isMember("code") &&
                        error["code"].isIntegral())
                    {
                        rpcCode = static_cast<int>(error["code"].asInt64());
                    }
                    message = stringField(error, "message").empty()
                                  ? message
                                  : stringField(error, "message");
                }
                fail(McpErrorCode::kProtocol, message, rpcCode);
                return;
            }
            if (!isNotification && owned.isMember("id") &&
                owned["id"] != requestId)
            {
                fail(McpErrorCode::kProtocol,
                     "JSON-RPC response id does not match the request");
                return;
            }
            McpResult result;
            result.result = owned.isMember("result")
                                ? std::move(owned["result"])
                                : JsonValue();
            result.rawResponse = std::move(owned);
            result.ok = true;
            invokeResult(resultCallback, result);
            (void)impl;
        },
        [exceptionCallback = std::move(exceptionCallback)](
            const McpException &e) mutable {
            invokeError(exceptionCallback, e);
        });
}

void McpClient::request(const std::string &method,
                        const JsonValue &params,
                        McpResultCallback &&resultCallback,
                        McpExceptionCallback &&exceptionCallback)
{
    if (method.empty())
    {
        invokeError(exceptionCallback,
                    McpException(McpErrorCode::kInvalidArgument,
                                 "MCP method must not be empty"));
        return;
    }
    doRequest(method, params, false, std::move(resultCallback),
              std::move(exceptionCallback));
}

void McpClient::notify(const std::string &method,
                       const JsonValue &params,
                       McpResultCallback &&resultCallback,
                       McpExceptionCallback &&exceptionCallback)
{
    if (method.empty())
    {
        invokeError(exceptionCallback,
                    McpException(McpErrorCode::kInvalidArgument,
                                 "MCP method must not be empty"));
        return;
    }
    doRequest(method, params, true, std::move(resultCallback),
              std::move(exceptionCallback));
}

void McpClient::initialize(McpResultCallback &&resultCallback,
                           McpExceptionCallback &&exceptionCallback)
{
    auto impl = impl_;
    JsonValue params(JsonValue::Type::Object);
    params.insertOrAssign("protocolVersion",
                          JsonValue(impl->options.protocolVersion));
    params.insertOrAssign("capabilities",
                          JsonValue(JsonValue::Type::Object));
    JsonValue clientInfo(JsonValue::Type::Object);
    clientInfo.insertOrAssign("name", JsonValue(impl->options.clientName));
    clientInfo.insertOrAssign("version",
                              JsonValue(impl->options.clientVersion));
    params.insertOrAssign("clientInfo", std::move(clientInfo));
    doRequest(
        "initialize", params, false,
        [impl, resultCallback = std::move(resultCallback)](
            const McpResult &initResult) mutable {
            McpServerInfo info;
            if (initResult.result.isObject() &&
                initResult.result.isMember("serverInfo"))
            {
                info.name =
                    stringField(initResult.result["serverInfo"], "name");
                info.version =
                    stringField(initResult.result["serverInfo"], "version");
            }
            info.negotiatedProtocolVersion =
                stringField(initResult.result, "protocolVersion");
            if (info.negotiatedProtocolVersion.empty())
            {
                info.negotiatedProtocolVersion = impl->options.protocolVersion;
            }
            if (initResult.result.isObject() &&
                initResult.result.isMember("capabilities"))
            {
                info.capabilities = initResult.result["capabilities"];
            }
            info.raw = initResult.result;
            {
                std::lock_guard<std::mutex> lock(impl->mutex);
                impl->serverInfo = info;
                impl->initialized = true;
            }
            impl->transport->setProtocolVersion(
                info.negotiatedProtocolVersion);
            impl->doRequest(
                "notifications/initialized",
                JsonValue(JsonValue::Type::Object), true,
                [resultCallback, initResult](const McpResult &) mutable {
                    invokeResult(resultCallback, initResult);
                },
                [resultCallback, initResult](const McpException &) mutable {
                    invokeResult(resultCallback, initResult);
                });
        },
        std::move(exceptionCallback));
}

void McpClient::listTools(McpToolsCallback &&resultCallback,
                          McpExceptionCallback &&exceptionCallback)
{
    request(
        "tools/list", JsonValue(JsonValue::Type::Object),
        [resultCallback = std::move(resultCallback),
         exceptionCallback](const McpResult &r) mutable {
            try
            {
                auto tools = parseTools(r.result);
                if (resultCallback)
                {
                    resultCallback(tools);
                }
            }
            catch (const McpException &e)
            {
                invokeError(exceptionCallback, e);
            }
        },
        std::move(exceptionCallback));
}

void McpClient::callTool(const std::string &name,
                         const JsonValue &arguments,
                         McpResultCallback &&resultCallback,
                         McpExceptionCallback &&exceptionCallback)
{
    JsonValue params(JsonValue::Type::Object);
    params.insertOrAssign("name", JsonValue(name));
    params.insertOrAssign("arguments", arguments.isNull()
                                           ? JsonValue(JsonValue::Type::Object)
                                           : arguments);
    request("tools/call", params, std::move(resultCallback),
            std::move(exceptionCallback));
}

void McpClient::listResources(McpResourcesCallback &&resultCallback,
                              McpExceptionCallback &&exceptionCallback)
{
    request(
        "resources/list", JsonValue(JsonValue::Type::Object),
        [resultCallback = std::move(resultCallback),
         exceptionCallback](const McpResult &r) mutable {
            try
            {
                auto resources = parseResources(r.result);
                if (resultCallback)
                {
                    resultCallback(resources);
                }
            }
            catch (const McpException &e)
            {
                invokeError(exceptionCallback, e);
            }
        },
        std::move(exceptionCallback));
}

void McpClient::readResource(const std::string &uri,
                             McpResultCallback &&resultCallback,
                             McpExceptionCallback &&exceptionCallback)
{
    JsonValue params(JsonValue::Type::Object);
    params.insertOrAssign("uri", JsonValue(uri));
    request("resources/read", params, std::move(resultCallback),
            std::move(exceptionCallback));
}

void McpClient::listPrompts(McpPromptsCallback &&resultCallback,
                            McpExceptionCallback &&exceptionCallback)
{
    request(
        "prompts/list", JsonValue(JsonValue::Type::Object),
        [resultCallback = std::move(resultCallback),
         exceptionCallback](const McpResult &r) mutable {
            try
            {
                auto prompts = parsePrompts(r.result);
                if (resultCallback)
                {
                    resultCallback(prompts);
                }
            }
            catch (const McpException &e)
            {
                invokeError(exceptionCallback, e);
            }
        },
        std::move(exceptionCallback));
}

void McpClient::getPrompt(const std::string &name,
                          const JsonValue &arguments,
                          McpResultCallback &&resultCallback,
                          McpExceptionCallback &&exceptionCallback)
{
    JsonValue params(JsonValue::Type::Object);
    params.insertOrAssign("name", JsonValue(name));
    params.insertOrAssign("arguments", arguments.isNull()
                                           ? JsonValue(JsonValue::Type::Object)
                                           : arguments);
    request("prompts/get", params, std::move(resultCallback),
            std::move(exceptionCallback));
}

void McpClient::ping(McpResultCallback &&resultCallback,
                     McpExceptionCallback &&exceptionCallback)
{
    request("ping", JsonValue(JsonValue::Type::Object),
            std::move(resultCallback), std::move(exceptionCallback));
}

McpResult McpClient::doRequestSync(const std::string &method,
                                   const JsonValue &params)
{
    std::promise<McpResult> prom;
    auto future = prom.get_future();
    request(
        method, params,
        [&prom](const McpResult &r) { prom.set_value(r); },
        [&prom](const McpException &e) {
            prom.set_exception(std::make_exception_ptr(e));
        });
    return future.get();
}

McpResult McpClient::requestSync(const std::string &method,
                                 const JsonValue &params)
{
    return doRequestSync(method, params);
}

McpResult McpClient::initializeSync()
{
    std::promise<McpResult> prom;
    auto future = prom.get_future();
    initialize(
        [&prom](const McpResult &r) { prom.set_value(r); },
        [&prom](const McpException &e) {
            prom.set_exception(std::make_exception_ptr(e));
        });
    return future.get();
}

std::vector<McpToolInfo> McpClient::listToolsSync()
{
    return parseTools(doRequestSync("tools/list",
                                    JsonValue(JsonValue::Type::Object))
                          .result);
}

JsonValue McpClient::callToolSync(const std::string &name,
                                  const JsonValue &arguments)
{
    JsonValue params(JsonValue::Type::Object);
    params.insertOrAssign("name", JsonValue(name));
    params.insertOrAssign("arguments", arguments.isNull()
                                           ? JsonValue(JsonValue::Type::Object)
                                           : arguments);
    return doRequestSync("tools/call", params).result;
}

std::vector<McpResourceInfo> McpClient::listResourcesSync()
{
    return parseResources(
        doRequestSync("resources/list", JsonValue(JsonValue::Type::Object))
            .result);
}

JsonValue McpClient::readResourceSync(const std::string &uri)
{
    JsonValue params(JsonValue::Type::Object);
    params.insertOrAssign("uri", JsonValue(uri));
    return doRequestSync("resources/read", params).result;
}

std::vector<McpPromptInfo> McpClient::listPromptsSync()
{
    return parsePrompts(
        doRequestSync("prompts/list", JsonValue(JsonValue::Type::Object))
            .result);
}

JsonValue McpClient::getPromptSync(const std::string &name,
                                   const JsonValue &arguments)
{
    JsonValue params(JsonValue::Type::Object);
    params.insertOrAssign("name", JsonValue(name));
    params.insertOrAssign("arguments", arguments.isNull()
                                           ? JsonValue(JsonValue::Type::Object)
                                           : arguments);
    return doRequestSync("prompts/get", params).result;
}

}
}
