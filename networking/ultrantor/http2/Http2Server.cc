#include "Http2Server.h"

// ---------------------------------------------------------------------------
// HTTP/2 server engine. The nghttp2 plumbing (session callbacks, settings,
// manual flow-control accounting, submit/want_read/want_write loops) follows
// the original drogon-side engine; the drogon internals (HttpRequestImpl,
// HttpResponseImpl, HttpAppFrameworkImpl, ResponseStream) are replaced by
// the ultrantor wire types:
//
//  * request  -> http::HttpRequestView assembled from the HEADERS block and
//                the DATA frames of one stream.
//  * response -> http::HttpResponseWriter serializes the HTTP/1.1 shape into
//                a per-stream MsgBuffer; the completion hook parses that
//                buffer back into h2 HEADERS + DATA on the loop thread.
//
// Threading: nghttp2 state is loop-thread only. Handler completions may fire
// on any thread and are posted back with conn->getLoop()->runInLoop().
// ---------------------------------------------------------------------------

#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/Logger.h>
#include <cstring>
#include <mutex>

#ifdef USE_HTTP2

#include <nghttp2/nghttp2.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <deque>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#endif

namespace ultrantor
{
namespace http2
{

bool Http2ServerSession::looksLikeHttp2Preface(const char *data,
                                               std::size_t len)
{
    static constexpr char kMagic[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static constexpr std::size_t kMagicLen = sizeof(kMagic) - 1;
    if (len == 0)
    {
        return true;
    }
    if (data == nullptr)
    {
        return false;
    }
    const std::size_t n = len < kMagicLen ? len : kMagicLen;
    return std::memcmp(data, kMagic, n) == 0;
}

#ifdef USE_HTTP2

namespace
{

// ---- tuning constants -----------------------------------------------------

constexpr std::string_view kHttp2Version{"HTTP/2"};
constexpr std::uint32_t kInitialWindowSize = 1u << 20;
constexpr std::uint32_t kMaxConcurrentStreams = 100;
constexpr std::size_t kWindowUpdateThreshold = 32 * 1024;
constexpr std::size_t kQueuedBlockThreshold = 8 * 1024 * 1024;
constexpr double kBlockedRetryDelay = 0.01;

// ---- small parsing helpers ------------------------------------------------

bool parseDecimal(std::string_view sv, std::size_t &out) noexcept
{
    if (sv.empty())
    {
        return false;
    }
    for (const unsigned char c : sv)
    {
        if (c < '0' || c > '9')
        {
            return false;
        }
    }
    std::uint64_t value = 0;
    const auto res =
        std::from_chars(sv.data(), sv.data() + sv.size(), value, 10);
    if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size())
    {
        return false;
    }
    if (value >
        static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)()))
    {
        return false;
    }
    out = static_cast<std::size_t>(value);
    return true;
}

bool parseHex(std::string_view sv, std::size_t &out) noexcept
{
    if (sv.empty())
    {
        return false;
    }
    for (const unsigned char c : sv)
    {
        const bool isHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                           (c >= 'A' && c <= 'F');
        if (!isHex)
        {
            return false;
        }
    }
    std::uint64_t value = 0;
    const auto res =
        std::from_chars(sv.data(), sv.data() + sv.size(), value, 16);
    if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size())
    {
        return false;
    }
    if (value >
        static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)()))
    {
        return false;
    }
    out = static_cast<std::size_t>(value);
    return true;
}

std::string toLowerAscii(std::string_view sv)
{
    std::string out(sv);
    for (char &c : out)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

// HTTP/2 field values must not carry CR, LF or NUL; strip instead of
// rejecting so a single bad header cannot break the whole response.
std::string sanitizeFieldValue(std::string_view sv)
{
    std::string out;
    out.reserve(sv.size());
    for (const char c : sv)
    {
        if (c != '\r' && c != '\n' && c != '\0')
        {
            out.push_back(c);
        }
    }
    return out;
}

// Connection-specific fields are forbidden in HTTP/2 (RFC 9113 8.2.2).
bool isConnectionSpecificHeader(std::string_view lowerName) noexcept
{
    return lowerName == "connection" || lowerName == "keep-alive" ||
           lowerName == "proxy-connection" ||
           lowerName == "transfer-encoding" || lowerName == "upgrade" ||
           lowerName == "te" || lowerName == "host";
}

bool isValidFieldName(std::string_view name) noexcept
{
    if (name.empty())
    {
        return false;
    }
    for (const unsigned char c : name)
    {
        if (c <= 0x20 || c >= 0x7F || c == ':')
        {
            return false;
        }
    }
    return true;
}

bool isValidFieldValue(std::string_view value) noexcept
{
    for (const unsigned char c : value)
    {
        if (c == '\r' || c == '\n' || c == '\0')
        {
            return false;
        }
    }
    return true;
}

bool containsTokenCi(std::string_view list, std::string_view token) noexcept
{
    std::size_t pos = 0;
    while (pos <= list.size())
    {
        const std::size_t comma = list.find(',', pos);
        const std::size_t end =
            comma == std::string_view::npos ? list.size() : comma;
        std::string_view item = list.substr(pos, end - pos);
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t'))
        {
            item.remove_prefix(1);
        }
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
        {
            item.remove_suffix(1);
        }
        if (http::iequalsAscii(item, token))
        {
            return true;
        }
        if (comma == std::string_view::npos)
        {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

// "HTTP/1.1 200 OK" -> 200. The reason phrase is optional.
bool parseStatusLine(std::string_view line, int &statusOut) noexcept
{
    if (line.size() < 12 || line.substr(0, 5) != "HTTP/")
    {
        return false;
    }
    const std::size_t sp = line.find(' ');
    if (sp == std::string_view::npos)
    {
        return false;
    }
    const std::size_t sp2 = line.find(' ', sp + 1);
    const std::string_view code = line.substr(
        sp + 1,
        (sp2 == std::string_view::npos ? line.size() : sp2) - sp - 1);
    int value = 0;
    const auto res =
        std::from_chars(code.data(), code.data() + code.size(), value, 10);
    if (res.ec != std::errc{} || res.ptr != code.data() + code.size())
    {
        return false;
    }
    if (value < 100 || value > 999)
    {
        return false;
    }
    statusOut = value;
    return true;
}

// Splits what follows the status line into the header block and the body.
// The writer terminates its header block with an empty line, but raw /
// pass-through responses may append the body directly after the status
// line, so a missing terminator is resolved by treating the first line
// that is not "name: value" as the start of the body.
void splitSerializedResponse(std::string_view afterLine,
                             std::string_view &headerBlock,
                             std::string_view &bodyView)
{
    headerBlock = {};
    bodyView = {};
    if (afterLine.substr(0, 2) == "\r\n")
    {
        bodyView = afterLine.substr(2);
        return;
    }
    const std::size_t term = afterLine.find("\r\n\r\n");
    if (term != std::string_view::npos)
    {
        headerBlock = afterLine.substr(0, term);
        bodyView = afterLine.substr(term + 4);
        return;
    }
    std::size_t pos = 0;
    while (pos < afterLine.size())
    {
        const std::size_t eol = afterLine.find("\r\n", pos);
        const std::size_t end =
            eol == std::string_view::npos ? afterLine.size() : eol;
        const std::string_view line = afterLine.substr(pos, end - pos);
        if (line.find(':') == std::string_view::npos)
        {
            headerBlock = afterLine.substr(0, pos);
            bodyView = afterLine.substr(pos);
            return;
        }
        if (eol == std::string_view::npos)
        {
            break;
        }
        pos = eol + 2;
    }
    headerBlock = afterLine;
}

// Splits a "Name: value\r\n" block into trimmed views (no copy: views point
// into the writer buffer, which outlives the submit call).
void parseHeaderLines(
    std::string_view block,
    std::vector<std::pair<std::string_view, std::string_view>> &out)
{
    std::size_t pos = 0;
    while (pos < block.size())
    {
        const std::size_t eol = block.find("\r\n", pos);
        const std::size_t end =
            eol == std::string_view::npos ? block.size() : eol;
        const std::string_view line = block.substr(pos, end - pos);
        pos = eol == std::string_view::npos ? block.size() : eol + 2;
        if (line.empty())
        {
            continue;
        }
        if (line.front() == ' ' || line.front() == '\t')
        {
            // Obsolete line folding: ignore the continuation.
            continue;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0)
        {
            continue;
        }
        std::string_view value = line.substr(colon + 1);
        while (!value.empty() &&
               (value.front() == ' ' || value.front() == '\t'))
        {
            value.remove_prefix(1);
        }
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
        {
            value.remove_suffix(1);
        }
        out.emplace_back(line.substr(0, colon), value);
    }
}

// Builds nghttp2_nv entries from the final field list. The nv pointers alias
// the field strings, so the caller must keep `fields` untouched until the
// submit call returns (nghttp2 copies name/value on submit).
std::vector<nghttp2_nv> makeNvs(
    std::vector<std::pair<std::string, std::string>> &fields)
{
    std::vector<nghttp2_nv> nvs;
    nvs.reserve(fields.size());
    for (auto &field : fields)
    {
        nghttp2_nv nv{};
        nv.name = reinterpret_cast<std::uint8_t *>(field.first.data());
        nv.value = reinterpret_cast<std::uint8_t *>(field.second.data());
        nv.namelen = field.first.size();
        nv.valuelen = field.second.size();
        nv.flags = NGHTTP2_NV_FLAG_NONE;
        nvs.push_back(nv);
    }
    return nvs;
}

// Decodes an HTTP/1.1 chunked body (the writer's chunked streaming mode) into
// a plain payload for h2 DATA frames.
bool decodeChunkedBody(std::string_view raw, std::string &out)
{
    std::size_t pos = 0;
    while (true)
    {
        const std::size_t lineEnd = raw.find("\r\n", pos);
        if (lineEnd == std::string_view::npos)
        {
            return false;
        }
        std::string_view sizeLine = raw.substr(pos, lineEnd - pos);
        const std::size_t semi = sizeLine.find(';');
        if (semi != std::string_view::npos)
        {
            sizeLine = sizeLine.substr(0, semi);
        }
        while (!sizeLine.empty() &&
               (sizeLine.back() == ' ' || sizeLine.back() == '\t'))
        {
            sizeLine.remove_suffix(1);
        }
        std::size_t chunkSize = 0;
        if (!parseHex(sizeLine, chunkSize))
        {
            return false;
        }
        pos = lineEnd + 2;
        if (chunkSize == 0)
        {
            // Last chunk; trailers (if any) are ignored.
            return true;
        }
        if (chunkSize > raw.size() - pos)
        {
            return false;
        }
        out.append(raw.data() + pos, chunkSize);
        pos += chunkSize;
        if (raw.size() - pos < 2 || raw.substr(pos, 2) != "\r\n")
        {
            return false;
        }
        pos += 2;
    }
}

http::HttpMethod httpMethodFromString(std::string_view method) noexcept
{
    if (method == "GET")
    {
        return http::HttpMethod::kGet;
    }
    if (method == "POST")
    {
        return http::HttpMethod::kPost;
    }
    if (method == "PUT")
    {
        return http::HttpMethod::kPut;
    }
    if (method == "DELETE")
    {
        return http::HttpMethod::kDelete;
    }
    if (method == "HEAD")
    {
        return http::HttpMethod::kHead;
    }
    if (method == "OPTIONS")
    {
        return http::HttpMethod::kOptions;
    }
    if (method == "PATCH")
    {
        return http::HttpMethod::kPatch;
    }
    if (method == "CONNECT")
    {
        return http::HttpMethod::kConnect;
    }
    if (method == "TRACE")
    {
        return http::HttpMethod::kTrace;
    }
    return http::HttpMethod::kUnknown;
}

} // namespace

// ---------------------------------------------------------------------------
// Per-stream state
// ---------------------------------------------------------------------------
struct Http2StreamState
{
    std::int32_t streamId{0};

    // Request assembly.
    bool headersDone{false};
    bool trailers{false};
    bool dispatched{false};
    bool responded{false};
    bool isHead{false};
    bool methodSeen{false};
    bool pathSeen{false};
    bool authoritySeen{false};
    bool schemeSeen{false};
    bool regularHeaderSeen{false};
    bool continueSent{false};
    bool badRequest{false};
    bool discardBody{false};
    int errorStatus{400};
    std::size_t headerCount{0};
    std::size_t headerBytes{0};
    std::size_t bodyBytes{0};
    bool hasContentLength{false};
    std::size_t contentLength{0};
    std::size_t windowPending{0};

    // All storage the HttpRequestView views point into. headerStorage is a
    // deque so growing it never invalidates earlier name/value strings.
    std::string method;
    std::string target;
    std::deque<std::pair<std::string, std::string>> headerStorage;
    std::string body;
    http::HttpRequestView request;

    // Response assembly. The writer serializes the HTTP/1.1 shape into
    // responseBuf; the completion hook parses it back into h2 HEADERS + DATA.
    std::shared_ptr<MsgBuffer> responseBuf;
    std::shared_ptr<http::HttpResponseWriter> writer;

    std::string responseBodyDecoded;
    std::string_view responseBodyView;
    std::size_t responseOffset{0};
    std::ifstream responseFile;
    std::uint64_t responseFileRemaining{0};
    bool responseFileMode{false};
};

// ---------------------------------------------------------------------------
// Session implementation
// ---------------------------------------------------------------------------
struct Http2ServerSession::Impl : public std::enable_shared_from_this<Impl>
{
    TcpConnectionPtr conn;
    RequestHandler handler;
    http::HttpParserLimits limits;

    nghttp2_session *session{nullptr};
    nghttp2_session_callbacks *callbacks{nullptr};

    // Loop-thread bookkeeping.
    bool closed{false};
    bool peerGoawayReceived{false};
    bool closeWhenStreamsDone{false};
    bool shutdownAfterFlush{false};
    int recvDepth{0};
    bool writePending{false};
    bool flushing{false};
    bool teardownPending{false};
    bool blockedOnSend{false};
    bool blockedRetryArmed{false};
    TimerId blockedTimerId{InvalidTimerId};
    std::size_t sendProgress{0};
    std::size_t connWindowPending{0};
    std::int32_t lastStreamIdSeen{0};
    std::unordered_map<std::int32_t, std::shared_ptr<Http2StreamState>>
        streams;

    ~Impl()
    {
        destroySession();
        if (callbacks != nullptr)
        {
            nghttp2_session_callbacks_del(callbacks);
            callbacks = nullptr;
        }
    }

    void destroySession()
    {
        if (session != nullptr)
        {
            nghttp2_session_del(session);
            session = nullptr;
        }
    }

    std::shared_ptr<Http2StreamState> findStream(std::int32_t streamId)
    {
        const auto it = streams.find(streamId);
        return it == streams.end() ? nullptr : it->second;
    }

    // ---- write side -------------------------------------------------------

    void requestFlush()
    {
        writePending = true;
        if (recvDepth == 0)
        {
            flushWrites();
        }
    }

    void armBlockedRetry()
    {
        if (blockedRetryArmed || closed || !conn)
        {
            return;
        }
        blockedRetryArmed = true;
        blockedTimerId = conn->getLoop()->runAfter(
            kBlockedRetryDelay,
            [weakSelf = weak_from_this()]() {
                if (auto impl = weakSelf.lock())
                {
                    impl->blockedRetryArmed = false;
                    impl->blockedTimerId = InvalidTimerId;
                    impl->flushWrites();
                }
            });
    }

    // Drains nghttp2's pending frames into the connection. Never re-enters
    // itself: submissions made from inside nghttp2 callbacks only set
    // writePending, and the outermost frame of this function sends them.
    void flushWrites(std::size_t budget =
                         (std::numeric_limits<std::size_t>::max)())
    {
        if (teardownPending && !flushing && recvDepth == 0)
        {
            teardownPending = false;
            doTeardown();
            conn.reset();
            return;
        }
        if (closed || session == nullptr || recvDepth > 0)
        {
            writePending = true;
            return;
        }
        if (flushing)
        {
            writePending = true;
            return;
        }
        flushing = true;
        writePending = false;
        blockedOnSend = false;
        const std::size_t sentBefore = sendProgress;
        while (nghttp2_session_want_write(session))
        {
            if (sendProgress - sentBefore >= budget)
            {
                break;
            }
            const std::size_t before = sendProgress;
            const int rc = nghttp2_session_send(session);
            if (rc != 0)
            {
                LOG_TRACE << "HTTP/2 nghttp2_session_send stopped: " << rc;
                break;
            }
            if (sendProgress == before)
            {
                break;
            }
        }
        flushing = false;
        if (teardownPending)
        {
            teardownPending = false;
            doTeardown();
            conn.reset();
            return;
        }
        if (blockedOnSend)
        {
            armBlockedRetry();
            return;
        }
        if (shutdownAfterFlush && !nghttp2_session_want_write(session))
        {
            shutdownAfterFlush = false;
            if (conn && conn->connected())
            {
                conn->shutdown();
            }
        }
    }

    // ---- flow control -----------------------------------------------------

    // Manual window accounting (nghttp2 auto update is disabled): credit
    // consumed DATA back to the stream and connection windows in batches.
    void maybeFlushWindow(const std::shared_ptr<Http2StreamState> &state,
                          bool force)
    {
        if (session == nullptr || closed)
        {
            return;
        }
        const auto maxIncrement = static_cast<std::size_t>(
            (std::numeric_limits<std::int32_t>::max)());
        if (state && (force || state->windowPending >= kWindowUpdateThreshold))
        {
            const auto inc = static_cast<std::int32_t>(
                (std::min)(state->windowPending, maxIncrement));
            if (inc > 0)
            {
                nghttp2_submit_window_update(
                    session, NGHTTP2_FLAG_NONE, state->streamId, inc);
                state->windowPending -= static_cast<std::size_t>(inc);
            }
        }
        if (force || connWindowPending >= kWindowUpdateThreshold)
        {
            const auto inc = static_cast<std::int32_t>(
                (std::min)(connWindowPending, maxIncrement));
            if (inc > 0)
            {
                nghttp2_submit_window_update(
                    session, NGHTTP2_FLAG_NONE, 0, inc);
                connWindowPending -= static_cast<std::size_t>(inc);
            }
        }
        if (state)
        {
            requestFlush();
        }
    }

    // ---- request error handling -------------------------------------------

    void setBadRequest(const std::shared_ptr<Http2StreamState> &state,
                       int status)
    {
        if (state && !state->badRequest)
        {
            state->badRequest = true;
            state->errorStatus = status;
        }
    }

    void installCompletionHook(const std::shared_ptr<Http2StreamState> &state)
    {
        std::weak_ptr<Impl> weakSelf = weak_from_this();
        std::weak_ptr<TcpConnection> weakConn = conn;
        const std::int32_t streamId = state->streamId;
        // The writer references *responseBuf; keep the buffer alive as long
        // as the writer even if the stream is reset before the handler
        // completes.
        auto buffer = state->responseBuf;
        state->writer->setCompletionHook(
            [weakSelf, weakConn, streamId, buffer = std::move(buffer)](bool) {
                (void)buffer;
                // Hop back to the connection loop; the handler may complete
                // the writer from any thread.
                auto connPtr = weakConn.lock();
                if (!connPtr)
                {
                    return; // connection gone: its streams are gone too
                }
                EventLoop *loop = connPtr->getLoop();
                auto dispatch = [weakSelf, streamId]() {
                    if (auto impl = weakSelf.lock())
                    {
                        impl->flushStreamResponse(streamId);
                    }
                };
                if (loop != nullptr && !loop->isInLoopThread())
                {
                    loop->queueInLoop(std::move(dispatch));
                }
                else
                {
                    dispatch();
                }
            });
    }

    // Creates the writer for an engine-generated error response and installs
    // the same completion path as handler responses.
    void respondError(const std::shared_ptr<Http2StreamState> &state,
                      int status)
    {
        if (!state || state->dispatched || state->responded)
        {
            return;
        }
        state->dispatched = true;
        state->discardBody = true;
        auto writer = std::make_shared<http::HttpResponseWriter>(
            *state->responseBuf, true, false, false);
        writer->setHeadMethod(state->isHead);
        state->writer = writer;
        installCompletionHook(state);
        writer->sendText("HTTP/2 request rejected: " + std::to_string(status),
                         status);
    }

    void maybeSendContinue(const std::shared_ptr<Http2StreamState> &state)
    {
        if (!state || closed || session == nullptr || state->continueSent ||
            state->dispatched || state->badRequest)
        {
            return;
        }
        if (!state->request.expectsContinue())
        {
            return;
        }
        state->continueSent = true;
        std::vector<std::pair<std::string, std::string>> fields;
        fields.emplace_back(":status", "100");
        auto nvs = makeNvs(fields);
        nghttp2_submit_headers(session,
                              NGHTTP2_FLAG_NONE,
                              state->streamId,
                              nullptr,
                              nvs.data(),
                              nvs.size(),
                              nullptr);
        requestFlush();
    }

    // The full request is available (END_STREAM): validate and hand it to
    // the application handler.
    void finishStream(const std::shared_ptr<Http2StreamState> &state)
    {
        if (!state || state->dispatched)
        {
            return;
        }
        if (state->badRequest)
        {
            respondError(state, state->errorStatus);
            return;
        }
        if (!state->headersDone)
        {
            respondError(state, 400);
            return;
        }
        if (!state->methodSeen ||
            (!state->pathSeen &&
             state->request.method != http::HttpMethod::kConnect) ||
            state->request.findHeader("host").empty())
        {
            respondError(state, 400);
            return;
        }
        if (state->hasContentLength &&
            state->bodyBytes != state->contentLength)
        {
            respondError(state, 400);
            return;
        }
        maybeFlushWindow(state, true);

        state->dispatched = true;
        auto &req = state->request;
        req.body = state->body;
        req.contentLength = state->contentLength;
        req.hasContentLength = state->hasContentLength;
        req.keepAlive = true;

        auto writer = std::make_shared<http::HttpResponseWriter>(
            *state->responseBuf, true, false, false);
        writer->setHeadMethod(state->isHead);
        state->writer = writer;
        installCompletionHook(state);

        if (handler)
        {
            handler(req, writer, conn);
        }
        else
        {
            writer->sendText("No HTTP/2 request handler", 500);
        }
    }

    // ---- response serialization -------------------------------------------

    void openResponseFile(const std::shared_ptr<Http2StreamState> &state)
    {
        const std::string &path = state->writer->sendFilePath();
        const auto range = state->writer->sendFileRange();
        state->responseFile.open(path, std::ifstream::binary);
        if (!state->responseFile)
        {
            LOG_WARN << "HTTP/2 stream " << state->streamId
                     << ": cannot open sendfile source " << path;
            return;
        }
        state->responseFile.seekg(0, std::ifstream::end);
        const std::streamoff end =
            static_cast<std::streamoff>(state->responseFile.tellg());
        const std::uint64_t size =
            end > 0 ? static_cast<std::uint64_t>(end) : 0;
        std::uint64_t offset = static_cast<std::uint64_t>(range.first);
        if (offset > size)
        {
            offset = size;
        }
        std::uint64_t remaining = size - offset;
        if (range.second != 0)
        {
            remaining = (std::min)(remaining,
                                   static_cast<std::uint64_t>(range.second));
        }
        state->responseFile.seekg(static_cast<std::streamoff>(offset),
                                  std::ifstream::beg);
        if (!state->responseFile)
        {
            return;
        }
        state->responseFileRemaining = remaining;
        state->responseFileMode = remaining > 0;
    }

    // Runs on the loop thread once the writer has completed: converts the
    // buffered HTTP/1.1-shaped response into h2 frames for this stream.
    void flushStreamResponse(std::int32_t streamId)
    {
        if (closed || session == nullptr)
        {
            return;
        }
        auto state = findStream(streamId);
        if (!state || state->responded || !state->responseBuf ||
            !state->writer)
        {
            return;
        }
        MsgBuffer &buf = *state->responseBuf;
        std::string_view raw =
            buf.readableBytes() > 0
                ? std::string_view(buf.peek(), buf.readableBytes())
                : std::string_view{};

        // Interim (1xx) blocks serialized before the final response become
        // HEADERS frames without END_STREAM.
        while (!raw.empty())
        {
            const std::size_t lineEnd = raw.find("\r\n");
            if (lineEnd == std::string_view::npos)
            {
                break;
            }
            int interimStatus = 0;
            if (!parseStatusLine(raw.substr(0, lineEnd), interimStatus) ||
                interimStatus < 100 || interimStatus >= 200)
            {
                break;
            }
            const std::size_t term = raw.find("\r\n\r\n", lineEnd);
            if (term == std::string_view::npos)
            {
                break;
            }
            const std::string_view headerBlock =
                raw.substr(lineEnd + 2,
                           term > lineEnd + 2 ? term - lineEnd - 2 : 0);
            std::vector<std::pair<std::string, std::string>> fields;
            fields.emplace_back(":status", std::to_string(interimStatus));
            appendPassThroughHeaders(headerBlock, fields);
            auto nvs = makeNvs(fields);
            nghttp2_submit_headers(session,
                                  NGHTTP2_FLAG_NONE,
                                  streamId,
                                  nullptr,
                                  nvs.data(),
                                  nvs.size(),
                                  nullptr);
            state->continueSent = true;
            raw.remove_prefix(term + 4);
        }

        if (raw.empty())
        {
            // Nothing final was serialized (interim-only writer): answer
            // 500 so the stream cannot hang.
            std::vector<std::pair<std::string, std::string>> fields;
            fields.emplace_back(":status", "500");
            auto nvs = makeNvs(fields);
            state->responded = true;
            nghttp2_submit_response(
                session, streamId, nvs.data(), nvs.size(), nullptr);
            requestFlush();
            return;
        }

        int status = 0;
        std::string_view headerBlock;
        std::string_view bodyView;
        const std::size_t lineEnd = raw.find("\r\n");
        if (lineEnd == std::string_view::npos ||
            !parseStatusLine(raw.substr(0, lineEnd), status))
        {
            LOG_WARN << "HTTP/2 stream " << streamId
                     << ": malformed serialized response, answering 500";
            status = 500;
        }
        else
        {
            const std::string_view afterLine = raw.substr(lineEnd + 2);
            splitSerializedResponse(afterLine, headerBlock, bodyView);
        }
        if (status < 200)
        {
            // A 1xx cannot be a final response; treat it as a failure.
            LOG_WARN << "HTTP/2 stream " << streamId
                     << ": interim-only response, answering 500";
            status = 500;
            headerBlock = {};
            bodyView = {};
        }

        std::vector<std::pair<std::string_view, std::string_view>> headers;
        parseHeaderLines(headerBlock, headers);
        bool chunked = false;
        std::optional<std::size_t> declaredLength;
        for (const auto &h : headers)
        {
            if (http::iequalsAscii(h.first, "transfer-encoding"))
            {
                if (containsTokenCi(h.second, "chunked"))
                {
                    chunked = true;
                }
            }
            else if (http::iequalsAscii(h.first, "content-length"))
            {
                std::size_t value = 0;
                if (parseDecimal(h.second, value))
                {
                    declaredLength = value;
                }
            }
        }

        // Reset the DATA source for this stream.
        state->responseOffset = 0;
        state->responseBodyView = {};
        state->responseBodyDecoded.clear();
        state->responseFileMode = false;
        state->responseFileRemaining = 0;
        if (state->responseFile.is_open())
        {
            state->responseFile.close();
        }

        if (state->writer->hasSendFile())
        {
            openResponseFile(state);
        }
        else if (chunked)
        {
            if (!decodeChunkedBody(bodyView, state->responseBodyDecoded))
            {
                // Lenient fallback for a raw (unframed) stream body.
                state->responseBodyDecoded.clear();
                if (!bodyView.empty())
                {
                    state->responseBodyDecoded.assign(bodyView.data(),
                                                      bodyView.size());
                }
            }
            state->responseBodyView = state->responseBodyDecoded;
        }
        else
        {
            state->responseBodyView = bodyView;
        }

        const bool bodyForbidden =
            state->isHead || status == 204 || status == 304;
        const auto maxSizeT = (std::numeric_limits<std::size_t>::max)();
        std::size_t actualBodyBytes = 0;
        if (state->responseFileMode)
        {
            actualBodyBytes =
                state->responseFileRemaining >
                        static_cast<std::uint64_t>(maxSizeT)
                    ? maxSizeT
                    : static_cast<std::size_t>(
                          state->responseFileRemaining);
        }
        else
        {
            actualBodyBytes = state->responseBodyView.size();
        }
        if (bodyForbidden)
        {
            // HEAD / 204 / 304: keep Content-Length meaningful but never
            // emit DATA.
            state->responseFileMode = false;
            state->responseFileRemaining = 0;
            state->responseBodyView = {};
            state->responseBodyDecoded.clear();
            if (state->responseFile.is_open())
            {
                state->responseFile.close();
            }
        }

        std::vector<std::pair<std::string, std::string>> fields;
        fields.reserve(headers.size() + 2);
        fields.emplace_back(":status", std::to_string(status));
        for (const auto &h : headers)
        {
            std::string name = toLowerAscii(h.first);
            if (name == "content-length" || name == "transfer-encoding" ||
                isConnectionSpecificHeader(name))
            {
                continue;
            }
            fields.emplace_back(std::move(name),
                                sanitizeFieldValue(h.second));
        }
        if (state->isHead)
        {
            const std::size_t len =
                declaredLength ? *declaredLength : actualBodyBytes;
            if (declaredLength || len > 0)
            {
                fields.emplace_back("content-length", std::to_string(len));
            }
        }
        else if (status == 304)
        {
            if (declaredLength)
            {
                fields.emplace_back("content-length",
                                    std::to_string(*declaredLength));
            }
        }
        else if (!bodyForbidden && actualBodyBytes > 0)
        {
            // The DATA payload is authoritative; a stale Content-Length
            // from the HTTP/1.1 serialization would break framing.
            fields.emplace_back("content-length",
                                std::to_string(actualBodyBytes));
        }

        auto nvs = makeNvs(fields);
        state->responded = true;
        const bool hasBody =
            state->responseFileMode || !state->responseBodyView.empty();
        nghttp2_data_provider provider{};
        const nghttp2_data_provider *providerPtr = nullptr;
        if (hasBody)
        {
            provider.source.ptr = state.get();
            provider.read_callback = &Impl::readResponseData;
            providerPtr = &provider;
        }
        const int rc = nghttp2_submit_response(
            session, streamId, nvs.data(), nvs.size(), providerPtr);
        if (rc != 0)
        {
            LOG_TRACE << "HTTP/2 nghttp2_submit_response failed on stream "
                      << streamId << ": " << rc;
            nghttp2_submit_rst_stream(
                session, NGHTTP2_FLAG_NONE, streamId, NGHTTP2_INTERNAL_ERROR);
        }
        if (state->writer->closeAfterConnection())
        {
            closeWhenStreamsDone = true;
        }
        requestFlush();
    }

    void appendPassThroughHeaders(
        std::string_view headerBlock,
        std::vector<std::pair<std::string, std::string>> &fields)
    {
        std::vector<std::pair<std::string_view, std::string_view>> headers;
        parseHeaderLines(headerBlock, headers);
        for (const auto &h : headers)
        {
            std::string name = toLowerAscii(h.first);
            if (name == "content-length" || name == "transfer-encoding" ||
                isConnectionSpecificHeader(name))
            {
                continue;
            }
            fields.emplace_back(std::move(name),
                                sanitizeFieldValue(h.second));
        }
    }

    // Applies one pseudo header to the stream request.
    void applyPseudoHeader(const std::shared_ptr<Http2StreamState> &state,
                           std::string_view name,
                           std::string_view value)
    {
        if (name == ":method")
        {
            if (state->methodSeen || value.empty())
            {
                setBadRequest(state, 400);
                return;
            }
            for (const unsigned char c : value)
            {
                if (c <= 0x20 || c >= 0x7F)
                {
                    setBadRequest(state, 400);
                    return;
                }
            }
            state->methodSeen = true;
            state->method.assign(value.data(), value.size());
            state->request.method = httpMethodFromString(value);
            state->request.methodStr = state->method;
            state->isHead =
                (state->request.method == http::HttpMethod::kHead);
            return;
        }
        if (name == ":path")
        {
            if (state->pathSeen)
            {
                setBadRequest(state, 400);
                return;
            }
            for (const unsigned char c : value)
            {
                if (c < 0x20 || c == 0x7F)
                {
                    setBadRequest(state, 400);
                    return;
                }
            }
            state->pathSeen = true;
            state->target.assign(value.data(), value.size());
            const std::size_t q = state->target.find('?');
            if (q == std::string::npos)
            {
                state->request.path = state->target;
                state->request.query = {};
            }
            else
            {
                state->request.path =
                    std::string_view(state->target.data(), q);
                state->request.query = std::string_view(
                    state->target.data() + q + 1, state->target.size() - q - 1);
            }
            state->request.rawTarget = state->target;
            return;
        }
        if (name == ":authority")
        {
            if (state->authoritySeen || value.empty())
            {
                setBadRequest(state, 400);
                return;
            }
            state->authoritySeen = true;
            state->headerStorage.emplace_back("host", std::string(value));
            auto &stored = state->headerStorage.back();
            if (!state->request.addHeader(
                    stored.first, stored.second, limits.maxHeadersCount))
            {
                setBadRequest(state, 431);
            }
            return;
        }
        if (name == ":scheme")
        {
            if (state->schemeSeen || value.empty())
            {
                setBadRequest(state, 400);
                return;
            }
            for (const unsigned char c : value)
            {
                if (c <= 0x20 || c >= 0x7F)
                {
                    setBadRequest(state, 400);
                    return;
                }
            }
            state->schemeSeen = true;
            return;
        }
        // :protocol (extended CONNECT), :status and unknown pseudo headers
        // are not valid on a server-bound request.
        setBadRequest(state, 400);
    }

    // ---- nghttp2 callbacks ------------------------------------------------

    static ssize_t sendCallback(nghttp2_session *session,
                                const std::uint8_t *data,
                                std::size_t length,
                                int flags,
                                void *userData)
    {
        (void)session;
        (void)flags;
        auto *impl = static_cast<Impl *>(userData);
        if (impl->closed || !impl->conn || !impl->conn->connected())
        {
            return NGHTTP2_ERR_WOULDBLOCK;
        }
        if (impl->conn->sendPendingBytes() > kQueuedBlockThreshold)
        {
            impl->blockedOnSend = true;
            return NGHTTP2_ERR_WOULDBLOCK;
        }
        impl->conn->send(static_cast<const void *>(data), length);
        impl->sendProgress += length;
        return static_cast<ssize_t>(length);
    }

    static int onBeginHeaders(nghttp2_session *session,
                              const nghttp2_frame *frame,
                              void *userData)
    {
        auto *impl = static_cast<Impl *>(userData);
        const std::int32_t streamId = frame->hd.stream_id;
        if (frame->hd.type != NGHTTP2_HEADERS ||
            frame->headers.cat != NGHTTP2_HCAT_REQUEST)
        {
            if (auto state = impl->findStream(streamId))
            {
                state->trailers = true;
            }
            return 0;
        }
        if (impl->peerGoawayReceived ||
            impl->streams.size() >=
                static_cast<std::size_t>(kMaxConcurrentStreams))
        {
            LOG_TRACE << "HTTP/2 refusing new stream " << streamId
                      << " (active=" << impl->streams.size() << ")";
            nghttp2_submit_rst_stream(
                session, NGHTTP2_FLAG_NONE, streamId, NGHTTP2_REFUSED_STREAM);
            return 0;
        }
        auto state = std::make_shared<Http2StreamState>();
        state->streamId = streamId;
        state->responseBuf = std::make_shared<MsgBuffer>(4096);
        state->request.keepAlive = true;
        state->request.version = kHttp2Version;
        impl->streams[streamId] = std::move(state);
        return 0;
    }

    static int onHeader(nghttp2_session *session,
                        const nghttp2_frame *frame,
                        const std::uint8_t *name,
                        std::size_t namelen,
                        const std::uint8_t *value,
                        std::size_t valuelen,
                        std::uint8_t flags,
                        void *userData)
    {
        (void)session;
        (void)flags;
        auto *impl = static_cast<Impl *>(userData);
        auto state = impl->findStream(frame->hd.stream_id);
        if (!state || state->badRequest)
        {
            return 0;
        }
        ++state->headerCount;
        state->headerBytes += namelen + valuelen + 32;
        if (state->headerCount > impl->limits.maxHeadersCount ||
            state->headerBytes > impl->limits.maxHeaderBytes)
        {
            impl->setBadRequest(state, 431);
            return 0;
        }
        if (state->trailers)
        {
            return 0;
        }
        const std::string_view nameSv(
            reinterpret_cast<const char *>(name), namelen);
        const std::string_view valueSv(
            reinterpret_cast<const char *>(value), valuelen);
        if (nameSv.empty() || !isValidFieldValue(valueSv))
        {
            impl->setBadRequest(state, 400);
            return 0;
        }
        if (nameSv[0] == ':')
        {
            if (state->regularHeaderSeen)
            {
                impl->setBadRequest(state, 400);
                return 0;
            }
            impl->applyPseudoHeader(state, nameSv, valueSv);
            return 0;
        }
        if (!isValidFieldName(nameSv))
        {
            impl->setBadRequest(state, 400);
            return 0;
        }
        state->regularHeaderSeen = true;
        if (http::iequalsAscii(nameSv, "connection") ||
            http::iequalsAscii(nameSv, "transfer-encoding") ||
            http::iequalsAscii(nameSv, "keep-alive") ||
            http::iequalsAscii(nameSv, "upgrade") ||
            http::iequalsAscii(nameSv, "proxy-connection") ||
            (http::iequalsAscii(nameSv, "te") &&
             !http::iequalsAscii(valueSv, "trailers")))
        {
            // Connection-specific fields are meaningless in HTTP/2: drop
            // them instead of failing the request.
            return 0;
        }
        if (http::iequalsAscii(nameSv, "content-length"))
        {
            std::size_t parsed = 0;
            if (!parseDecimal(valueSv, parsed))
            {
                impl->setBadRequest(state, 400);
                return 0;
            }
            if (state->hasContentLength && state->contentLength != parsed)
            {
                impl->setBadRequest(state, 400);
                return 0;
            }
            state->hasContentLength = true;
            state->contentLength = parsed;
        }
        state->headerStorage.emplace_back(std::string(nameSv),
                                          std::string(valueSv));
        auto &stored = state->headerStorage.back();
        if (!state->request.addHeader(
                stored.first, stored.second, impl->limits.maxHeadersCount))
        {
            impl->setBadRequest(state, 431);
        }
        return 0;
    }

    static int onFrameRecv(nghttp2_session *session,
                           const nghttp2_frame *frame,
                           void *userData)
    {
        (void)session;
        auto *impl = static_cast<Impl *>(userData);
        const bool endStream =
            (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0;
        if ((frame->hd.type == NGHTTP2_HEADERS ||
             frame->hd.type == NGHTTP2_DATA) &&
            frame->hd.stream_id > impl->lastStreamIdSeen)
        {
            impl->lastStreamIdSeen = frame->hd.stream_id;
        }

        if (frame->hd.type == NGHTTP2_HEADERS)
        {
            auto state = impl->findStream(frame->hd.stream_id);
            if (!state || state->dispatched)
            {
                return 0;
            }
            if (state->trailers)
            {
                if (endStream)
                {
                    impl->finishStream(state);
                }
                return 0;
            }
            state->headersDone = true;
            if (state->hasContentLength &&
                state->contentLength > impl->limits.maxBodyBytes)
            {
                impl->setBadRequest(state, 413);
            }
            if (endStream)
            {
                impl->finishStream(state);
            }
            else if (state->badRequest)
            {
                impl->respondError(state, state->errorStatus);
            }
            else
            {
                impl->maybeSendContinue(state);
            }
            return 0;
        }

        if (frame->hd.type == NGHTTP2_DATA && endStream)
        {
            if (auto state = impl->findStream(frame->hd.stream_id))
            {
                impl->finishStream(state);
            }
            return 0;
        }

        if (frame->hd.type == NGHTTP2_GOAWAY)
        {
            impl->peerGoawayReceived = true;
            LOG_TRACE << "HTTP/2 peer GOAWAY last_stream_id="
                      << frame->goaway.last_stream_id
                      << " error_code=" << frame->goaway.error_code;
            return 0;
        }
        return 0;
    }

    static int onInvalidFrameRecv(nghttp2_session *session,
                                  const nghttp2_frame *frame,
                                  int libErrorCode,
                                  void *userData)
    {
        (void)session;
        (void)userData;
        LOG_TRACE << "HTTP/2 invalid frame type "
                  << static_cast<int>(frame->hd.type) << " stream "
                  << frame->hd.stream_id << " lib_error " << libErrorCode;
        return 0;
    }

    static int onDataChunkRecv(nghttp2_session *session,
                               std::uint8_t flags,
                               std::int32_t streamId,
                               const std::uint8_t *data,
                               std::size_t len,
                               void *userData)
    {
        (void)session;
        (void)flags;
        auto *impl = static_cast<Impl *>(userData);
        auto state = impl->findStream(streamId);
        if (!state)
        {
            // nghttp2 already consumed connection-level flow-control window
            // for this DATA (auto window update is disabled): credit it back
            // or the connection window drains permanently.
            impl->connWindowPending += len;
            impl->maybeFlushWindow(nullptr, false);
            return 0;
        }
        state->windowPending += len;
        impl->connWindowPending += len;
        impl->maybeFlushWindow(state, false);

        if (state->badRequest || state->discardBody || state->dispatched)
        {
            return 0;
        }
        if (len > impl->limits.maxBodyBytes - state->bodyBytes)
        {
            impl->setBadRequest(state, 413);
            impl->respondError(state, 413);
            return 0;
        }
        if (state->hasContentLength &&
            len > state->contentLength - state->bodyBytes)
        {
            impl->setBadRequest(state, 400);
            impl->respondError(state, 400);
            return 0;
        }
        state->bodyBytes += len;
        if (len > 0)
        {
            state->body.append(reinterpret_cast<const char *>(data), len);
        }
        return 0;
    }

    static int onStreamClose(nghttp2_session *session,
                             std::int32_t streamId,
                             std::uint32_t errorCode,
                             void *userData)
    {
        (void)session;
        (void)errorCode;
        auto *impl = static_cast<Impl *>(userData);
        const auto it = impl->streams.find(streamId);
        if (it != impl->streams.end())
        {
            impl->streams.erase(it);
        }
        if (impl->closeWhenStreamsDone && impl->streams.empty())
        {
            impl->closeWhenStreamsDone = false;
            impl->shutdownAfterFlush = true;
            impl->requestFlush();
        }
        return 0;
    }

    // DATA source read callback for the response body / sendfile range.
    static ssize_t readResponseData(nghttp2_session *session,
                                    std::int32_t streamId,
                                    std::uint8_t *buf,
                                    std::size_t length,
                                    std::uint32_t *dataFlags,
                                    nghttp2_data_source *source,
                                    void *userData)
    {
        (void)session;
        (void)streamId;
        (void)userData;
        auto *state = static_cast<Http2StreamState *>(source->ptr);
        *dataFlags = NGHTTP2_DATA_FLAG_NONE;
        if (state == nullptr)
        {
            *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
            return 0;
        }
        if (state->responseFileMode)
        {
            if (state->responseFileRemaining == 0)
            {
                *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
                return 0;
            }
            const std::size_t want = static_cast<std::size_t>((std::min)(
                static_cast<std::uint64_t>(length),
                state->responseFileRemaining));
            state->responseFile.read(reinterpret_cast<char *>(buf),
                                     static_cast<std::streamsize>(want));
            const auto got =
                static_cast<std::size_t>(state->responseFile.gcount());
            state->responseFileRemaining -= got;
            if (got == 0 || state->responseFileRemaining == 0)
            {
                *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
            }
            return static_cast<ssize_t>(got);
        }
        const std::string_view body = state->responseBodyView;
        if (state->responseOffset >= body.size())
        {
            *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
            return 0;
        }
        const std::size_t n =
            (std::min)(length, body.size() - state->responseOffset);
        std::memcpy(buf, body.data() + state->responseOffset, n);
        state->responseOffset += n;
        if (state->responseOffset >= body.size())
        {
            *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
        }
        return static_cast<ssize_t>(n);
    }

    // ---- teardown ---------------------------------------------------------

    void doTeardown()
    {
        streams.clear();
        if (blockedRetryArmed)
        {
            if (conn)
            {
                conn->getLoop()->invalidateTimer(blockedTimerId);
            }
            blockedRetryArmed = false;
            blockedTimerId = InvalidTimerId;
        }
        connWindowPending = 0;
        destroySession();
    }

    void beginTeardown()
    {
        if (closed)
        {
            return;
        }
        if (recvDepth > 0 || flushing)
        {
            // A handler closed the connection from inside an nghttp2
            // callback: tearing the session down now would free it under
            // nghttp2_session_mem_recv/send. Defer to the outermost frame.
            closed = true;
            teardownPending = true;
            writePending = true;
            return;
        }
        if (session != nullptr && conn && conn->connected() &&
            !peerGoawayReceived)
        {
            // Best-effort graceful shutdown: only reaches the wire when the
            // transport is still writable.
            nghttp2_submit_goaway(session,
                                  NGHTTP2_FLAG_NONE,
                                  lastStreamIdSeen,
                                  NGHTTP2_NO_ERROR,
                                  nullptr,
                                  0);
            flushWrites(64 * 1024);
        }
        closed = true;
        doTeardown();
        // Break the connection <-> session reference cycle: bindings usually
        // keep the session in the connection context, so the session must
        // not keep the connection alive after teardown.
        conn.reset();
    }
};

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

std::shared_ptr<Http2ServerSession> Http2ServerSession::create(
    const TcpConnectionPtr &conn,
    RequestHandler handler,
    const http::HttpParserLimits &limits)
{
    if (!conn)
    {
        return nullptr;
    }
    auto sessionObj =
        std::shared_ptr<Http2ServerSession>(new Http2ServerSession());
    auto impl = std::make_shared<Impl>();
    impl->conn = conn;
    impl->handler = std::move(handler);
    impl->limits = limits;

    if (nghttp2_session_callbacks_new(&impl->callbacks) != 0)
    {
        LOG_ERROR << "HTTP/2: nghttp2_session_callbacks_new failed";
        return nullptr;
    }
    nghttp2_session_callbacks_set_send_callback(impl->callbacks,
                                                &Impl::sendCallback);
    nghttp2_session_callbacks_set_on_begin_headers_callback(
        impl->callbacks, &Impl::onBeginHeaders);
    nghttp2_session_callbacks_set_on_header_callback(impl->callbacks,
                                                     &Impl::onHeader);
    nghttp2_session_callbacks_set_on_frame_recv_callback(impl->callbacks,
                                                         &Impl::onFrameRecv);
    nghttp2_session_callbacks_set_on_invalid_frame_recv_callback(
        impl->callbacks, &Impl::onInvalidFrameRecv);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(
        impl->callbacks, &Impl::onDataChunkRecv);
    nghttp2_session_callbacks_set_on_stream_close_callback(
        impl->callbacks, &Impl::onStreamClose);

    nghttp2_option *option = nullptr;
    if (nghttp2_option_new(&option) != 0)
    {
        LOG_ERROR << "HTTP/2: nghttp2_option_new failed";
        return nullptr;
    }
    nghttp2_option_set_no_auto_window_update(option, 1);
    const int rc = nghttp2_session_server_new3(
        &impl->session, impl->callbacks, impl.get(), option, nullptr);
    nghttp2_option_del(option);
    if (rc != 0)
    {
        LOG_ERROR << "HTTP/2: nghttp2_session_server_new3 failed: " << rc;
        return nullptr;
    }
    sessionObj->impl_ = impl;

    const std::uint32_t maxHeaderList = static_cast<std::uint32_t>(
        (std::min)(impl->limits.maxHeaderBytes,
                   static_cast<std::size_t>(
                       (std::numeric_limits<std::uint32_t>::max)())));
    const nghttp2_settings_entry settings[] = {
        {NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
        {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, kMaxConcurrentStreams},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, kInitialWindowSize},
        {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, maxHeaderList},
    };
    nghttp2_submit_settings(impl->session,
                           NGHTTP2_FLAG_NONE,
                           settings,
                           sizeof(settings) / sizeof(settings[0]));
    // Enlarge the connection-level window (default 65535) to match the
    // per-stream initial window.
    nghttp2_submit_window_update(
        impl->session,
        NGHTTP2_FLAG_NONE,
        0,
        static_cast<std::int32_t>(kInitialWindowSize) - 65535);
    impl->flushWrites();
    return sessionObj;
}

void Http2ServerSession::onMessage(MsgBuffer *buf)
{
    if (buf == nullptr)
    {
        return;
    }
    auto impl = impl_;
    if (!impl || impl->closed || impl->session == nullptr)
    {
        buf->retrieveAll();
        return;
    }
    while (buf->readableBytes() > 0 && !impl->closed)
    {
        impl->recvDepth++;
        const ssize_t consumed = nghttp2_session_mem_recv(
            impl->session,
            reinterpret_cast<const std::uint8_t *>(buf->peek()),
            buf->readableBytes());
        impl->recvDepth--;
        if (consumed < 0)
        {
            LOG_ERROR << "HTTP/2: nghttp2_session_mem_recv failed: "
                      << consumed << ", closing connection";
            const std::uint32_t goawayError =
                (consumed == NGHTTP2_ERR_BAD_CLIENT_MAGIC ||
                 consumed == NGHTTP2_ERR_PROTO ||
                 consumed == NGHTTP2_ERR_INVALID_FRAME ||
                 consumed == NGHTTP2_ERR_HTTP_MESSAGING ||
                 consumed == NGHTTP2_ERR_HEADER_COMP)
                    ? NGHTTP2_PROTOCOL_ERROR
                    : NGHTTP2_INTERNAL_ERROR;
            nghttp2_submit_goaway(impl->session,
                                  NGHTTP2_FLAG_NONE,
                                  impl->lastStreamIdSeen,
                                  goawayError,
                                  nullptr,
                                  0);
            impl->flushWrites(64 * 1024);
            impl->closed = true;
            impl->doTeardown();
            buf->retrieveAll();
            if (impl->conn && impl->conn->connected())
            {
                impl->conn->shutdown();
            }
            return;
        }
        if (consumed == 0)
        {
            break;
        }
        buf->retrieve(static_cast<std::size_t>(consumed));
        if (impl->writePending ||
            (impl->session != nullptr &&
             nghttp2_session_want_write(impl->session)))
        {
            impl->flushWrites();
        }
    }
    if (impl->teardownPending ||
        (!impl->closed && impl->session != nullptr &&
         nghttp2_session_want_write(impl->session)))
    {
        impl->flushWrites();
    }
    if (!impl->closed && impl->session != nullptr &&
        !nghttp2_session_want_read(impl->session) &&
        !nghttp2_session_want_write(impl->session))
    {
        // Both directions are done (GOAWAY exchanged, all streams closed).
        if (impl->conn && impl->conn->connected())
        {
            impl->conn->shutdown();
        }
    }
}

void Http2ServerSession::onDisconnect()
{
    if (impl_)
    {
        impl_->beginTeardown();
    }
}

#else

// ---------------------------------------------------------------------------
// Fallback when the engine is built without libnghttp2.
// ---------------------------------------------------------------------------
struct Http2ServerSession::Impl
{
};

std::shared_ptr<Http2ServerSession> Http2ServerSession::create(
    const TcpConnectionPtr &conn,
    RequestHandler handler,
    const http::HttpParserLimits &limits)
{
    (void)conn;
    (void)handler;
    (void)limits;
    static std::once_flag once;
    std::call_once(once, []() {
        LOG_ERROR << "HTTP/2 engine compiled without libnghttp2 (USE_HTTP2 "
                     "undefined); HTTP/2 connections cannot be served";
    });
    return nullptr;
}

void Http2ServerSession::onMessage(MsgBuffer *buf)
{
    if (buf != nullptr)
    {
        buf->retrieveAll();
    }
}

void Http2ServerSession::onDisconnect()
{
}

#endif

Http2ServerSession::~Http2ServerSession() = default;

} // namespace http2
} // namespace ultrantor
