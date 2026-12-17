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
    // Environment variables added to (or replacing) the child environment.
    std::map<std::string, std::string> env;
    // When true the child receives only "env" instead of the parent
    // environment.
    bool replaceEnvironment{false};
    // Working directory for the child process (empty = inherit the parent's).
    std::string workingDir;
    // Maximum number of bytes for a single line received from the server's
    // stdout. A longer line terminates the transport.
    std::size_t maxLineBytes{16 * 1024 * 1024};
};

// Concrete MCP stdio transport (the transport defined by the MCP
// specification): it spawns a server process and exchanges newline-delimited
// JSON-RPC 2.0 messages over the child's stdin/stdout pipes.
//
// Behaviour:
// - send() serializes the request to a single line, writes it to the child's
//   stdin and correlates the response by the JSON-RPC "id".
// - For notifications (requests without "id") the response callback is
//   invoked immediately with a null JsonValue once the line is written
//   (same semantics as the HTTP 202 of HttpMcpTransport).
// - A dedicated reader thread consumes the server's stdout and dispatches
//   matched responses. Unsolicited server messages (notifications and
//   server->client requests) are logged and dropped, because the
//   McpTransport interface has no push channel.
// - writeLine()/readLine() from McpStdioTransport are implemented on top of
//   the child pipes. readLine() is intended to be called only from the
//   transport's own reader thread.
// - shutdown() (also called by the destructor) closes the child's stdin,
//   sends SIGTERM (escalating to SIGKILL after ~2 seconds), joins the reader
//   thread, reaps the child process and fails all in-flight requests.
// - SIGPIPE is set to SIG_IGN process-wide (consistent with Drogon's TCP
//   servers) so writes to a dead child return EPIPE instead of crashing.
//
// Requires a POSIX fork/exec environment; on other platforms the factory and
// constructor throw McpException(kInternalError).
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

    // Appends "line" + "\n" to the child's stdin. Returns false when the
    // transport is not running or the write failed.
    bool writeLine(const std::string &line) override;
    // Blocks until one line (without the trailing "\n") is read from the
    // child's stdout. Returns false on EOF, error or maxLineBytes overflow.
    bool readLine(std::string &line) override;

    // Terminates the server process and releases all resources. Safe to call
    // more than once; the destructor calls it as well.
    void shutdown();

    bool isRunning() const noexcept;

    // PID of the child process, or -1 when it is not spawned / reaped.
    long childPid() const noexcept;

    // The last protocol version passed to setProtocolVersion().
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