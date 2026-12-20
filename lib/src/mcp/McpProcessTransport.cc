#include <drogon/mcp/McpProcessTransport.h>

#include <ultrantor/utils/Logger.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
extern char **environ;
#endif

namespace drogon
{
namespace mcp
{
namespace
{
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

[[maybe_unused]] void invokeTransportResponse(const McpTransport::ResponseCallback &cb,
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
}

#if !defined(_WIN32)

namespace
{
constexpr std::size_t kMaxErrorExcerpt = 512;
constexpr std::size_t kReadChunkBytes = 65536;
#ifdef __linux__
constexpr char kReaderThreadName[] = "mcp-stdio-rd";
#endif

std::string excerpt(std::string_view body)
{
    if (body.size() > kMaxErrorExcerpt)
    {
        body = body.substr(0, kMaxErrorExcerpt);
    }
    return std::string(body);
}

[[noreturn]] void throwInvalid(const std::string &message)
{
    throw McpException(McpErrorCode::kInvalidArgument, message);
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

std::string stringField(const JsonValue &object, const char *key)
{
    if (object.isObject() && object.isMember(key) &&
        object[key].isString())
    {
        return object[key].asString();
    }
    return {};
}

std::string serializeRequest(const JsonValue &request)
{
    JsonValueWriteOptions options;
    options.emitUTF8 = true;
    return request.toJsonString(options);
}

std::string resolveExecutable(const std::string &command)
{
    if (command.empty())
    {
        throwInvalid("MCP server command must not be empty");
    }
    if (hasControlChar(command))
    {
        throwInvalid("MCP server command contains control characters");
    }
    if (command.find('/') != std::string::npos)
    {
        if (::access(command.c_str(), X_OK) == 0)
        {
            return command;
        }
        throw McpException(McpErrorCode::kConnection,
                           "MCP server executable was not found or is not "
                           "executable: " +
                               command);
    }
    const char *pathEnv = ::getenv("PATH");
    const std::string path = pathEnv != nullptr ? pathEnv : "";
    std::size_t start = 0;
    while (true)
    {
        std::size_t end = path.find(':', start);
        const bool last = end == std::string::npos;
        if (last)
        {
            end = path.size();
        }
        std::string dir = path.substr(start, end - start);
        if (dir.empty())
        {
            dir = ".";
        }
        const std::string candidate = dir + "/" + command;
        if (::access(candidate.c_str(), X_OK) == 0)
        {
            return candidate;
        }
        if (last)
        {
            break;
        }
        start = end + 1;
    }
    throw McpException(McpErrorCode::kConnection,
                       "MCP server executable was not found in PATH: " +
                           command);
}

std::vector<char *> buildEnvp(const McpProcessOptions &options,
                                std::vector<std::string> &entries)
{
    entries.clear();
    if (!options.replaceEnvironment)
    {
        for (char **it = environ; *it != nullptr; ++it)
        {
            entries.emplace_back(*it);
        }
    }
    for (const auto &entry : options.env)
    {
        const std::string prefix = entry.first + "=";
        bool replaced = false;
        if (!options.replaceEnvironment)
        {
            for (std::string &existing : entries)
            {
                if (existing.size() >= prefix.size() &&
                    existing.compare(0, prefix.size(), prefix) == 0)
                {
                    existing = prefix + entry.second;
                    replaced = true;
                    break;
                }
            }
        }
        if (!replaced)
        {
            entries.push_back(prefix + entry.second);
        }
    }
    std::vector<char *> envp;
    envp.reserve(entries.size() + 1);
    for (std::string &entry : entries)
    {
        envp.push_back(const_cast<char *>(entry.c_str()));
    }
    envp.push_back(nullptr);
    return envp;
}

struct McpPendingEntry
{
    McpTransport::ResponseCallback onResponse;
    McpTransport::ErrorCallback onError;
    // Steady-clock deadline; the epoch value means "no deadline".
    std::chrono::steady_clock::time_point deadline{};
};
}

struct McpProcessTransport::Impl
{
    std::string command;
    std::string resolvedCommand;
    std::vector<std::string> args;
    McpProcessOptions options;

    mutable std::mutex stateMutex;
    std::map<std::string, McpPendingEntry> pending;
    std::string protocolVersion;

    std::mutex writeMutex;
    std::mutex reapMutex;
    std::atomic<bool> running{false};
    std::atomic<bool> shutdownStarted{false};
    std::atomic<long> childPid{-1};
    int writeFd{-1};
    int readFd{-1};

    std::string lineBuf;
    std::thread readerThread;

    bool readLineInto(std::string &line)
    {
        if (readFd < 0)
        {
            return false;
        }
        char chunk[kReadChunkBytes];
        while (true)
        {
            const std::size_t newline = lineBuf.find('\n');
            if (newline != std::string::npos)
            {
                line.assign(lineBuf, 0, newline);
                lineBuf.erase(0, newline + 1);
                return true;
            }
#ifndef _WIN32
            struct pollfd pfd {};
            pfd.fd = readFd;
            pfd.events = POLLIN;
            const int pollResult = ::poll(&pfd, 1, 100);
            if (pollResult == 0)
            {
                // No data within 100 ms: give expired requests their
                // timeout instead of blocking in read() forever behind a
                // hung child process.
                reapExpiredPending();
                continue;
            }
            if (pollResult < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return false;
            }
#endif
            const ssize_t bytesRead = ::read(readFd, chunk, sizeof(chunk));
            if (bytesRead < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return false;
            }
            if (bytesRead == 0)
            {
                return false;
            }
            lineBuf.append(chunk, static_cast<std::size_t>(bytesRead));
            if (lineBuf.size() > options.maxLineBytes)
            {
                LOG_ERROR << "MCP stdio: a server line exceeds maxLineBytes ("
                          << options.maxLineBytes
                          << "); terminating the transport";
                lineBuf.clear();
                return false;
            }
        }
    }

    void failAllPending(const McpException &error)
    {
        std::map<std::string, McpPendingEntry> doomed;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            doomed.swap(pending);
        }
        for (auto &entry : doomed)
        {
            invokeTransportError(entry.second.onError, error);
        }
    }

    void reapExpiredPending()
    {
        std::map<std::string, McpPendingEntry> expired;
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            for (auto it = pending.begin(); it != pending.end();)
            {
                const auto deadline = it->second.deadline;
                if (deadline.time_since_epoch().count() != 0 &&
                    deadline <= now)
                {
                    expired.emplace(it->first, std::move(it->second));
                    it = pending.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        for (auto &entry : expired)
        {
            invokeTransportError(
                entry.second.onError,
                McpException(McpErrorCode::kTimeout,
                             "MCP stdio request timed out"));
        }
    }
};

namespace
{
void handleServerLine(const std::shared_ptr<McpProcessTransport::Impl> &impl,
                      const std::string &rawLine)
{
    std::string line = rawLine;
    if (!line.empty() && line.back() == '\r')
    {
        line.pop_back();
    }
    if (line.find_first_not_of(" \t") == std::string::npos)
    {
        return;
    }
    JsonValue value;
    std::string parseError;
    if (!JsonValue::tryParse(line, value, &parseError))
    {
        LOG_WARN << "MCP stdio: dropping unparsable line from server: "
                 << excerpt(parseError);
        return;
    }
    if (!value.isObject())
    {
        LOG_WARN << "MCP stdio: dropping non-object JSON from server";
        return;
    }
    const bool isServerMessage = value.isMember("method");
    const bool looksLikeResponse =
        !isServerMessage && (value.isMember("result") ||
                             value.isMember("error")) &&
        value.isMember("id") && !value["id"].isNull();
    if (looksLikeResponse)
    {
        const std::string key = value["id"].toJsonString();
        McpTransport::ResponseCallback callback;
        {
            std::lock_guard<std::mutex> lock(impl->stateMutex);
            const auto it = impl->pending.find(key);
            if (it != impl->pending.end())
            {
                callback = std::move(it->second.onResponse);
                impl->pending.erase(it);
            }
        }
        if (callback)
        {
            callback(value);
            return;
        }
        LOG_DEBUG << "MCP stdio: dropping a response with an unknown or "
                     "already completed id";
        return;
    }
    if (isServerMessage)
    {
        LOG_DEBUG << "MCP stdio: ignoring an unsolicited server message: "
                  << stringField(value, "method");
    }
    else
    {
        LOG_DEBUG << "MCP stdio: ignoring an unmatched server message";
    }
}

void readerMain(std::shared_ptr<McpProcessTransport::Impl> impl)
{
#ifdef __linux__
    ::prctl(PR_SET_NAME,
            reinterpret_cast<unsigned long>(kReaderThreadName),
            0,
            0,
            0);
#endif
    try
    {
        while (impl->running.load(std::memory_order_acquire))
        {
            std::string line;
            if (!impl->readLineInto(line))
            {
                break;
            }
            handleServerLine(impl, line);
        }
    }
    catch (...)
    {
        LOG_ERROR << "MCP stdio reader thread failed unexpectedly";
    }
    impl->running.store(false, std::memory_order_release);
    std::string message = "MCP server process closed the connection";
    {
        std::lock_guard<std::mutex> lock(impl->reapMutex);
        const pid_t pid = static_cast<pid_t>(impl->childPid.load());
        if (pid > 0)
        {
            int status = 0;
            if (::waitpid(pid, &status, WNOHANG) == pid)
            {
                impl->childPid.store(-1);
                if (WIFEXITED(status))
                {
                    const int code = WEXITSTATUS(status);
                    if (code == 126 || code == 127)
                    {
                        message = "MCP server process failed to start "
                                  "(exit " +
                                  std::to_string(code) + ")";
                    }
                    else
                    {
                        message = "MCP server process exited with code " +
                                  std::to_string(code);
                    }
                }
            }
        }
    }
    impl->failAllPending(McpException(McpErrorCode::kConnection, message));
}

void terminateChild(McpProcessTransport::Impl &impl)
{
    {
        std::lock_guard<std::mutex> lock(impl.reapMutex);
        const pid_t pid = static_cast<pid_t>(impl.childPid.load());
        if (pid <= 0)
        {
            return;
        }
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) == pid)
        {
            impl.childPid.store(-1);
            return;
        }
        ::kill(pid, SIGTERM);
    }
    for (int attempt = 0; attempt < 200; ++attempt)
    {
        ::usleep(10 * 1000);
        {
            std::lock_guard<std::mutex> lock(impl.reapMutex);
            const pid_t pid = static_cast<pid_t>(impl.childPid.load());
            if (pid <= 0)
            {
                return;
            }
            int status = 0;
            if (::waitpid(pid, &status, WNOHANG) == pid)
            {
                impl.childPid.store(-1);
                return;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(impl.reapMutex);
        const pid_t pid = static_cast<pid_t>(impl.childPid.load());
        if (pid > 0)
        {
            ::kill(pid, SIGKILL);
            int status = 0;
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR)
            {
            }
            impl.childPid.store(-1);
        }
    }
}
}

McpProcessTransport::McpProcessTransport(std::string command,
                                         std::vector<std::string> args,
                                         McpProcessOptions options)
    : impl_(std::make_shared<Impl>())
{
    auto impl = impl_;
    impl->command = command;
    impl->args = std::move(args);
    impl->options = std::move(options);

    if (impl->options.maxLineBytes == 0)
    {
        throwInvalid("MCP maxLineBytes must be positive");
    }
    for (const auto &entry : impl->options.env)
    {
        const std::string &key = entry.first;
        if (key.empty() || key.find('=') != std::string::npos ||
            hasControlChar(key))
        {
            throwInvalid("invalid MCP environment variable name");
        }
    }
    if (!impl->options.workingDir.empty())
    {
        struct stat info;
        if (::stat(impl->options.workingDir.c_str(), &info) != 0 ||
            !S_ISDIR(info.st_mode))
        {
            throwInvalid("MCP workingDir is not an existing directory: " +
                         impl->options.workingDir);
        }
    }
    impl->resolvedCommand = resolveExecutable(command);

    // AF_UNIX socketpairs (instead of pipes) so the parent can write
    // with MSG_NOSIGNAL: a child that exits closes its end and our
    // send() then returns EPIPE instead of raising SIGPIPE. This
    // avoids mutating the host process's SIGPIPE disposition, which
    // used to be set to SIG_IGN process-wide for the lifetime of the
    // application.
    int inPipe[2] = {-1, -1};
    int outPipe[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, inPipe) != 0)
    {
        throw McpException(McpErrorCode::kConnection,
                           std::string("socketpair() failed: ") +
                               std::strerror(errno));
    }
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, outPipe) != 0)
    {
        const int savedErrno = errno;
        ::close(inPipe[0]);
        ::close(inPipe[1]);
        throw McpException(McpErrorCode::kConnection,
                           std::string("socketpair() failed: ") +
                               std::strerror(savedErrno));
    }
    ::fcntl(inPipe[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(inPipe[1], F_SETFD, FD_CLOEXEC);
    ::fcntl(outPipe[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(outPipe[1], F_SETFD, FD_CLOEXEC);

    std::vector<std::string> argStorage;
    argStorage.reserve(impl->args.size() + 1);
    argStorage.push_back(command);
    for (const std::string &arg : impl->args)
    {
        argStorage.push_back(arg);
    }
    std::vector<char *> argv;
    argv.reserve(argStorage.size() + 1);
    for (std::string &arg : argStorage)
    {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);
    std::vector<std::string> envStorage;
    std::vector<char *> envp = buildEnvp(impl->options, envStorage);

    const pid_t pid = ::fork();
    if (pid < 0)
    {
        const int savedErrno = errno;
        ::close(inPipe[0]);
        ::close(inPipe[1]);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        throw McpException(McpErrorCode::kConnection,
                           std::string("fork() failed: ") +
                               std::strerror(savedErrno));
    }
    if (pid == 0)
    {
        // The parent no longer changes SIGPIPE process-wide, but the
        // host application may itself ignore SIGPIPE; ignored signals
        // persist across execve(), so normalize the child's own
        // disposition here (child-local, not a host mutation).
        ::signal(SIGPIPE, SIG_DFL);
        (void)::setsid();
        if (!impl->options.workingDir.empty() &&
            ::chdir(impl->options.workingDir.c_str()) != 0)
        {
            ::_exit(126);
        }
        if (::dup2(inPipe[0], STDIN_FILENO) < 0 ||
            ::dup2(outPipe[1], STDOUT_FILENO) < 0)
        {
            ::_exit(126);
        }
        ::close(inPipe[0]);
        ::close(inPipe[1]);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        ::execve(impl->resolvedCommand.c_str(), argv.data(), envp.data());
        ::_exit(127);
    }
    ::close(inPipe[0]);
    ::close(outPipe[1]);
    impl->writeFd = inPipe[1];
    impl->readFd = outPipe[0];
    impl->childPid.store(static_cast<long>(pid));

    impl->running.store(true);
    try
    {
        impl->readerThread = std::thread(readerMain, impl);
    }
    catch (...)
    {
        impl->running.store(false);
        ::close(impl->writeFd);
        impl->writeFd = -1;
        ::close(impl->readFd);
        impl->readFd = -1;
        terminateChild(*impl);
        throw McpException(McpErrorCode::kInternalError,
                           "failed to start the MCP stdio reader thread");
    }
}

McpProcessTransport::~McpProcessTransport()
{
    shutdown();
}

std::shared_ptr<McpProcessTransport> McpProcessTransport::newProcessTransport(
    const std::string &command,
    const std::vector<std::string> &args,
    const McpProcessOptions &options)
{
    return std::shared_ptr<McpProcessTransport>(
        new McpProcessTransport(command, args, options));
}

void McpProcessTransport::shutdown()
{
    auto impl = impl_;
    bool expected = false;
    if (!impl->shutdownStarted.compare_exchange_strong(expected, true))
    {
        return;
    }
    impl->running.store(false);
    {
        std::lock_guard<std::mutex> lock(impl->writeMutex);
        if (impl->writeFd >= 0)
        {
            ::close(impl->writeFd);
            impl->writeFd = -1;
        }
    }
    terminateChild(*impl);
    if (impl->readerThread.joinable())
    {
        impl->readerThread.join();
    }
    if (impl->readFd >= 0)
    {
        ::close(impl->readFd);
        impl->readFd = -1;
    }
    impl->failAllPending(McpException(
        McpErrorCode::kConnection,
        "MCP stdio transport has been shut down"));
}

void McpProcessTransport::send(const JsonValue &request,
                               ResponseCallback &&responseCallback,
                               ErrorCallback &&errorCallback)
{
    auto impl = impl_;
    if (!request.isObject())
    {
        invokeTransportError(
            errorCallback,
            McpException(McpErrorCode::kInvalidArgument,
                         "MCP request must be a JSON object"));
        return;
    }
    if (!impl->running.load(std::memory_order_acquire))
    {
        invokeTransportError(
            errorCallback,
            McpException(McpErrorCode::kConnection,
                         "MCP server process is not running"));
        return;
    }
    impl->reapExpiredPending();
    const std::string line = serializeRequest(request);
    if (line.empty() || line.find('\n') != std::string::npos)
    {
        invokeTransportError(
            errorCallback,
            McpException(McpErrorCode::kInternalError,
                         "serialized MCP request is not a single line"));
        return;
    }
    const bool hasId = request.isMember("id") && !request["id"].isNull();
    std::string idKey;
    bool duplicateId = false;
    if (hasId)
    {
        idKey = request["id"].toJsonString();
        const auto deadline =
            impl->options.requestTimeoutSeconds > 0
                ? std::chrono::steady_clock::now() +
                      std::chrono::milliseconds(
                          static_cast<long long>(
                              impl->options.requestTimeoutSeconds * 1000.0))
                : std::chrono::steady_clock::time_point{};
        std::lock_guard<std::mutex> lock(impl->stateMutex);
        if (impl->pending.find(idKey) != impl->pending.end())
        {
            duplicateId = true;
        }
        else
        {
            impl->pending.emplace(
                idKey,
                McpPendingEntry{std::move(responseCallback),
                                std::move(errorCallback),
                                deadline});
        }
    }
    if (duplicateId)
    {
        invokeTransportError(
            errorCallback,
            McpException(McpErrorCode::kInternalError,
                         "duplicate in-flight MCP request id"));
        return;
    }
    if (!writeLine(line))
    {
        if (hasId)
        {
            McpTransport::ErrorCallback onError;
            {
                std::lock_guard<std::mutex> lock(impl->stateMutex);
                const auto it = impl->pending.find(idKey);
                if (it != impl->pending.end())
                {
                    onError = std::move(it->second.onError);
                    impl->pending.erase(it);
                }
            }
            invokeTransportError(
                onError,
                McpException(
                    McpErrorCode::kConnection,
                    "failed to write to the MCP server process (stdin closed "
                    "or broken pipe)"));
        }
        else
        {
            invokeTransportError(
                errorCallback,
                McpException(
                    McpErrorCode::kConnection,
                    "failed to write to the MCP server process (stdin closed "
                    "or broken pipe)"));
        }
        return;
    }
    if (!hasId)
    {
        invokeTransportResponse(std::move(responseCallback), JsonValue());
    }
}

void McpProcessTransport::setProtocolVersion(const std::string &version)
{
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->protocolVersion = version;
}

bool McpProcessTransport::writeLine(const std::string &line)
{
    auto impl = impl_;
    std::lock_guard<std::mutex> lock(impl->writeMutex);
    if (!impl->running.load(std::memory_order_acquire) || impl->writeFd < 0)
    {
        return false;
    }
    std::string out;
    out.reserve(line.size() + 1);
    out += line;
    out += '\n';
    const char *data = out.data();
    std::size_t remaining = out.size();
    while (remaining > 0)
    {
        // MSG_NOSIGNAL: writeFd is an AF_UNIX socketpair (see the
        // constructor); a dead child yields EPIPE here instead of a
        // SIGPIPE, so the host's signal disposition is never touched.
        const ssize_t written =
            ::send(impl->writeFd, data, remaining, MSG_NOSIGNAL);
        if (written < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        data += static_cast<std::size_t>(written);
        remaining -= static_cast<std::size_t>(written);
    }
    return true;
}

bool McpProcessTransport::readLine(std::string &line)
{
    return impl_->readLineInto(line);
}

bool McpProcessTransport::isRunning() const noexcept
{
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

long McpProcessTransport::childPid() const noexcept
{
    return impl_ ? impl_->childPid.load() : -1;
}

std::string McpProcessTransport::protocolVersion() const
{
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    return impl_->protocolVersion;
}

#else

McpProcessTransport::McpProcessTransport(std::string command,
                                         std::vector<std::string> args,
                                         McpProcessOptions options)
    : impl_()
{
    (void)command;
    (void)args;
    (void)options;
    throw McpException(
        McpErrorCode::kInternalError,
        "MCP process transport requires a POSIX fork/exec environment");
}

McpProcessTransport::~McpProcessTransport() = default;

std::shared_ptr<McpProcessTransport> McpProcessTransport::newProcessTransport(
    const std::string &command,
    const std::vector<std::string> &args,
    const McpProcessOptions &options)
{
    return std::shared_ptr<McpProcessTransport>(
        new McpProcessTransport(command, args, options));
}

void McpProcessTransport::send(const JsonValue &request,
                               ResponseCallback &&,
                               ErrorCallback &&errorCallback)
{
    (void)request;
    invokeTransportError(
        errorCallback,
        McpException(
            McpErrorCode::kInternalError,
            "MCP process transport requires a POSIX fork/exec environment"));
}

void McpProcessTransport::setProtocolVersion(const std::string &version)
{
    (void)version;
}

bool McpProcessTransport::writeLine(const std::string &line)
{
    (void)line;
    return false;
}

bool McpProcessTransport::readLine(std::string &line)
{
    (void)line;
    return false;
}

void McpProcessTransport::shutdown()
{
}

bool McpProcessTransport::isRunning() const noexcept
{
    return false;
}

long McpProcessTransport::childPid() const noexcept
{
    return -1;
}

std::string McpProcessTransport::protocolVersion() const
{
    return {};
}

#endif
}
}