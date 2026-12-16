#include <drogon/media/MediaIngest.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>

#if defined(__linux__)
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace drogon
{
namespace media
{

bool TsOverUdpSource::feedDatagram(std::string_view data, uint64_t ptsUs)
{
    if (!running() || !sink_ || data.empty())
        return false;
    datagrams_.fetch_add(1, std::memory_order_relaxed);

    std::size_t packetSize = 0;
    std::size_t packetPrefix = 0;
    if (data.size() >= 188 &&
        static_cast<unsigned char>(data[0]) == 0x47 &&
        (data.size() % 188 == 0 ||
         (data.size() > 188 &&
          static_cast<unsigned char>(data[188]) == 0x47)))
    {
        packetSize = 188;
    }
    else if (data.size() >= 192 &&
             static_cast<unsigned char>(data[0]) == 0x47 &&
             static_cast<unsigned char>(data[4]) == 0x47 &&
             data.size() % 192 == 0)
    {
        packetSize = 192;
        packetPrefix = 4;
    }
    else
    {
        droppedBytes_.fetch_add(data.size(), std::memory_order_relaxed);
        return false;
    }

    std::string payload;
    payload.reserve(data.size());
    const std::size_t count = data.size() / packetSize;
    for (std::size_t i = 0; i < count; ++i)
    {
        const std::size_t base = i * packetSize + packetPrefix;
        packets_.fetch_add(1, std::memory_order_relaxed);
        if (static_cast<unsigned char>(data[base]) != 0x47)
        {
            droppedBytes_.fetch_add(packetSize - packetPrefix,
                                    std::memory_order_relaxed);
            continue;
        }
        const unsigned pid =
            (static_cast<unsigned>(
                 static_cast<unsigned char>(data[base + 1]) &
                 0x1F)
             << 8) |
            static_cast<unsigned>(static_cast<unsigned char>(data[base + 2]));
        const unsigned adaptationControl =
            (static_cast<unsigned>(static_cast<unsigned char>(data[base + 3])) >>
             4) &
            0x3u;
        if (adaptationControl == 0)
            continue;
        if (pid == 0x1FFF && ignoreNullPackets_)
            continue;
        if (adaptationControl == 3)
        {
            const std::size_t adaptationLength =
                static_cast<unsigned char>(data[base + 4]);
            if (base + 5 + adaptationLength >
                base + packetSize - packetPrefix)
            {
                droppedBytes_.fetch_add(packetSize - packetPrefix,
                                        std::memory_order_relaxed);
                continue;
            }
        }
        payload.append(data.data() + base, packetSize - packetPrefix);
        payloadPackets_.fetch_add(1, std::memory_order_relaxed);
    }
    if (payload.empty())
        return false;

    IngestFrame frame;
    frame.ptsUs = ptsUs;
    frame.hasDts = false;
    frame.durationUs = 0;
    frame.keyFrame = false;
    frame.payload =
        std::make_shared<const std::string>(std::move(payload));
    frame.sourceId = "udp-ts";
    if (!sink_->onFrame(frame))
        return false;
    emittedFrames_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

TsPacketStats TsOverUdpSource::stats() const
{
    TsPacketStats stats;
    stats.datagrams = datagrams_.load(std::memory_order_relaxed);
    stats.packets = packets_.load(std::memory_order_relaxed);
    stats.payloadPackets = payloadPackets_.load(std::memory_order_relaxed);
    stats.droppedBytes = droppedBytes_.load(std::memory_order_relaxed);
    stats.emittedFrames = emittedFrames_.load(std::memory_order_relaxed);
    return stats;
}

AdapterDescriptor srtAdapterDescriptor()
{
    AdapterDescriptor descriptor;
    descriptor.protocol = "srt";
    descriptor.stackLinked = srtAdapterAvailable();
    if (descriptor.stackLinked)
    {
        descriptor.missing =
            "libsrt headers and library were compiled in, but no "
            "SRT receiver adapter is implemented in this tree";
    }
    else
    {
        descriptor.missing =
            "libsrt headers (srt.h) and library are not compiled "
            "in; build with DROGON_USE_SRT on a host that "
            "provides them";
    }
    descriptor.requiredWork =
        "implement an SRT receiver against the libsrt C API that "
        "validates datagrams and forwards MPEG-TS payloads to "
        "TsOverUdpSource, with socket ownership on the caller "
        "event loop";
    return descriptor;
}

AdapterDescriptor rtmpAdapterDescriptor()
{
    AdapterDescriptor descriptor;
    descriptor.protocol = "rtmp";
    descriptor.stackLinked = false;
    descriptor.missing =
        "no RTMP stack exists in this repository and no CMake "
        "option locates one";
    descriptor.requiredWork =
        "implement an RTMP server handshake and FLV tag parser "
        "that emits IngestFrame values; this is a stream protocol "
        "over TCP, so the datagram packetizer contract does not "
        "apply directly";
    return descriptor;
}

AdapterDescriptor webrtcAdapterDescriptor()
{
    AdapterDescriptor descriptor;
    descriptor.protocol = "webrtc";
    descriptor.stackLinked = false;
    descriptor.missing =
        "no WebRTC stack exists in this repository";
    descriptor.requiredWork =
        "add a WebRTC media path (ICE, DTLS-SRTP, RTP depacketizer) "
        "behind the same FrameSink contract; out of scope for the "
        "datagram packetizer";
    return descriptor;
}

std::shared_ptr<IPacketizer> makePacketizer(const std::string &protocol)
{
    if (protocol == "passthrough" || protocol == "udp-ts")
        return std::make_shared<PassthroughPacketizer>();
    if (protocol == "srt")
    {
        auto descriptor = srtAdapterDescriptor();
        return std::make_shared<UnavailablePacketizer>(
            protocol, descriptor.missing);
    }
    if (protocol == "rtmp")
    {
        auto descriptor = rtmpAdapterDescriptor();
        return std::make_shared<UnavailablePacketizer>(
            protocol, descriptor.missing);
    }
    if (protocol == "webrtc")
    {
        auto descriptor = webrtcAdapterDescriptor();
        return std::make_shared<UnavailablePacketizer>(
            protocol, descriptor.missing);
    }
    return std::make_shared<UnavailablePacketizer>(
        protocol, "unknown media packetizer protocol: " + protocol);
}

namespace transcode
{

namespace
{

bool containsBadByte(const std::string &value)
{
    return value.find_first_of("\n\r") != std::string::npos ||
           value.find('\0') != std::string::npos;
}

bool isSingleToken(const std::string &value)
{
    if (value.empty() || containsBadByte(value))
        return false;
    return value.find_first_of(" \t") == std::string::npos;
}

void validateTokenField(const std::string &value,
                        const char *field,
                        const std::string &owner,
                        std::vector<std::string> &errors)
{
    if (!value.empty() && !isSingleToken(value))
        errors.push_back(owner + " field " + field +
                         " must be one token without whitespace");
}

void validateUrl(const std::string &url,
                 const std::string &owner,
                 std::vector<std::string> &errors)
{
    if (url.empty())
    {
        errors.push_back(owner + " url must not be empty");
        return;
    }
    if (url.front() == '-')
        errors.push_back(owner + " url must not start with a dash");
    if (containsBadByte(url))
        errors.push_back(owner + " url must not contain newline or NUL");
}

void validateArgs(const std::vector<std::string> &args,
                  const std::string &owner,
                  std::vector<std::string> &errors)
{
    for (const auto &arg : args)
    {
        if (containsBadByte(arg))
        {
            errors.push_back(owner + " argument contains newline or NUL");
            return;
        }
    }
}

std::string errnoText(int errorNumber)
{
    return std::strerror(errorNumber);
}

}

CommandValidation validateCommand(const CommandOptions &options)
{
    CommandValidation validation;
    auto &errors = validation.errors;
    if (options.program.empty())
        errors.push_back("program must not be empty");
    else if (containsBadByte(options.program))
        errors.push_back("program must not contain newline or NUL");
    if (options.inputs.empty())
        errors.push_back("at least one input is required");
    if (options.outputs.empty())
        errors.push_back("at least one output is required");
    validateArgs(options.globalArgs, "global", errors);

    for (std::size_t i = 0; i < options.inputs.size(); ++i)
    {
        const std::string owner = "input " + std::to_string(i);
        validateUrl(options.inputs[i].url, owner, errors);
        validateTokenField(options.inputs[i].format, "format", owner, errors);
        validateTokenField(options.inputs[i].hwaccel, "hwaccel", owner, errors);
        validateArgs(options.inputs[i].extraArgs, owner, errors);
    }
    for (std::size_t i = 0; i < options.outputs.size(); ++i)
    {
        const Output &output = options.outputs[i];
        const std::string owner = "output " + std::to_string(i);
        validateUrl(output.url, owner, errors);
        validateTokenField(output.format, "format", owner, errors);
        validateTokenField(output.videoCodec, "videoCodec", owner, errors);
        validateTokenField(output.audioCodec, "audioCodec", owner, errors);
        validateTokenField(output.videoBitrate, "videoBitrate", owner, errors);
        validateTokenField(output.audioBitrate, "audioBitrate", owner, errors);
        for (const auto &option : output.extraOptions)
        {
            if (option.first.empty() || containsBadByte(option.first) ||
                containsBadByte(option.second))
            {
                errors.push_back(owner +
                                 " extra option contains bad bytes");
                break;
            }
        }
        validateArgs(output.extraArgs, owner, errors);
    }
    validation.ok = errors.empty();
    return validation;
}

std::vector<std::string> buildArgv(const CommandOptions &options)
{
    if (!validateCommand(options).ok)
        return {};
    std::vector<std::string> argv;
    argv.push_back(options.program);
    for (const auto &arg : options.globalArgs)
        argv.push_back(arg);
    argv.push_back(options.overwrite ? "-y" : "-n");
    for (const auto &input : options.inputs)
    {
        if (!input.hwaccel.empty())
        {
            argv.push_back("-hwaccel");
            argv.push_back(input.hwaccel);
        }
        if (!input.format.empty())
        {
            argv.push_back("-f");
            argv.push_back(input.format);
        }
        for (const auto &arg : input.extraArgs)
            argv.push_back(arg);
        argv.push_back("-i");
        argv.push_back(input.url);
    }
    for (const auto &output : options.outputs)
    {
        if (!output.videoCodec.empty())
        {
            argv.push_back("-c:v");
            argv.push_back(output.videoCodec);
        }
        if (!output.audioCodec.empty())
        {
            argv.push_back("-c:a");
            argv.push_back(output.audioCodec);
        }
        if (!output.videoBitrate.empty())
        {
            argv.push_back("-b:v");
            argv.push_back(output.videoBitrate);
        }
        if (!output.audioBitrate.empty())
        {
            argv.push_back("-b:a");
            argv.push_back(output.audioBitrate);
        }
        for (const auto &option : output.extraOptions)
        {
            if (!option.first.empty() && option.first.front() == '-')
                argv.push_back(option.first);
            else
                argv.push_back("-" + option.first);
            argv.push_back(option.second);
        }
        if (!output.format.empty())
        {
            argv.push_back("-f");
            argv.push_back(output.format);
        }
        for (const auto &arg : output.extraArgs)
            argv.push_back(arg);
        argv.push_back(output.url);
    }
    return argv;
}

#if defined(__linux__)
ProcessResult PosixSpawnProcessRunner::run(
    const std::vector<std::string> &argv,
    const std::string &stdinData,
    std::size_t maxCaptureBytes)
{
    ProcessResult result;
    if (argv.empty() || argv.front().empty())
    {
        result.error = "argv must not be empty";
        return result;
    }

    int stdinPipe[2]{-1, -1};
    int stdoutPipe[2]{-1, -1};
    int stderrPipe[2]{-1, -1};
    if (::pipe2(stdinPipe, O_CLOEXEC) != 0 ||
        ::pipe2(stdoutPipe, O_CLOEXEC) != 0 ||
        ::pipe2(stderrPipe, O_CLOEXEC) != 0)
    {
        result.error = std::string{"pipe2 failed: "} + errnoText(errno);
        for (int fd : {stdinPipe[0], stdinPipe[1], stdoutPipe[0],
                       stdoutPipe[1], stderrPipe[0], stderrPipe[1]})
        {
            if (fd >= 0)
                ::close(fd);
        }
        return result;
    }

    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) != 0)
    {
        result.error = "posix_spawn_file_actions_init failed";
        for (int fd : {stdinPipe[0], stdinPipe[1], stdoutPipe[0],
                       stdoutPipe[1], stderrPipe[0], stderrPipe[1]})
            ::close(fd);
        return result;
    }
    ::posix_spawn_file_actions_adddup2(&actions, stdinPipe[0], STDIN_FILENO);
    ::posix_spawn_file_actions_adddup2(&actions, stdoutPipe[1], STDOUT_FILENO);
    ::posix_spawn_file_actions_adddup2(&actions, stderrPipe[1], STDERR_FILENO);
    ::posix_spawn_file_actions_addclose(&actions, stdinPipe[0]);
    ::posix_spawn_file_actions_addclose(&actions, stdinPipe[1]);
    ::posix_spawn_file_actions_addclose(&actions, stdoutPipe[0]);
    ::posix_spawn_file_actions_addclose(&actions, stdoutPipe[1]);
    ::posix_spawn_file_actions_addclose(&actions, stderrPipe[0]);
    ::posix_spawn_file_actions_addclose(&actions, stderrPipe[1]);

    std::vector<char *> childArgv;
    childArgv.reserve(argv.size() + 1);
    for (const auto &arg : argv)
        childArgv.push_back(const_cast<char *>(arg.c_str()));
    childArgv.push_back(nullptr);

    pid_t pid = -1;
    const int spawnError = ::posix_spawnp(&pid,
                                          argv.front().c_str(),
                                          &actions,
                                          nullptr,
                                          childArgv.data(),
                                          environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(stdinPipe[0]);
    ::close(stdoutPipe[1]);
    ::close(stderrPipe[1]);
    if (spawnError != 0)
    {
        ::close(stdinPipe[1]);
        ::close(stdoutPipe[0]);
        ::close(stderrPipe[0]);
        result.error = std::string{"posix_spawnp failed: "} +
                       errnoText(spawnError);
        return result;
    }
    result.started = true;

    const int flags = ::fcntl(stdinPipe[1], F_GETFL, 0);
    if (flags >= 0)
        ::fcntl(stdinPipe[1], F_SETFL, flags | O_NONBLOCK);

    bool stdinOpen = !stdinData.empty();
    bool stdoutOpen = true;
    bool stderrOpen = true;
    if (!stdinOpen)
        ::close(stdinPipe[1]);
    std::size_t stdinOffset = 0;

    const bool hasTimeout =
        std::isfinite(timeoutSeconds_) && timeoutSeconds_ > 0.0;
    const auto deadline =
        hasTimeout
            ? std::chrono::steady_clock::now() +
                  std::chrono::duration_cast<
                      std::chrono::steady_clock::duration>(
                      std::chrono::duration<double>(timeoutSeconds_))
            : std::chrono::steady_clock::time_point::max();
    bool timedOut = false;

    char buffer[8192];
    while (stdinOpen || stdoutOpen || stderrOpen)
    {
        if (hasTimeout && std::chrono::steady_clock::now() >= deadline)
        {
            timedOut = true;
            break;
        }
        struct pollfd fds[3];
        nfds_t count = 0;
        int stdinIndex = -1;
        int stdoutIndex = -1;
        int stderrIndex = -1;
        if (stdinOpen)
        {
            stdinIndex = static_cast<int>(count);
            fds[count].fd = stdinPipe[1];
            fds[count].events = POLLOUT;
            fds[count].revents = 0;
            ++count;
        }
        if (stdoutOpen)
        {
            stdoutIndex = static_cast<int>(count);
            fds[count].fd = stdoutPipe[0];
            fds[count].events = POLLIN;
            fds[count].revents = 0;
            ++count;
        }
        if (stderrOpen)
        {
            stderrIndex = static_cast<int>(count);
            fds[count].fd = stderrPipe[0];
            fds[count].events = POLLIN;
            fds[count].revents = 0;
            ++count;
        }
        int ready = ::poll(fds, count, 100);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
        {
            result.error = std::string{"poll failed: "} + errnoText(errno);
            break;
        }
        if (ready == 0)
            continue;

        if (stdinIndex >= 0 && stdinOpen &&
            (fds[stdinIndex].revents & (POLLOUT | POLLERR | POLLHUP)))
        {
            if (fds[stdinIndex].revents & (POLLERR | POLLHUP))
            {
                ::close(stdinPipe[1]);
                stdinOpen = false;
            }
            else
            {
                const ssize_t written =
                    ::write(stdinPipe[1],
                            stdinData.data() + stdinOffset,
                            stdinData.size() - stdinOffset);
                if (written > 0)
                {
                    stdinOffset += static_cast<std::size_t>(written);
                    if (stdinOffset >= stdinData.size())
                    {
                        ::close(stdinPipe[1]);
                        stdinOpen = false;
                    }
                }
                else if (written < 0 && errno != EAGAIN && errno != EINTR)
                {
                    ::close(stdinPipe[1]);
                    stdinOpen = false;
                }
            }
        }
        auto drain = [&](int fd, std::string &sink, bool &truncated) {
            const ssize_t amount = ::read(fd, buffer, sizeof(buffer));
            if (amount > 0)
            {
                const std::size_t available =
                    static_cast<std::size_t>(amount);
                if (sink.size() < maxCaptureBytes)
                {
                    const std::size_t room = maxCaptureBytes - sink.size();
                    const std::size_t take =
                        (std::min)(room, available);
                    sink.append(buffer, take);
                    if (take < available)
                        truncated = true;
                }
                else
                {
                    truncated = true;
                }
            }
            else if (amount == 0)
            {
                ::close(fd);
                return false;
            }
            else if (errno != EAGAIN && errno != EINTR)
            {
                ::close(fd);
                return false;
            }
            return true;
        };
        if (stdoutIndex >= 0 && stdoutOpen &&
            (fds[stdoutIndex].revents & (POLLIN | POLLHUP | POLLERR)))
        {
            stdoutOpen = drain(stdoutPipe[0],
                               result.stdOut,
                               result.stdoutTruncated);
        }
        if (stderrIndex >= 0 && stderrOpen &&
            (fds[stderrIndex].revents & (POLLIN | POLLHUP | POLLERR)))
        {
            stderrOpen = drain(stderrPipe[0],
                               result.stdErr,
                               result.stderrTruncated);
        }
    }
    if (stdinOpen)
        ::close(stdinPipe[1]);
    if (stdoutOpen)
        ::close(stdoutPipe[0]);
    if (stderrOpen)
        ::close(stderrPipe[0]);

    if (timedOut)
    {
        ::kill(pid, SIGKILL);
        result.timedOut = true;
        result.error = "process exceeded timeout of " +
                       std::to_string(timeoutSeconds_) +
                       "s and was killed (SIGKILL)";
    }

    int status = 0;
    pid_t waited;
    do
    {
        waited = ::waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0)
    {
        if (result.error.empty())
            result.error =
                std::string{"waitpid failed: "} + errnoText(errno);
        return result;
    }
    if (WIFEXITED(status))
        result.exitCode = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
    {
        result.signaled = true;
        result.termSignal = WTERMSIG(status);
    }
    return result;
}
#else
ProcessResult PosixSpawnProcessRunner::run(
    const std::vector<std::string> &argv,
    const std::string &stdinData,
    std::size_t maxCaptureBytes)
{
    (void)argv;
    (void)stdinData;
    (void)maxCaptureBytes;
    ProcessResult result;
    result.error =
        "posix_spawn process runner requires Linux; this platform "
        "build has no process runner";
    return result;
}
#endif

std::shared_ptr<IProcessRunner> makeProcessRunner()
{
    return std::make_shared<PosixSpawnProcessRunner>();
}

}

}
}
