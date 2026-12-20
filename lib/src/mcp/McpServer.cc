#include <drogon/mcp/McpServer.h>

#include <drogon/HttpAppFramework.h>
#include <drogon/utils/HttpConstraint.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <utility>

namespace drogon
{
namespace mcp
{
namespace
{
std::string jsonText(const JsonValue &value)
{
    JsonValueWriteOptions options;
    options.emitUTF8 = true;
    return value.toJsonString(options);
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

JsonValue makeError(const JsonValue &id, int code, const std::string &message)
{
    JsonValue rpc(JsonValue::Type::Object);
    rpc.insertOrAssign("jsonrpc", JsonValue("2.0"));
    rpc.insertOrAssign("id", id);
    JsonValue error(JsonValue::Type::Object);
    error.insertOrAssign("code", JsonValue(code));
    error.insertOrAssign("message", JsonValue(message));
    rpc.insertOrAssign("error", std::move(error));
    return rpc;
}

JsonValue makeResult(const JsonValue &id, JsonValue result)
{
    JsonValue rpc(JsonValue::Type::Object);
    rpc.insertOrAssign("jsonrpc", JsonValue("2.0"));
    rpc.insertOrAssign("id", id);
    rpc.insertOrAssign("result", std::move(result));
    return rpc;
}

JsonValue emptyResult()
{
    return JsonValue(JsonValue::Type::Object);
}

JsonValue negotiateVersion(const JsonValue &params)
{
    static const char *kSupported[] = {"2025-06-18", "2025-03-26",
                                       "2024-11-05"};
    const std::string requested = stringField(params, "protocolVersion");
    for (const char *version : kSupported)
    {
        if (requested == version)
        {
            return JsonValue(requested);
        }
    }
    return JsonValue(std::string(kSupported[0]));
}

JsonValue wrapToolValue(const JsonValue &value)
{
    if (value.isObject() && value.isMember("content"))
    {
        JsonValue result = value;
        if (!result.isMember("isError"))
        {
            result.insertOrAssign("isError", JsonValue(false));
        }
        return result;
    }
    JsonValue result(JsonValue::Type::Object);
    JsonValue content(JsonValue::Type::Array);
    JsonValue block(JsonValue::Type::Object);
    block.insertOrAssign("type", JsonValue("text"));
    block.insertOrAssign(
        "text",
        JsonValue(value.isString() ? value.asString() : jsonText(value)));
    content.append(std::move(block));
    result.insertOrAssign("content", std::move(content));
    result.insertOrAssign("isError", JsonValue(false));
    return result;
}

JsonValue toolErrorResult(const std::string &message)
{
    JsonValue result(JsonValue::Type::Object);
    JsonValue content(JsonValue::Type::Array);
    JsonValue block(JsonValue::Type::Object);
    block.insertOrAssign("type", JsonValue("text"));
    block.insertOrAssign("text", JsonValue(message));
    content.append(std::move(block));
    result.insertOrAssign("content", std::move(content));
    result.insertOrAssign("isError", JsonValue(true));
    return result;
}
}

McpServer::McpServer(McpServerInfoDef info) : info_(std::move(info))
{
}

McpServer::~McpServer() = default;

void McpServer::registerTool(McpToolDefinition tool)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &existing : tools_)
    {
        if (existing.name == tool.name)
        {
            existing = std::move(tool);
            return;
        }
    }
    tools_.push_back(std::move(tool));
}

void McpServer::registerResource(McpResourceDefinition resource)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &existing : resources_)
    {
        if (existing.uri == resource.uri)
        {
            existing = std::move(resource);
            return;
        }
    }
    resources_.push_back(std::move(resource));
}

void McpServer::registerPrompt(McpPromptDefinition prompt)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &existing : prompts_)
    {
        if (existing.name == prompt.name)
        {
            existing = std::move(prompt);
            return;
        }
    }
    prompts_.push_back(std::move(prompt));
}

size_t McpServer::toolCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return tools_.size();
}

size_t McpServer::resourceCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return resources_.size();
}

size_t McpServer::promptCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return prompts_.size();
}

std::optional<JsonValue> McpServer::handleJsonRpc(const JsonValue &request)
{
    if (!request.isObject())
    {
        return makeError(JsonValue(), -32600, "Invalid Request");
    }
    const bool isNotification = !request.isMember("id");
    const JsonValue id = isNotification ? JsonValue() : request["id"];
    const std::string method = stringField(request, "method");
    if (method.empty())
    {
        return makeError(id, -32600, "Invalid Request: missing method");
    }
    if (method.rfind("notifications/", 0) == 0)
    {
        return std::nullopt;
    }
    const JsonValue emptyParams;
    const JsonValue &params =
        request.isMember("params") ? request["params"] : emptyParams;
    auto paramsObject = [&params]() {
        return params.isObject() ? params : JsonValue();
    };

    if (method == "initialize")
    {
        JsonValue result(JsonValue::Type::Object);
        result.insertOrAssign("protocolVersion",
                              negotiateVersion(paramsObject()));
        JsonValue capabilities(JsonValue::Type::Object);
        JsonValue tools(JsonValue::Type::Object);
        tools.insertOrAssign("listChanged", JsonValue(false));
        capabilities.insertOrAssign("tools", std::move(tools));
        JsonValue resources(JsonValue::Type::Object);
        resources.insertOrAssign("subscribe", JsonValue(false));
        resources.insertOrAssign("listChanged", JsonValue(false));
        capabilities.insertOrAssign("resources", std::move(resources));
        JsonValue prompts(JsonValue::Type::Object);
        prompts.insertOrAssign("listChanged", JsonValue(false));
        capabilities.insertOrAssign("prompts", std::move(prompts));
        result.insertOrAssign("capabilities", std::move(capabilities));
        JsonValue serverInfo(JsonValue::Type::Object);
        serverInfo.insertOrAssign("name", JsonValue(info_.name));
        serverInfo.insertOrAssign("version", JsonValue(info_.version));
        result.insertOrAssign("serverInfo", std::move(serverInfo));
        return makeResult(id, std::move(result));
    }
    if (method == "ping")
    {
        return makeResult(id, emptyResult());
    }
    if (method == "tools/list")
    {
        JsonValue tools(JsonValue::Type::Array);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto &tool : tools_)
            {
                JsonValue item(JsonValue::Type::Object);
                item.insertOrAssign("name", JsonValue(tool.name));
                item.insertOrAssign("description",
                                    JsonValue(tool.description));
                item.insertOrAssign(
                    "inputSchema",
                    tool.inputSchema.isNull()
                        ? JsonValue(JsonValue::Type::Object)
                        : tool.inputSchema);
                tools.append(std::move(item));
            }
        }
        JsonValue result(JsonValue::Type::Object);
        result.insertOrAssign("tools", std::move(tools));
        return makeResult(id, std::move(result));
    }
    if (method == "tools/call")
    {
        const JsonValue fallbackArguments(JsonValue::Type::Object);
        const JsonValue &arguments =
            params.isObject() && params.isMember("arguments") &&
                    params["arguments"].isObject()
                ? params["arguments"]
                : fallbackArguments;
        const std::string name = stringField(params, "name");
        McpToolHandler handler;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto &tool : tools_)
            {
                if (tool.name == name)
                {
                    handler = tool.handler;
                    break;
                }
            }
        }
        if (!handler)
        {
            return makeError(id, -32602, "tool not found: " + name);
        }
        try
        {
            return makeResult(id, wrapToolValue(handler(arguments)));
        }
        catch (const std::exception &e)
        {
            return makeResult(id, toolErrorResult(e.what()));
        }
        catch (...)
        {
            return makeResult(id, toolErrorResult("unknown tool error"));
        }
    }
    if (method == "resources/list")
    {
        JsonValue resources(JsonValue::Type::Array);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto &resource : resources_)
            {
                JsonValue item(JsonValue::Type::Object);
                item.insertOrAssign("uri", JsonValue(resource.uri));
                item.insertOrAssign("name", JsonValue(resource.name));
                item.insertOrAssign("description",
                                    JsonValue(resource.description));
                item.insertOrAssign("mimeType",
                                    JsonValue(resource.mimeType));
                resources.append(std::move(item));
            }
        }
        JsonValue result(JsonValue::Type::Object);
        result.insertOrAssign("resources", std::move(resources));
        return makeResult(id, std::move(result));
    }
    if (method == "resources/templates/list")
    {
        JsonValue result(JsonValue::Type::Object);
        result.insertOrAssign("resourceTemplates",
                              JsonValue(JsonValue::Type::Array));
        return makeResult(id, std::move(result));
    }
    if (method == "resources/read")
    {
        const std::string uri = stringField(params, "uri");
        McpResourceDefinition definition;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto &resource : resources_)
            {
                if (resource.uri == uri)
                {
                    definition = resource;
                    found = true;
                    break;
                }
            }
        }
        if (!found || !definition.handler)
        {
            return makeError(id, -32602, "resource not found: " + uri);
        }
        try
        {
            JsonValue produced = definition.handler(uri);
            if (produced.isObject() && produced.isMember("contents"))
            {
                return makeResult(id, std::move(produced));
            }
            JsonValue contents(JsonValue::Type::Array);
            if (produced.isObject() &&
                (produced.isMember("text") || produced.isMember("blob")))
            {
                JsonValue item = produced;
                if (!item.isMember("uri"))
                {
                    item.insertOrAssign("uri", JsonValue(uri));
                }
                if (!item.isMember("mimeType") &&
                    !definition.mimeType.empty())
                {
                    item.insertOrAssign("mimeType",
                                        JsonValue(definition.mimeType));
                }
                contents.append(std::move(item));
            }
            else
            {
                JsonValue item(JsonValue::Type::Object);
                item.insertOrAssign("uri", JsonValue(uri));
                if (!definition.mimeType.empty())
                {
                    item.insertOrAssign("mimeType",
                                        JsonValue(definition.mimeType));
                }
                item.insertOrAssign(
                    "text",
                    JsonValue(produced.isString() ? produced.asString()
                                                  : jsonText(produced)));
                contents.append(std::move(item));
            }
            JsonValue result(JsonValue::Type::Object);
            result.insertOrAssign("contents", std::move(contents));
            return makeResult(id, std::move(result));
        }
        catch (const std::exception &e)
        {
            return makeError(id, -32603, e.what());
        }
        catch (...)
        {
            return makeError(id, -32603, "unknown resource error");
        }
    }
    if (method == "prompts/list")
    {
        JsonValue prompts(JsonValue::Type::Array);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto &prompt : prompts_)
            {
                JsonValue item(JsonValue::Type::Object);
                item.insertOrAssign("name", JsonValue(prompt.name));
                item.insertOrAssign("description",
                                    JsonValue(prompt.description));
                JsonValue arguments(JsonValue::Type::Array);
                for (const auto &argument : prompt.arguments)
                {
                    JsonValue entry(JsonValue::Type::Object);
                    entry.insertOrAssign("name", JsonValue(argument.name));
                    entry.insertOrAssign("description",
                                         JsonValue(argument.description));
                    entry.insertOrAssign("required",
                                         JsonValue(argument.required));
                    arguments.append(std::move(entry));
                }
                item.insertOrAssign("arguments", std::move(arguments));
                prompts.append(std::move(item));
            }
        }
        JsonValue result(JsonValue::Type::Object);
        result.insertOrAssign("prompts", std::move(prompts));
        return makeResult(id, std::move(result));
    }
    if (method == "prompts/get")
    {
        const JsonValue fallbackArguments(JsonValue::Type::Object);
        const JsonValue &arguments =
            params.isObject() && params.isMember("arguments") &&
                    params["arguments"].isObject()
                ? params["arguments"]
                : fallbackArguments;
        const std::string name = stringField(params, "name");
        McpPromptDefinition definition;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto &prompt : prompts_)
            {
                if (prompt.name == name)
                {
                    definition = prompt;
                    found = true;
                    break;
                }
            }
        }
        if (!found || !definition.handler)
        {
            return makeError(id, -32602, "prompt not found: " + name);
        }
        try
        {
            JsonValue produced = definition.handler(arguments);
            if (produced.isObject() && produced.isMember("messages"))
            {
                return makeResult(id, std::move(produced));
            }
            JsonValue result(JsonValue::Type::Object);
            if (!definition.description.empty())
            {
                result.insertOrAssign("description",
                                      JsonValue(definition.description));
            }
            JsonValue messages(JsonValue::Type::Array);
            JsonValue message(JsonValue::Type::Object);
            message.insertOrAssign("role", JsonValue("user"));
            JsonValue content(JsonValue::Type::Object);
            content.insertOrAssign("type", JsonValue("text"));
            content.insertOrAssign(
                "text",
                JsonValue(produced.isString() ? produced.asString()
                                              : jsonText(produced)));
            message.insertOrAssign("content", std::move(content));
            messages.append(std::move(message));
            result.insertOrAssign("messages", std::move(messages));
            return makeResult(id, std::move(result));
        }
        catch (const std::exception &e)
        {
            return makeError(id, -32603, e.what());
        }
        catch (...)
        {
            return makeError(id, -32603, "unknown prompt error");
        }
    }
    return makeError(id, -32601, "Method not found: " + method);
}

void McpServer::handleHttpRequest(
    const HttpRequestPtr &req,
    const std::function<void(const HttpResponsePtr &)> &callback)
{
    auto respond = [&callback](const HttpResponsePtr &resp) {
        if (callback)
        {
            callback(resp);
        }
    };
    if (!req || req->method() != Post)
    {
        auto resp = HttpResponse::newHttpJsonResponse(
            makeError(JsonValue(), -32600, "Method Not Allowed"));
        resp->setStatusCode(k405MethodNotAllowed);
        respond(resp);
        return;
    }
    const auto &json = req->getJsonObject();
    if (!json || !json->isObject())
    {
        auto resp = HttpResponse::newHttpJsonResponse(
            makeError(JsonValue(), -32700, "Parse error"));
        resp->setStatusCode(k400BadRequest);
        respond(resp);
        return;
    }
    auto handled = handleJsonRpc(*json);
    if (!handled)
    {
        auto resp = HttpResponse::newHttpResponse(k202Accepted, CT_NONE);
        respond(resp);
        return;
    }
    respond(HttpResponse::newHttpJsonResponse(std::move(*handled)));
}

void McpServer::registerHttpHandler(const std::string &path)
{
    const std::weak_ptr<McpServer> weakSelf = weak_from_this();
    if (!weakSelf.expired())
    {
        // Shared-managed server: capture weakly so a destroyed server
        // yields 503 instead of a use-after-free.
        app().registerHandler(
            path,
            [weakSelf](
                const HttpRequestPtr &req,
                std::function<void(const HttpResponsePtr &)> &&callback) {
                auto self = weakSelf.lock();
                if (!self)
                {
                    auto resp = HttpResponse::newHttpJsonResponse(
                        makeError(JsonValue(),
                                  -32603,
                                  "MCP server is no longer available"));
                    resp->setStatusCode(k503ServiceUnavailable);
                    callback(resp);
                    return;
                }
                self->handleHttpRequest(req, callback);
            },
            {internal::HttpConstraint(drogon::Post)});
        return;
    }
    // Not shared_ptr-managed (e.g. stack-constructed): weak_from_this()
    // is empty, so fall back to a raw 'this' capture. The application
    // is then responsible for keeping the server alive until the route
    // is torn down.
    LOG_WARN << "McpServer::registerHttpHandler: the server is not managed "
                "by std::shared_ptr; the registered handler captures 'this' "
                "and the application must keep the server alive while the "
                "route is registered";
    app().registerHandler(
        path,
        [this](const HttpRequestPtr &req,
               std::function<void(const HttpResponsePtr &)> &&callback) {
            handleHttpRequest(req, callback);
        },
        {internal::HttpConstraint(drogon::Post)});
}

}
}
