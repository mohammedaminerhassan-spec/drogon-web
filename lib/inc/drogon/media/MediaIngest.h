#pragma once
#include <drogon/exports.h>
#include <drogon/media/LiveStreamEngine.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace drogon
{
namespace media
{
class FrameSink
{
  public:
    virtual ~FrameSink() = default;
    virtual bool onFrame(const IngestFrame &frame) = 0;
};

class EngineFrameSink : public FrameSink
{
  public:
    EngineFrameSink(std::shared_ptr<LiveStreamEngine> engine,
                    std::string channel)
        : engine_(std::move(engine)), channel_(std::move(channel))
    {
    }
    bool onFrame(const IngestFrame &frame) override
    {
        if (!engine_)
            return false;
        return engine_->publishFrameTo(channel_, frame);
    }
    const std::string &channel() const
    {
        return channel_;
    }

  private:
    std::shared_ptr<LiveStreamEngine> engine_;
    std::string channel_;
};

class IngestSource
{
  public:
    virtual ~IngestSource() = default;
    virtual bool pushFrame(const IngestFrame &frame) = 0;
    virtual std::string name() const = 0;
    virtual void stop()
    {
        running_.store(false, std::memory_order_release);
    }
    bool running() const
    {
        return running_.load(std::memory_order_acquire);
    }

  protected:
    std::atomic<bool> running_{true};
};

class InProcessIngestSource : public IngestSource
{
  public:
    explicit InProcessIngestSource(std::shared_ptr<FrameSink> sink)
        : sink_(std::move(sink))
    {
    }
    bool pushFrame(const IngestFrame &frame) override
    {
        if (!running() || !sink_)
            return false;
        return sink_->onFrame(frame);
    }
    std::string name() const override
    {
        return "in-process";
    }

  private:
    std::shared_ptr<FrameSink> sink_;
};

struct TsPacketStats
{
    uint64_t datagrams{0};
    uint64_t packets{0};
    uint64_t payloadPackets{0};
    uint64_t droppedBytes{0};
    uint64_t emittedFrames{0};
};
class TsOverUdpSource : public IngestSource
{
  public:
    explicit TsOverUdpSource(std::shared_ptr<FrameSink> sink)
        : sink_(std::move(sink))
    {
    }
    bool feedDatagram(std::string_view data, uint64_t ptsUs);
    bool pushFrame(const IngestFrame &frame) override
    {
        if (!frame.payload)
            return false;
        return feedDatagram(std::string_view{*frame.payload},
                            frame.ptsUs);
    }
    std::string name() const override
    {
        return "udp-ts";
    }
    void setIgnoreNullPackets(bool ignore)
    {
        ignoreNullPackets_ = ignore;
    }
    bool ignoreNullPackets() const
    {
        return ignoreNullPackets_;
    }
    TsPacketStats stats() const;

  private:
    std::shared_ptr<FrameSink> sink_;
    bool ignoreNullPackets_{true};
    std::atomic<uint64_t> datagrams_{0};
    std::atomic<uint64_t> packets_{0};
    std::atomic<uint64_t> payloadPackets_{0};
    std::atomic<uint64_t> droppedBytes_{0};
    std::atomic<uint64_t> emittedFrames_{0};
};
class IPacketizer
{
  public:
    virtual ~IPacketizer() = default;
    virtual bool packetize(const IngestFrame &frame,
                           std::string &outDatagram) = 0;
    virtual std::string name() const = 0;
};
class PassthroughPacketizer : public IPacketizer
{
  public:
    bool packetize(const IngestFrame &frame,
                   std::string &outDatagram) override
    {
        if (!frame.payload)
            return false;
        outDatagram = *frame.payload;
        return true;
    }
    std::string name() const override
    {
        return "passthrough";
    }
};
class UnavailablePacketizer : public IPacketizer
{
  public:
    UnavailablePacketizer(std::string protocol, std::string reason)
        : protocol_(std::move(protocol)), reason_(std::move(reason))
    {
    }
    bool packetize(const IngestFrame &, std::string &) override
    {
        return false;
    }
    std::string name() const override
    {
        return protocol_;
    }
    const std::string &reason() const
    {
        return reason_;
    }

  private:
    std::string protocol_;
    std::string reason_;
};

struct AdapterDescriptor
{
    std::string protocol;
    bool stackLinked{false};
    std::string missing;
    std::string requiredWork;
};

DROGON_EXPORT AdapterDescriptor srtAdapterDescriptor();
DROGON_EXPORT AdapterDescriptor rtmpAdapterDescriptor();
DROGON_EXPORT AdapterDescriptor webrtcAdapterDescriptor();
DROGON_EXPORT std::shared_ptr<IPacketizer> makePacketizer(
    const std::string &protocol);
inline bool srtAdapterAvailable()
{
#if defined(DROGON_ENABLE_SRT) && DROGON_ENABLE_SRT
    return true;
#else
    return false;
#endif
}

namespace transcode
{
struct Input
{
    std::string url;
    std::string format;
    std::string hwaccel;
    std::vector<std::string> extraArgs;
};

struct Output
{
    std::string url;
    std::string format;
    std::string videoCodec;
    std::string audioCodec;
    std::string videoBitrate;
    std::string audioBitrate;
    std::vector<std::pair<std::string, std::string>> extraOptions;
    std::vector<std::string> extraArgs;
};

struct CommandOptions
{
    std::string program{"ffmpeg"};
    std::vector<Input> inputs;
    std::vector<Output> outputs;
    bool overwrite{true};
    std::vector<std::string> globalArgs;
};

struct CommandValidation
{
    bool ok{false};
    std::vector<std::string> errors;
};

DROGON_EXPORT CommandValidation validateCommand(
    const CommandOptions &options);
DROGON_EXPORT std::vector<std::string> buildArgv(
    const CommandOptions &options);
inline bool ffmpegLibraryHeadersCompiled()
{
#if defined(DROGON_ENABLE_FFMPEG) && DROGON_ENABLE_FFMPEG
    return true;
#else
    return false;
#endif
}

struct ProcessResult
{
    bool started{false};
    int exitCode{-1};
    bool signaled{false};
    int termSignal{0};
    bool stdoutTruncated{false};
    bool stderrTruncated{false};
    bool timedOut{false};
    std::string stdOut;
    std::string stdErr;
    std::string error;
};

/// Runs a child process to completion and captures its output.
///
/// THREADING: run() is synchronous and BLOCKING — it polls the child
/// until exit or the timeout (PosixSpawnProcessRunner defaults to
/// kDefaultTimeoutSeconds = 3600). Never call it from an event-loop
/// thread or any latency-sensitive context; dispatch it to a worker
/// pool / thread instead.
class IProcessRunner
{
  public:
    virtual ~IProcessRunner() = default;
    virtual ProcessResult run(const std::vector<std::string> &argv,
                              const std::string &stdinData,
                              std::size_t maxCaptureBytes =
                                  1ull << 20) = 0;
};

/// posix_spawn-based runner. See IProcessRunner for the blocking
/// threading contract. Set a smaller timeout via the constructor or
/// setTimeoutSeconds() for interactive workloads; the timeout is
/// enforced with SIGKILL and the child is always reaped.
class PosixSpawnProcessRunner : public IProcessRunner
{
  public:
    static constexpr double kDefaultTimeoutSeconds = 3600.0;

    explicit PosixSpawnProcessRunner(
        double timeoutSeconds = kDefaultTimeoutSeconds)
        : timeoutSeconds_(timeoutSeconds)
    {
    }

    void setTimeoutSeconds(double timeoutSeconds)
    {
        timeoutSeconds_ = timeoutSeconds;
    }
    double timeoutSeconds() const
    {
        return timeoutSeconds_;
    }

    ProcessResult run(const std::vector<std::string> &argv,
                      const std::string &stdinData,
                      std::size_t maxCaptureBytes) override;

  private:
    double timeoutSeconds_;
};
DROGON_EXPORT std::shared_ptr<IProcessRunner> makeProcessRunner();

}

}
}
