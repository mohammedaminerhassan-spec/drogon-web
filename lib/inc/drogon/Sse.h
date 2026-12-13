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
