#pragma once

#include <drogon/exports.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/JsonValue.h>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace drogon
{
namespace mcp
{
using McpToolHandler = std::function<JsonValue(const JsonValue &arguments)>;
struct McpToolDefinition
{
    std::string name;
    std::string description;
    JsonValue inputSchema;
    McpToolHandler handler;
};
using McpResourceHandler = std::function<JsonValue(const std::string &uri)>;
struct McpResourceDefinition
{
    std::string uri;
    std::string name;
    std::string description;
    std::string mimeType{"text/plain"};
    McpResourceHandler handler;
};
using McpPromptHandler = std::function<JsonValue(const JsonValue &arguments)>;
struct McpPromptArgument
{
    std::string name;
    std::string description;
    bool required{false};
};
struct McpPromptDefinition
{
    std::string name;
    std::string description;
    std::vector<McpPromptArgument> arguments;
    McpPromptHandler handler;
};

struct McpServerInfoDef
{
    std::string name{"drogon-mcp"};
    std::string version{"1.0"};
};
class DROGON_EXPORT McpServer
{
  public:
    explicit McpServer(McpServerInfoDef info = {});
    ~McpServer();

    McpServer(const McpServer &) = delete;
    McpServer &operator=(const McpServer &) = delete;

    void registerTool(McpToolDefinition tool);
    void registerResource(McpResourceDefinition resource);
    void registerPrompt(McpPromptDefinition prompt);
    size_t toolCount() const;
    size_t resourceCount() const;
    size_t promptCount() const;
    const McpServerInfoDef &serverInfo() const noexcept
    {
        return info_;
    }
    std::optional<JsonValue> handleJsonRpc(const JsonValue &request);
    void handleHttpRequest(
        const HttpRequestPtr &req,
        const std::function<void(const HttpResponsePtr &)> &callback);
    void registerHttpHandler(const std::string &path);

  private:
    McpServerInfoDef info_;
    mutable std::mutex mutex_;
    std::vector<McpToolDefinition> tools_;
    std::vector<McpResourceDefinition> resources_;
    std::vector<McpPromptDefinition> prompts_;
};

}
}
