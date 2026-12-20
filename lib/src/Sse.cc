#include <drogon/Sse.h>

#include <algorithm>
#include <limits>
#include <utility>

namespace drogon
{
namespace
{
std::size_t saturatedAdd(std::size_t a, std::size_t b)
{
    return (std::numeric_limits<std::size_t>::max)() - a < b
               ? (std::numeric_limits<std::size_t>::max)()
               : a + b;
}

std::string_view firstLine(std::string_view value)
{
    const size_t end = value.find_first_of("\r\n");
    if (end == std::string_view::npos)
        return value;
    return value.substr(0, end);
}

void appendFieldLine(std::string &out,
                     const char *name,
                     std::string_view value)
{
    out.append(name);
    out.push_back(':');
    if (!value.empty())
    {
        out.push_back(' ');
        out.append(value);
    }
    out.append("\r\n");
}

// Caps on the event tail retained by the vector-feed overload so the views
// handed to the caller stay valid for a while without allowing
// remote-content-driven memory growth (count- and byte-capped).
constexpr std::size_t kMaxRetainedSseEvents = 1024;
constexpr std::size_t kMaxRetainedSseEventBytes = 4 * 1024 * 1024;

// Hard ceiling on SseEmitter's internal buffer for the highWaterMark == 0
// ("unbounded") semantics, so a persistently failing sink cannot grow the
// buffer without limit.
constexpr std::size_t kSseHardBufferCap = 16 * 1024 * 1024;

bool parseRetryValue(std::string_view value, int64_t &out)
{
    if (value.empty())
        return false;
    uint64_t result = 0;
    for (const char c : value)
    {
        if (c < '0' || c > '9')
            return false;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        const uint64_t maxValue =
            static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
        if (result > (maxValue - digit) / 10)
            result = maxValue;
        else
            result = result * 10 + digit;
    }
    out = static_cast<int64_t>(result);
    return true;
}
}

void SseParser::reset()
{
    lineBuffer_.clear();
    swallowLf_ = false;
    discardingLine_ = false;
    discardingEvent_ = false;
    currentEvent_.clear();
    currentData_.clear();
    hasData_ = false;
    currentRetry_.reset();
    lastRetry_.reset();
    lastEventId_.clear();
    completed_.clear();
}

void SseParser::setLastEventId(std::string_view id)
{
    lastEventId_.assign(firstLine(id));
}

void SseParser::feed(std::string_view chunk,
                     std::vector<SseEventView> &eventsOut)
{
    // Trim the retained tail BEFORE feeding so events emitted by this call
    // are never invalidated underneath eventsOut; cap by count and bytes.
    std::size_t retainedBytes = 0;
    for (const auto &event : completed_)
        retainedBytes +=
            event.event.size() + event.id.size() + event.data.size();
    while (!completed_.empty() &&
           (completed_.size() > kMaxRetainedSseEvents ||
            retainedBytes > kMaxRetainedSseEventBytes))
    {
        const auto &front = completed_.front();
        retainedBytes -=
            front.event.size() + front.id.size() + front.data.size();
        completed_.pop_front();
    }
    feedInternal(
        chunk, [this, &eventsOut](const SseEventView &event) {
            completed_.push_back(SseEvent{std::string(event.event),
                                          std::string(event.id),
                                          std::string(event.data),
                                          event.retryMs});
            const SseEvent &stored = completed_.back();
            eventsOut.push_back(SseEventView{stored.event,
                                             stored.id,
                                             stored.data,
                                             stored.retryMs});
        });
}

void SseParser::feed(
    std::string_view chunk,
    const std::function<void(const SseEventView &)> &callback)
{
    if (callback)
        feedInternal(chunk, callback);
    else
        feedInternal(chunk, [](const SseEventView &) {});
}

void SseParser::feedInternal(
    std::string_view chunk,
    const std::function<void(const SseEventView &)> &onEvent)
{
    size_t pos = 0;
    while (pos < chunk.size())
    {
        if (swallowLf_)
        {
            if (chunk[pos] == '\n')
                ++pos;
            swallowLf_ = false;
            continue;
        }
        if (discardingLine_)
        {
            const size_t end = chunk.find_first_of("\r\n", pos);
            if (end == std::string_view::npos)
            {
                pos = chunk.size();
                break;
            }
            swallowLf_ = chunk[end] == '\r';
            pos = end + 1;
            discardingLine_ = false;
            continue;
        }
        size_t end = chunk.find_first_of("\r\n", pos);
        if (end == std::string_view::npos)
        {
            if (maxLineBytes_ > 0 &&
                lineBuffer_.size() + (chunk.size() - pos) > maxLineBytes_)
            {
                lineBuffer_.clear();
                discardingLine_ = true;
                pos = chunk.size();
                break;
            }
            lineBuffer_.append(chunk.substr(pos));
            break;
        }
        if (maxLineBytes_ > 0 &&
            lineBuffer_.size() + (end - pos) > maxLineBytes_)
        {
            lineBuffer_.clear();
            swallowLf_ = chunk[end] == '\r';
            pos = end + 1;
            continue;
        }
        std::string joined;
        bool joinedLive = false;
        std::string_view line;
        if (!lineBuffer_.empty())
        {
            joined.swap(lineBuffer_);
            joined.append(chunk.substr(pos, end - pos));
            line = joined;
            joinedLive = true;
        }
        else
        {
            line = chunk.substr(pos, end - pos);
        }
        swallowLf_ = chunk[end] == '\r';
        pos = end + 1;
        processLine(line, onEvent);
        if (joinedLive)
        {
            joined.clear();
            if (lineBuffer_.empty())
                joined.swap(lineBuffer_);
        }
    }
}

void SseParser::processLine(
    std::string_view line,
    const std::function<void(const SseEventView &)> &onEvent)
{
    if (discardingEvent_)
    {
        if (line.empty())
        {
            discardingEvent_ = false;
            currentEvent_.clear();
            currentData_.clear();
            hasData_ = false;
            currentRetry_.reset();
        }
        return;
    }
    if (line.empty())
    {
        dispatchEvent(onEvent);
        return;
    }
    if (line.front() == ':')
        return;

    std::string_view field;
    std::string_view value;
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos)
    {
        field = line;
    }
    else
    {
        field = line.substr(0, colon);
        value = line.substr(colon + 1);
        if (!value.empty() && value.front() == ' ')
            value.remove_prefix(1);
    }

    if (field == "data")
    {
        if (maxEventBytes_ > 0 &&
            currentData_.size() + value.size() + 1 > maxEventBytes_)
        {
            currentData_.clear();
            currentEvent_.clear();
            hasData_ = false;
            currentRetry_.reset();
            discardingEvent_ = true;
            return;
        }
        currentData_.append(value);
        currentData_.push_back('\n');
        hasData_ = true;
    }
    else if (field == "event")
    {
        currentEvent_.assign(value);
    }
    else if (field == "id")
    {
        if (value.find('\0') == std::string_view::npos)
            lastEventId_.assign(value);
    }
    else if (field == "retry")
    {
        int64_t retryMs = 0;
        if (parseRetryValue(value, retryMs))
        {
            currentRetry_ = retryMs;
            lastRetry_ = std::chrono::milliseconds(retryMs);
        }
    }
}

void SseParser::dispatchEvent(
    const std::function<void(const SseEventView &)> &onEvent)
{
    if (!hasData_)
    {
        currentEvent_.clear();
        currentRetry_.reset();
        return;
    }
    std::string_view data{currentData_};
    if (!data.empty() && data.back() == '\n')
        data.remove_suffix(1);
    const SseEventView event{currentEvent_, lastEventId_, data, currentRetry_};
    onEvent(event);
    currentEvent_.clear();
    currentData_.clear();
    hasData_ = false;
    currentRetry_.reset();
}

SseEmitter::SseEmitter(Sink sink, Options options)
    : sink_(std::move(sink)), options_(options)
{
}

std::pair<HttpResponsePtr, std::shared_ptr<SseEmitter>> SseEmitter::
    newHttpResponse(Options options)
{
    auto emitter = std::make_shared<SseEmitter>(Sink{}, options);
    auto response = HttpResponse::newAsyncStreamResponse(
        [emitter](ResponseStreamPtr stream) {
            emitter->bindStream(std::move(stream));
        });
    response->setContentTypeString("text/event-stream");
    response->addHeader("Cache-Control", "no-cache");
    response->addHeader("X-Accel-Buffering", "no");
    return {std::move(response), std::move(emitter)};
}

bool SseEmitter::bindStream(ResponseStreamPtr stream)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || !stream)
        return false;
    if (autoProbeInstalled_)
    {
        options_.pendingBytesProbe = nullptr;
        autoProbeState_.reset();
        autoProbeInstalled_ = false;
    }
    stream_ = std::move(stream);
    if (!options_.pendingBytesProbe)
    {
        auto state = std::make_shared<StreamProbeState>();
        state->stream = stream_.get();
        autoProbeState_ = state;
        options_.pendingBytesProbe =
            [weakState = std::weak_ptr<StreamProbeState>(state)]()
            -> std::size_t {
            auto locked = weakState.lock();
            if (!locked || !locked->stream)
                return 0;
            const std::size_t pending = locked->stream->pendingBytes();
            if (pending > 0)
                locked->proven = true;
            return locked->proven ? pending : 0;
        };
        autoProbeInstalled_ = true;
    }
    return flushLocked();
}

std::string SseEmitter::formatEvent(
    std::string_view event,
    std::string_view id,
    std::string_view data,
    std::optional<std::chrono::milliseconds> retry)
{
    std::string frame;
    frame.reserve(data.size() + event.size() + id.size() + 32);
    const std::string_view eventValue = firstLine(event);
    if (!eventValue.empty())
        appendFieldLine(frame, "event", eventValue);
    const std::string_view idValue = firstLine(id);
    if (!idValue.empty())
        appendFieldLine(frame, "id", idValue);
    if (retry.has_value() && retry->count() >= 0)
        appendFieldLine(frame, "retry", std::to_string(retry->count()));
    size_t pos = 0;
    while (true)
    {
        const size_t end = data.find_first_of("\r\n", pos);
        std::string_view part =
            end == std::string_view::npos ? data.substr(pos)
                                          : data.substr(pos, end - pos);
        appendFieldLine(frame, "data", part);
        if (end == std::string_view::npos)
            break;
        pos = end + 1;
        if (data[end] == '\r' && pos < data.size() && data[pos] == '\n')
            ++pos;
        if (pos >= data.size())
            break;
    }
    frame.append("\r\n");
    return frame;
}

std::string SseEmitter::formatComment(std::string_view comment)
{
    std::string frame = ":";
    const std::string_view text = firstLine(comment);
    if (!text.empty())
    {
        frame.push_back(' ');
        frame.append(text);
    }
    frame.append("\r\n");
    return frame;
}

bool SseEmitter::sendEvent(std::string_view data)
{
    return sendEvent(std::string_view{}, std::string_view{}, data);
}

bool SseEmitter::sendEvent(std::string_view event, std::string_view data)
{
    return sendEvent(event, std::string_view{}, data);
}

bool SseEmitter::sendEvent(std::string_view event,
                           std::string_view id,
                           std::string_view data,
                           std::optional<std::chrono::milliseconds> retry)
{
    return writeFrame(formatEvent(event, id, data, retry));
}

bool SseEmitter::sendComment(std::string_view comment)
{
    return writeFrame(formatComment(comment));
}

bool SseEmitter::writeFrame(std::string frame)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_)
        return false;
    if (bufferOffset_ > 0)
    {
        if (bufferOffset_ >= buffer_.size())
        {
            buffer_.clear();
            bufferOffset_ = 0;
        }
        else if (bufferOffset_ >= 4096)
        {
            buffer_.erase(0, bufferOffset_);
            bufferOffset_ = 0;
        }
    }
    const size_t highWaterMark = options_.highWaterMarkBytes;
    const size_t underlying = underlyingPendingBytesLocked();
    if (buffer_.size() == bufferOffset_)
    {
        if (highWaterMark != 0 && frame.size() <= highWaterMark &&
            saturatedAdd(underlying, frame.size()) > highWaterMark)
        {
            buffer_.append(frame);
            return false;
        }
        bool delivered = false;
        if (stream_)
            delivered = stream_->send(frame);
        else if (sink_)
            delivered = sink_(frame);
        if (delivered)
            return true;
        if (highWaterMark != 0 && frame.size() > highWaterMark)
            return false;
        // Hard safety cap for the highWaterMark == 0 ("unbounded") mode so a
        // persistently failing sink cannot grow the buffer without limit.
        if (highWaterMark == 0 && frame.size() > kSseHardBufferCap)
            return false;
        buffer_.append(frame);
        return false;
    }
    if (highWaterMark != 0 &&
        saturatedAdd(saturatedAdd(underlying,
                                  buffer_.size() - bufferOffset_),
                     frame.size()) > highWaterMark)
        return false;
    if (highWaterMark == 0 &&
        saturatedAdd(buffer_.size() - bufferOffset_, frame.size()) >
            kSseHardBufferCap)
        return false;
    buffer_.append(frame);
    return flushLocked();
}

bool SseEmitter::flushLocked()
{
    if (bufferOffset_ >= buffer_.size())
    {
        buffer_.clear();
        bufferOffset_ = 0;
        return true;
    }
    const std::string_view pending(buffer_.data() + bufferOffset_,
                                   buffer_.size() - bufferOffset_);
    bool delivered = false;
    if (stream_)
        delivered = stream_->send(pending);
    else if (sink_)
        delivered = sink_(pending);
    if (!delivered)
        return false;
    buffer_.clear();
    bufferOffset_ = 0;
    return true;
}

bool SseEmitter::flush()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_)
        return false;
    return flushLocked();
}

void SseEmitter::close()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_)
        return;
    closed_ = true;
    buffer_.clear();
    bufferOffset_ = 0;
    sink_ = nullptr;
    stream_.reset();
    options_.pendingBytesProbe = nullptr;
    autoProbeState_.reset();
    autoProbeInstalled_ = false;
}

bool SseEmitter::closed() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return closed_;
}

bool SseEmitter::wouldBlock() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (buffer_.size() - bufferOffset_ > 0)
        return true;
    return options_.highWaterMarkBytes != 0 &&
           underlyingPendingBytesLocked() >= options_.highWaterMarkBytes;
}

size_t SseEmitter::pendingBytes() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return saturatedAdd(buffer_.size() - bufferOffset_,
                        underlyingPendingBytesLocked());
}

std::size_t SseEmitter::underlyingPendingBytesLocked() const
{
    if (!options_.pendingBytesProbe)
        return 0;
    try
    {
        return options_.pendingBytesProbe();
    }
    catch (...)
    {
        return 0;
    }
}

void SseEmitter::setPendingBytesProbe(std::function<std::size_t()> probe)
{
    std::lock_guard<std::mutex> lock(mutex_);
    autoProbeState_.reset();
    autoProbeInstalled_ = false;
    options_.pendingBytesProbe = std::move(probe);
}

void SseEmitter::setHighWaterMark(size_t bytes)
{
    std::lock_guard<std::mutex> lock(mutex_);
    options_.highWaterMarkBytes = bytes;
}

size_t SseEmitter::highWaterMark() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return options_.highWaterMarkBytes;
}

}
