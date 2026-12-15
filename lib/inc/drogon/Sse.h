#pragma once

#include <drogon/exports.h>
#include <drogon/HttpResponse.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
struct DROGON_EXPORT SseEvent
{
    std::string event;
    std::string id;
    std::string data;
    std::optional<int64_t> retryMs;
};
struct SseEventView
{
    std::string_view event;
    std::string_view id;
    std::string_view data;
    std::optional<int64_t> retryMs;
};
class DROGON_EXPORT SseParser
{
  public:
    SseParser() = default;

    void feed(std::string_view chunk, std::vector<SseEventView> &eventsOut);
    void feed(std::string_view chunk,
              const std::function<void(const SseEventView &)> &callback);

    void reset();

    // Resource caps for untrusted streams. A line longer than
    // maxLineBytes is discarded up to its line ending. An event whose
    // accumulated data would exceed maxEventBytes is dropped whole
    // (fields are ignored until the blank line that ends it) and is
    // never dispatched. A value of 0 disables the corresponding cap.
    void setMaxLineBytes(std::size_t bytes)
    {
        maxLineBytes_ = bytes;
    }
    std::size_t maxLineBytes() const
    {
        return maxLineBytes_;
    }
    void setMaxEventBytes(std::size_t bytes)
    {
        maxEventBytes_ = bytes;
    }
    std::size_t maxEventBytes() const
    {
        return maxEventBytes_;
    }
    bool discarding() const
    {
        return discardingLine_ || discardingEvent_;
    }

    const std::string &lastEventId() const
    {
        return lastEventId_;
    }
    std::optional<std::string> lastEventIdHeaderValue() const
    {
        if (lastEventId_.empty())
            return std::nullopt;
        return lastEventId_;
    }
    void setLastEventId(std::string_view id);
    std::optional<std::chrono::milliseconds> reconnectionDelay() const
    {
        return lastRetry_;
    }

  private:
    void feedInternal(
        std::string_view chunk,
        const std::function<void(const SseEventView &)> &onEvent);
    void processLine(
        std::string_view line,
        const std::function<void(const SseEventView &)> &onEvent);
    void dispatchEvent(const std::function<void(const SseEventView &)> &onEvent);

    std::string lineBuffer_;
    bool swallowLf_{false};
    std::size_t maxLineBytes_{256 * 1024};
    std::size_t maxEventBytes_{16 * 1024 * 1024};
    bool discardingLine_{false};
    bool discardingEvent_{false};

    std::string currentEvent_;
    std::string currentData_;
    bool hasData_{false};
    std::optional<int64_t> currentRetry_;
    std::optional<std::chrono::milliseconds> lastRetry_;
    std::string lastEventId_;
    std::deque<SseEvent> completed_;
};
class DROGON_EXPORT SseEmitter
{
  public:
    using Sink = std::function<bool(std::string_view)>;
    struct Options
    {
        std::size_t highWaterMarkBytes;
        // Optional probe reporting bytes queued below this emitter
        // (for example in the transport write queue). When set, the
        // high water mark bounds buffered plus underlying bytes, and
        // wouldBlock()/pendingBytes() include the underlying count.
        // The probe runs under the emitter lock: it must be cheap and
        // must not call back into this emitter. Exceptions thrown by
        // the probe are treated as zero pending bytes.
        //
        // When no probe is set, bindStream() auto-installs one from
        // the bound ResponseStream (SPEC-D). Capability rule: a
        // stream proves it can report its queue only by reporting a
        // non-zero count; until then the auto-probe contributes 0,
        // which is exactly the legacy no-probe behavior and never
        // claims the underlying queue is empty. Once proven, 0 is a
        // trusted empty report. An explicitly set probe (here or via
        // setPendingBytesProbe) always takes precedence and disables
        // auto-installation for that bind.
        std::function<std::size_t()> pendingBytesProbe;
        Options(std::size_t highWaterMarkBytesValue = 64 * 1024)
            : highWaterMarkBytes(highWaterMarkBytesValue)
        {
        }
    };

    SseEmitter() = default;
    explicit SseEmitter(Sink sink, Options options = {});
    static std::pair<HttpResponsePtr, std::shared_ptr<SseEmitter>>
    newHttpResponse(Options options = {});

    bool sendEvent(std::string_view data);
    bool sendEvent(std::string_view event, std::string_view data);
    bool sendEvent(std::string_view event,
                   std::string_view id,
                   std::string_view data,
                   std::optional<std::chrono::milliseconds> retry = {});
    bool sendComment(std::string_view comment);

    bool flush();
    void close();

    bool closed() const;
    bool wouldBlock() const;
    size_t pendingBytes() const;

    void setHighWaterMark(size_t bytes);
    size_t highWaterMark() const;
    void setPendingBytesProbe(std::function<std::size_t()> probe);
    static std::string formatEvent(
        std::string_view event,
        std::string_view id,
        std::string_view data,
        std::optional<std::chrono::milliseconds> retry);
    static std::string formatComment(std::string_view comment);

  private:
    bool bindStream(ResponseStreamPtr stream);
    bool writeFrame(std::string frame);
    bool flushLocked();
    std::size_t underlyingPendingBytesLocked() const;

    struct StreamProbeState
    {
        ResponseStream *stream{nullptr};
        bool proven{false};
    };
    std::shared_ptr<StreamProbeState> autoProbeState_;
    bool autoProbeInstalled_{false};

    Sink sink_;
    ResponseStreamPtr stream_;
    std::string buffer_;
    size_t bufferOffset_{0};
    Options options_;
    bool closed_{false};
    mutable std::mutex mutex_;
};

using SseEmitterPtr = std::shared_ptr<SseEmitter>;

}
