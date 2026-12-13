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
// One dispatched Server-Sent Events message. The payload is the data
// lines joined with LF, with no trailing LF.
struct DROGON_EXPORT SseEvent
{
    std::string event;
    std::string id;
    std::string data;
    std::optional<int64_t> retryMs;
};

// Non-owning view of one SSE message. String views point into storage
// owned by the producer (see SseParser for the lifetime rules).
struct SseEventView
{
    std::string_view event;
    std::string_view id;
    std::string_view data;
    std::optional<int64_t> retryMs;
};

// Incremental parser for the text/event-stream wire format. It has no
// I/O dependencies: feed arbitrary chunks and collect complete events.
//
// Semantics follow the WHATWG event stream interpretation:
// - lines end with CRLF, LF or CR, including a CR/LF pair split
//   across two chunks;
// - lines starting with ':' are comments (keepalive) and are dropped;
// - "field: value" lines set fields, one leading space in the value
//   is removed, and a line without ':' has an empty value;
// - consecutive "data:" lines are joined with '\n';
// - a blank line dispatches the event when at least one data line was
//   seen, otherwise it only clears the pending event type;
// - "id:" updates the last event id immediately and is ignored when
//   the value contains a NUL byte;
// - "retry:" requires an all-digit value and is stored in
//   milliseconds.
//
// Lifetime of the views returned by the vector overload: the strings
// live in parser-owned deque storage and stay valid until reset() or
// parser destruction; feed() appends (it does not clear the output
// vector). Storage grows with the number of events; call reset()
// periodically on long-lived streams, or use the callback overload
// (views valid for the duration of the callback invocation, nothing
// stored).
class DROGON_EXPORT SseParser
{
  public:
    SseParser() = default;

    void feed(std::string_view chunk, std::vector<SseEventView> &eventsOut);
    void feed(std::string_view chunk,
              const std::function<void(const SseEventView &)> &callback);

    void reset();

    const std::string &lastEventId() const
    {
        return lastEventId_;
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

    std::string currentEvent_;
    std::string currentData_;
    bool hasData_{false};
    std::optional<int64_t> currentRetry_;
    std::string lastEventId_;

    // Owning storage backing the views of the vector overload.
    std::deque<SseEvent> completed_;
};

// Emitter for Server-Sent Events. Frames are written to a sink: either
// a caller supplied std::function<bool(std::string_view)> (return
// false to signal would-block) or a ResponseStream bound by an
// HttpResponse created with newHttpResponse() below.
//
// All send methods are internally buffered. They return true when the
// frame was flushed to the sink completely, and false when it is
// buffered instead (no sink bound yet, sink reported would-block, or
// the emitter is closed). Buffered data is never dropped silently:
// pendingBytes() reports the backlog, wouldBlock() is true while a
// backlog exists, and flush() retries delivery, for example when the
// transport becomes writable again. Callers should stop producing
// new events while wouldBlock() is true; the high water mark lets
// them compare pendingBytes() against a budget before sending.
//
// Threading: the emitter locks internally, but a sink is invoked with
// the lock held, so a sink must not call back into the same emitter.
class DROGON_EXPORT SseEmitter
{
  public:
    using Sink = std::function<bool(std::string_view)>;
    struct Options
    {
        // A constructor (rather than a non-static data member
        // initializer) is required here: GCC rejects NSDMI use in a
        // nested class before the enclosing class is complete, which
        // the default arguments below would otherwise trigger.
        std::size_t highWaterMarkBytes;
        Options(std::size_t highWaterMarkBytesValue = 64 * 1024)
            : highWaterMarkBytes(highWaterMarkBytesValue)
        {
        }
    };

    SseEmitter() = default;
    explicit SseEmitter(Sink sink, Options options = {});

    // Creates an HTTP response whose body is the SSE stream. The
    // returned emitter is bound to the response stream when the
    // framework starts sending the response; events sent before that
    // point are buffered and flushed on bind. Push events through
    // the returned emitter after handing the response to the
    // framework callback, and call close() when the stream ends.
    //
    // Works over HTTP/1.1 (chunked) and HTTP/2 (DATA frames via the
    // raw-mode async stream bridge in Http2Server); the emitter sees
    // the same raw byte stream on both transports.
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

    // Pure formatting helpers, exposed for tests and sink bridges.
    // CR and LF in event and id terminate the value at the first CR
    // or LF. Data is split into lines on CRLF, LF or CR.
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
