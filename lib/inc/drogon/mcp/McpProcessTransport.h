#pragma once

#include <drogon/mcp/McpClient.h>

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace drogon
{
namespace mcp
{

struct McpProcessOptions
{
    std::map<std::string, std::string> env;
    bool replaceEnvironment{false};
    std::string workingDir;
    std::size_t maxLineBytes{16 * 1024 * 1024};
    // Per-request deadline for in-flight stdio requests; 0 disables it.
    // Expired entries are reaped with a kTimeout error instead of pinning
    // their callbacks (and blocking synchronous callers) forever when the
    // child process hangs without answering.
    double requestTimeoutSeconds{30.0};
};

class DROGON_EXPORT McpProcessTransport : public McpStdioTransport
{
  public:
    static std::shared_ptr<McpProcessTransport> newProcessTransport(
        const std::string &command,
        const std::vector<std::string> &args = {},
        const McpProcessOptions &options = {});

    ~McpProcessTransport();

    void send(const JsonValue &request,
              ResponseCallback &&responseCallback,
              ErrorCallback &&errorCallback) override;
    void setProtocolVersion(const std::string &version) override;

    bool writeLine(const std::string &line) override;
    bool readLine(std::string &line) override;

    void shutdown();

    bool isRunning() const noexcept;

    long childPid() const noexcept;

    std::string protocolVersion() const;

    struct Impl;

  private:
    McpProcessTransport(std::string command,
                        std::vector<std::string> args,
                        McpProcessOptions options);
    std::shared_ptr<Impl> impl_;
};

using McpProcessTransportPtr = std::shared_ptr<McpProcessTransport>;
}
}