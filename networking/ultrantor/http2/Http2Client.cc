#include "Http2Client.h"

// ---------------------------------------------------------------------------
// HTTP/2 client engine. The nghttp2 plumbing (client session, send and
// data-source callbacks, HEADERS/DATA assembly, settings, manual
// flow-control accounting, want_read/want_write loops, GOAWAY handling)
// follows the original drogon-side engine; the drogon internals
// (HttpRequestImpl, HttpResponseImpl, HttpFileUploadRequest,
// HttpAppFrameworkImpl limits, cookie folding, pass-through streaming,
// wire/streamed-bytes accounting) are replaced by the ultrantor wire types:
//
//  * request  -> http::HttpClientRequest submitted as HEADERS + DATA.
//  * response -> http::HttpResponseView assembled per stream and handed to
//                the callback at END_STREAM (valid for the call only).
//
// Threading: nghttp2 state is loop-thread only. sendRequest() hops to the
// connection loop when called from another thread; response callbacks fire
// on the loop thread. Every entry point holds a shared Impl copy for the
// duration of the call so a callback releasing the session cannot free the
// Impl under an active nghttp2 call.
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
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#endif

namespace ultrantor
{
namespace http2
{

#ifdef USE_HTTP2

namespace
{

// ---- tuning constants -----------------------------------------------------

// Cap on informational (1xx) header blocks per stream: each block resets
// the header counters, so without a cap a malicious server could keep a
// request alive indefinitely by streaming 1xx blocks.
constexpr std::size_t kMaxInterimHeaderBlocks = 8;
constexpr std::uint32_t kInitialWindowSize = 1u << 20;
constexpr std::size_t kWindowUpdateThreshold = 32 * 1024;
constexpr std::size_t kQueuedBlockThreshold = 8 * 1024 * 1024;
constexpr double kBlockedRetryDelay = 0.01;

// ---- small helpers (shared shapes with the server engine) -----------------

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

// HTTP/2 field values (and the :method/:path/:authority built from caller
// supplied strings) must not carry CR, LF or NUL; strip instead of
// rejecting so a single bad value cannot break the whole request.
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
// `name` must already be lowercased. TE is allowed only as "trailers".
bool isConnectionSpecificHeader(std::string_view lowerName,
                                std::string_view value) noexcept
{
    if (lowerName == "te")
    {
        return !http::iequalsAscii(value, "trailers");
    }
    return lowerName == "connection" || lowerName == "keep-alive" ||
           lowerName == "proxy-connection" ||
           lowerName == "transfer-encoding" || lowerName == "upgrade" ||
           lowerName == "host";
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

// Builds nghttp2_nv entries from the field list. The nv pointers alias the
// field strings, so the caller must keep `fields` untouched until the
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

} // namespace

// ---------------------------------------------------------------------------
// Per-stream state
// ---------------------------------------------------------------------------

// Owns the request body while nghttp2 is still reading it through the data
// source callback. Kept alive by Impl::liveReqHolders (and by the stream
// state) until EOF is reported or the stream closes.
struct Http2RequestHolder
{
    std::string body;
    std::size_t offset{0};
};

struct Http2ClientStreamState
{
    std::int32_t streamId{0};
    Http2ClientSession::ResponseCallback cb;
    std::shared_ptr<Http2RequestHolder> reqHolder;

    bool isHead{false};
    bool completed{false};
    bool finalHeadersReceived{false};
    bool dataStarted{false};
    bool responseStarted{false};
    bool trailersPhase{false};
    bool blockDiscarding{false};
    bool blockFinalStatus{false};
    bool ambiguousBlock{false};
    bool inPushPromise{false};
    std::size_t headerCount{0};
    std::size_t headerBytes{0};
    std::size_t trailerCount{0};
    std::size_t trailerBytes{0};
    std::size_t interimBlockCount{0};
    std::size_t windowPending{0};

    // All storage the HttpResponseView views point into. headerStorage is
    // a deque so growing it never invalidates earlier name/value strings.
    std::string body;
    std::deque<std::pair<std::string, std::string>> headerStorage;
    std::string versionStr{"HTTP/2"};
    http::HttpResponseView response;

    TimerId timerId{InvalidTimerId};
    bool timerArmed{false};
    std::uint64_t generation{0};
};

// ---------------------------------------------------------------------------
// Session implementation
// ---------------------------------------------------------------------------
struct Http2ClientSession::Impl : public std::enable_shared_from_this<Impl>
{
    TcpConnectionPtr conn;
    EventLoop *loop{nullptr};
    http::HttpParserLimits limits;
    // Effective :scheme selector: true -> "https", false -> "http".
    bool useTls{false};

    nghttp2_session *session{nullptr};
    nghttp2_session_callbacks *callbacks{nullptr};

    // Loop-thread bookkeeping.
    bool closed{false};
    bool goawayReceived{false};
    bool goawayShutdownDone{false};
    int recvDepth{0};
    bool writePending{false};
    bool flushing{false};
    bool teardownPending{false};
    bool blockedOnSend{false};
    bool blockedRetryArmed{false};
    TimerId blockedTimerId{InvalidTimerId};
    std::size_t sendProgress{0};
    std::size_t connWindowPending{0};
    std::int32_t goawayLastStreamId{0};
    std::uint32_t serverMaxConcurrentStreams{0};
    bool serverMaxConcurrentKnown{false};
    std::uint64_t nextGeneration{0};
    std::unordered_map<std::int32_t, std::shared_ptr<Http2ClientStreamState>>
        streams;
    std::vector<std::shared_ptr<Http2RequestHolder>> liveReqHolders;

    ~Impl()
    {
        // No stream callback may fire into a dying Impl (and no user
        // callback may run from a destructor): drop the stream states
        // before nghttp2_session_del can report stream closes.
        streams.clear();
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
        liveReqHolders.clear();
    }

    std::shared_ptr<Http2ClientStreamState> findStream(std::int32_t streamId)
    {
        const auto it = streams.find(streamId);
        return it == streams.end() ? nullptr : it->second;
    }

    void releaseHolder(Http2RequestHolder *holder)
    {
        for (std::size_t i = 0; i < liveReqHolders.size(); ++i)
        {
            if (liveReqHolders[i].get() == holder)
            {
                liveReqHolders[i] = std::move(liveReqHolders.back());
                liveReqHolders.pop_back();
                break;
            }
        }
    }

    EventLoop *getLoop() const
    {
        if (loop != nullptr)
        {
            return loop;
        }
        return conn ? conn->getLoop() : nullptr;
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
        EventLoop *lp = getLoop();
        if (blockedRetryArmed || closed || lp == nullptr)
        {
            return;
        }
        blockedRetryArmed = true;
        blockedTimerId = lp->runAfter(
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

    // Drains nghttp2's pending frames (client preface first) into the
    // connection. Never re-enters itself: submissions made from inside
    // nghttp2 callbacks only set writePending, and the outermost frame of
    // this function sends them.
    void flushWrites()
    {
        if (teardownPending && !flushing && recvDepth == 0)
        {
            teardownPending = false;
            doTeardown();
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
        while (session != nullptr && nghttp2_session_want_write(session))
        {
            const std::size_t before = sendProgress;
            const int rc = nghttp2_session_send(session);
            if (rc != 0)
            {
                LOG_TRACE << "HTTP/2 client nghttp2_session_send stopped: "
                          << rc;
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
            return;
        }
        if (blockedOnSend)
        {
            armBlockedRetry();
        }
    }

    // ---- flow control -----------------------------------------------------

    // Manual window accounting (nghttp2 auto update is disabled): credit
    // consumed DATA back to the stream and connection windows in batches.
    void maybeFlushWindow(const std::shared_ptr<Http2ClientStreamState> &state,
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
                nghttp2_submit_window_update(session, NGHTTP2_FLAG_NONE, 0,
                                             inc);
                connWindowPending -= static_cast<std::size_t>(inc);
            }
        }
        requestFlush();
    }

    // ---- timers -----------------------------------------------------------

    void disarmTimer(const std::shared_ptr<Http2ClientStreamState> &state)
    {
        if (state->timerArmed)
        {
            if (EventLoop *lp = getLoop())
            {
                lp->invalidateTimer(state->timerId);
            }
            state->timerArmed = false;
            state->timerId = InvalidTimerId;
        }
    }

    void onStreamTimeout(std::int32_t streamId, std::uint64_t generation)
    {
        auto state = findStream(streamId);
        if (!state || state->completed || state->generation != generation)
        {
            return;
        }
        if (session != nullptr)
        {
            nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE, streamId,
                                      NGHTTP2_CANCEL);
        }
        completeStream(state, ClientError::kTimeout);
        requestFlush();
    }

    // ---- completion -------------------------------------------------------

    // Fires the stream callback exactly once. On kOk the response view
    // aliases the stream state storage, which the local shared_ptr keeps
    // alive for the duration of the callback.
    void completeStream(const std::shared_ptr<Http2ClientStreamState> &state,
                        ClientError err)
    {
        if (!state || state->completed)
        {
            return;
        }
        state->completed = true;
        disarmTimer(state);
        streams.erase(state->streamId);
        auto cb = std::move(state->cb);
        state->cb = nullptr;
        if (cb)
        {
            if (err == ClientError::kOk)
            {
                state->response.body = state->body;
                state->response.version = state->versionStr;
                state->response.keepAlive = true;
                cb(ClientError::kOk, &state->response);
            }
            else
            {
                cb(err, nullptr);
            }
        }
        if (goawayReceived && streams.empty() && !goawayShutdownDone &&
            recvDepth == 0 && conn && conn->connected())
        {
            goawayShutdownDone = true;
            conn->shutdown();
        }
    }

    void failBadResponse(
        const std::shared_ptr<Http2ClientStreamState> &state)
    {
        if (!state || state->completed)
        {
            return;
        }
        if (session != nullptr)
        {
            nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE,
                                      state->streamId, NGHTTP2_CANCEL);
        }
        completeStream(state, ClientError::kParseError);
    }

    // ---- request submission ------------------------------------------------

    bool canSubmit() const
    {
        if (closed || goawayReceived || session == nullptr)
        {
            return false;
        }
        if (serverMaxConcurrentKnown &&
            streams.size() >=
                static_cast<std::size_t>(serverMaxConcurrentStreams))
        {
            return false;
        }
        return true;
    }

    // Runs on the loop thread (sendRequest hops there when needed).
    void submitRequest(http::HttpClientRequest req, ResponseCallback cb)
    {
        if (EventLoop *lp = getLoop())
        {
            lp->assertInLoopThread();
        }
        const double timeoutSeconds = req.timeoutSeconds;
        if (!canSubmit() || !conn)
        {
            ClientError err = ClientError::kConnectionFailed;
            if (closed || goawayReceived)
            {
                err = ClientError::kDisconnected;
            }
            if (cb)
            {
                cb(err, nullptr);
            }
            return;
        }
        if (!conn->connected())
        {
            if (cb)
            {
                cb(ClientError::kDisconnected, nullptr);
            }
            return;
        }

        const std::string method =
            req.method.empty() ? std::string{"GET"}
                               : sanitizeFieldValue(req.method);
        if (!isValidFieldName(method))
        {
            if (cb)
            {
                cb(ClientError::kConnectionFailed, nullptr);
            }
            return;
        }
        const bool isHead = http::iequalsAscii(method, "HEAD");
        const std::string path =
            req.path.empty() ? std::string{"/"}
                             : sanitizeFieldValue(req.path);

        // :authority resolution: explicit host, then a Host header, then
        // the peer address (mirrors http::HttpClient's default host).
        std::string authority = sanitizeFieldValue(req.host);
        std::string userContentLength;
        bool hasUserContentLength = false;
        if (authority.empty())
        {
            for (const auto &h : req.headers)
            {
                if (http::iequalsAscii(h.first, "host"))
                {
                    authority = sanitizeFieldValue(h.second);
                    break;
                }
            }
        }
        if (authority.empty())
        {
            authority = sanitizeFieldValue(conn->peerAddr().toIpPort());
        }

        std::vector<std::pair<std::string, std::string>> fields;
        fields.reserve(req.headers.size() + 8);
        fields.emplace_back(":method", method);
        fields.emplace_back(":scheme", useTls ? "https" : "http");
        fields.emplace_back(":authority", authority);
        fields.emplace_back(":path", path);

        for (const auto &h : req.headers)
        {
            if (h.first.empty() || h.first[0] == ':')
            {
                continue;
            }
            std::string name = toLowerAscii(h.first);
            if (!isValidFieldName(name))
            {
                continue;
            }
            std::string value = sanitizeFieldValue(h.second);
            if (name == "content-length")
            {
                if (!hasUserContentLength)
                {
                    hasUserContentLength = true;
                    userContentLength = value;
                }
                continue;
            }
            if (isConnectionSpecificHeader(name, value))
            {
                continue; // includes "host", already sent as :authority
            }
            fields.emplace_back(std::move(name), std::move(value));
        }

        // The in-memory body is authoritative for Content-Length. With an
        // empty body a caller-supplied Content-Length is forwarded
        // verbatim (e.g. describing a would-be HEAD body), as the original
        // engine did.
        if (!req.body.empty())
        {
            fields.emplace_back("content-length",
                                std::to_string(req.body.size()));
        }
        else if (hasUserContentLength)
        {
            std::size_t parsed = 0;
            if (parseDecimal(userContentLength, parsed))
            {
                fields.emplace_back("content-length",
                                    std::move(userContentLength));
            }
        }

        std::shared_ptr<Http2RequestHolder> holder;
        if (!req.body.empty())
        {
            holder = std::make_shared<Http2RequestHolder>();
            holder->body = std::move(req.body);
        }

        auto nvs = makeNvs(fields);
        nghttp2_data_provider provider{};
        const nghttp2_data_provider *providerPtr = nullptr;
        if (holder)
        {
            provider.source.ptr = holder.get();
            provider.read_callback = &Impl::readRequestData;
            providerPtr = &provider;
        }
        const std::int32_t streamId = nghttp2_submit_request(
            session, nullptr, nvs.data(), nvs.size(), providerPtr, nullptr);
        if (streamId < 0)
        {
            LOG_TRACE << "HTTP/2 client nghttp2_submit_request failed: "
                      << streamId;
            if (cb)
            {
                cb(ClientError::kConnectionFailed, nullptr);
            }
            return;
        }

        auto state = std::make_shared<Http2ClientStreamState>();
        state->streamId = streamId;
        state->cb = std::move(cb);
        state->isHead = isHead;
        if (holder)
        {
            state->reqHolder = holder;
            liveReqHolders.push_back(std::move(holder));
        }
        streams.emplace(streamId, state);

        if (timeoutSeconds > 0.0)
        {
            if (EventLoop *lp = getLoop())
            {
                const std::uint64_t generation = ++nextGeneration;
                state->generation = generation;
                state->timerId = lp->runAfter(
                    timeoutSeconds,
                    [weakSelf = weak_from_this(), streamId, generation]() {
                        if (auto impl = weakSelf.lock())
                        {
                            impl->onStreamTimeout(streamId, generation);
                        }
                    });
                state->timerArmed = true;
            }
        }
        requestFlush();
    }

    // DATA source read callback for the request body.
    static ssize_t readRequestData(nghttp2_session *session,
                                   std::int32_t streamId,
                                   std::uint8_t *buf,
                                   std::size_t length,
                                   std::uint32_t *dataFlags,
                                   nghttp2_data_source *source,
                                   void *userData)
    {
        (void)session;
        (void)streamId;
        auto *impl = static_cast<Impl *>(userData);
        auto *holder =
            source != nullptr ? static_cast<Http2RequestHolder *>(source->ptr)
                              : nullptr;
        *dataFlags = NGHTTP2_DATA_FLAG_NONE;
        if (holder == nullptr)
        {
            *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
            return 0;
        }
        if (holder->offset >= holder->body.size())
        {
            *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
            if (impl != nullptr)
            {
                impl->releaseHolder(holder);
            }
            return 0;
        }
        const std::size_t n =
            (std::min)(length, holder->body.size() - holder->offset);
        std::memcpy(buf, holder->body.data() + holder->offset, n);
        holder->offset += n;
        if (holder->offset >= holder->body.size())
        {
            *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
            if (impl != nullptr)
            {
                impl->releaseHolder(holder);
            }
        }
        return static_cast<ssize_t>(n);
    }

    // ---- nghttp2 callbacks -------------------------------------------------

    static ssize_t sendCallback(nghttp2_session *session,
                                const std::uint8_t *data,
                                std::size_t length,
                                int flags,
                                void *userData)
    {
        (void)session;
        (void)flags;
        auto *impl = static_cast<Impl *>(userData);
        if (impl == nullptr || impl->closed || !impl->conn ||
            !impl->conn->connected())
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
        (void)session;
        auto *impl = static_cast<Impl *>(userData);
        if (frame->hd.type == NGHTTP2_PUSH_PROMISE)
        {
            // Push is disabled via SETTINGS; swallow anything unsolicited
            // so its header block is never mistaken for a response.
            if (auto state = impl->findStream(frame->hd.stream_id))
            {
                state->inPushPromise = true;
            }
            return 0;
        }
        if (frame->hd.type != NGHTTP2_HEADERS)
        {
            return 0;
        }
        auto state = impl->findStream(frame->hd.stream_id);
        if (!state || state->completed)
        {
            return 0;
        }
        state->blockDiscarding = false;
        state->blockFinalStatus = false;
        if (frame->headers.cat == NGHTTP2_HCAT_HEADERS)
        {
            // Trailers (or an ambiguous block resolved by its first
            // non-:status field in onHeader).
            state->ambiguousBlock = true;
        }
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
        if (!state || state->completed || state->inPushPromise)
        {
            return 0;
        }
        const std::string_view nameSv(
            reinterpret_cast<const char *>(name), namelen);
        const std::string_view valueSv(
            reinterpret_cast<const char *>(value), valuelen);

        if (state->ambiguousBlock && nameSv != ":status" &&
            !state->blockDiscarding && !state->blockFinalStatus)
        {
            state->ambiguousBlock = false;
            state->trailersPhase = true;
        }

        if (state->trailersPhase)
        {
            ++state->trailerCount;
            state->trailerBytes += namelen + valuelen + 4;
            if (state->trailerCount > impl->limits.maxHeadersCount ||
                state->trailerBytes > impl->limits.maxHeaderBytes)
            {
                impl->failBadResponse(state);
                return 0;
            }
            if (!nameSv.empty() && nameSv[0] == ':')
            {
                return 0;
            }
            // No trailer field exists on HttpResponseView; expose trailers
            // as prefixed regular headers (as the original engine did).
            // Duplicate trailer names stay separate entries: the stored
            // strings must never be mutated once a view points into them.
            state->headerStorage.emplace_back(
                "x-h2-trailer-" + std::string(nameSv), std::string(valueSv));
            auto &stored = state->headerStorage.back();
            state->response.addHeader(
                stored.first, stored.second,
                (std::numeric_limits<std::size_t>::max)());
            return 0;
        }

        ++state->headerCount;
        state->headerBytes += namelen + valuelen + 4;
        if (state->headerCount > impl->limits.maxHeadersCount ||
            state->headerBytes > impl->limits.maxHeaderBytes)
        {
            impl->failBadResponse(state);
            return 0;
        }

        if (nameSv == ":status")
        {
            if (state->blockFinalStatus)
            {
                impl->failBadResponse(state);
                return 0;
            }
            int code = 0;
            const auto *begin = valueSv.data();
            const auto *end = begin + valueSv.size();
            const auto parsed = std::from_chars(begin, end, code);
            if (parsed.ec != std::errc() || parsed.ptr != end || code < 100 ||
                code > 599)
            {
                impl->failBadResponse(state);
                return 0;
            }
            if (code >= 100 && code < 200 && code != 101)
            {
                state->blockDiscarding = true;
                return 0;
            }
            if (code == 101 || state->dataStarted || state->trailersPhase)
            {
                impl->failBadResponse(state);
                return 0;
            }
            state->blockFinalStatus = true;
            state->blockDiscarding = false;
            state->responseStarted = true;
            state->response.statusCode = code;
            return 0;
        }
        if (!nameSv.empty() && nameSv[0] == ':')
        {
            return 0;
        }
        if (state->blockDiscarding)
        {
            return 0;
        }
        if (isConnectionSpecificHeader(toLowerAscii(nameSv), valueSv))
        {
            return 0;
        }
        if (http::iequalsAscii(nameSv, "content-length"))
        {
            std::size_t parsed = 0;
            if (!parseDecimal(valueSv, parsed))
            {
                impl->failBadResponse(state);
                return 0;
            }
            if (state->response.hasContentLength &&
                state->response.contentLength != parsed)
            {
                impl->failBadResponse(state);
                return 0;
            }
            state->response.hasContentLength = true;
            state->response.contentLength = parsed;
        }
        state->headerStorage.emplace_back(std::string(nameSv),
                                          std::string(valueSv));
        auto &stored = state->headerStorage.back();
        if (!state->response.addHeader(stored.first, stored.second,
                                       impl->limits.maxHeadersCount))
        {
            impl->failBadResponse(state);
        }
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
            // nghttp2 already consumed connection-level flow-control
            // window for this DATA (auto window update is disabled):
            // credit it back or the connection window drains permanently.
            impl->connWindowPending += len;
            impl->maybeFlushWindow(nullptr, false);
            return 0;
        }
        state->windowPending += len;
        impl->connWindowPending += len;
        impl->maybeFlushWindow(state, false);
        if (state->completed)
        {
            return 0;
        }
        if (!state->finalHeadersReceived)
        {
            impl->failBadResponse(state);
            return 0;
        }
        state->dataStarted = true;
        if (state->isHead ||
            http::statusCodeForbidsBody(state->response.statusCode))
        {
            return 0;
        }
        if (len > impl->limits.maxBodyBytes - state->body.size())
        {
            impl->failBadResponse(state);
            return 0;
        }
        if (len > 0)
        {
            state->body.append(reinterpret_cast<const char *>(data), len);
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

        if (frame->hd.type == NGHTTP2_PUSH_PROMISE)
        {
            if (auto state = impl->findStream(frame->hd.stream_id))
            {
                state->inPushPromise = false;
            }
            return 0;
        }

        if (frame->hd.type == NGHTTP2_HEADERS)
        {
            auto state = impl->findStream(frame->hd.stream_id);
            if (!state || state->completed)
            {
                return 0;
            }
            if (state->blockFinalStatus)
            {
                state->finalHeadersReceived = true;
            }
            const bool wasInterim = state->blockDiscarding;
            if (wasInterim &&
                ++state->interimBlockCount > kMaxInterimHeaderBlocks)
            {
                impl->failBadResponse(state);
                return 0;
            }
            state->blockFinalStatus = false;
            state->blockDiscarding = false;
            state->ambiguousBlock = false;
            if (wasInterim && !endStream)
            {
                state->headerCount = 0;
                state->headerBytes = 0;
            }
            if (endStream)
            {
                impl->completeStream(
                    state, state->finalHeadersReceived
                               ? ClientError::kOk
                               : ClientError::kParseError);
            }
            return 0;
        }

        if (frame->hd.type == NGHTTP2_DATA && endStream)
        {
            if (auto state = impl->findStream(frame->hd.stream_id);
                state && !state->completed)
            {
                impl->completeStream(
                    state, state->finalHeadersReceived
                               ? ClientError::kOk
                               : ClientError::kParseError);
            }
            return 0;
        }

        if (frame->hd.type == NGHTTP2_SETTINGS)
        {
            if ((frame->settings.hd.flags & NGHTTP2_FLAG_ACK) == 0)
            {
                for (std::size_t i = 0; i < frame->settings.niv; ++i)
                {
                    if (frame->settings.iv[i].settings_id ==
                        NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS)
                    {
                        impl->serverMaxConcurrentStreams =
                            frame->settings.iv[i].value;
                        impl->serverMaxConcurrentKnown = true;
                    }
                }
            }
            return 0;
        }

        if (frame->hd.type == NGHTTP2_GOAWAY)
        {
            const std::int32_t lastStreamId = frame->goaway.last_stream_id;
            impl->goawayReceived = true;
            impl->goawayLastStreamId = lastStreamId;
            LOG_TRACE << "HTTP/2 client GOAWAY last_stream_id="
                      << lastStreamId
                      << " error_code=" << frame->goaway.error_code;
            std::vector<std::shared_ptr<Http2ClientStreamState>> refused;
            for (auto &kv : impl->streams)
            {
                if (kv.first > lastStreamId && !kv.second->completed)
                {
                    refused.push_back(kv.second);
                }
            }
            for (auto &state : refused)
            {
                impl->completeStream(state, ClientError::kDisconnected);
            }
            impl->requestFlush();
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
        LOG_TRACE << "HTTP/2 client invalid frame type "
                  << static_cast<int>(frame->hd.type) << " stream "
                  << frame->hd.stream_id << " lib_error " << libErrorCode;
        return 0;
    }

    static int onStreamClose(nghttp2_session *session,
                             std::int32_t streamId,
                             std::uint32_t errorCode,
                             void *userData)
    {
        (void)session;
        auto *impl = static_cast<Impl *>(userData);
        auto state = impl->findStream(streamId);
        if (!state || state->completed)
        {
            return 0;
        }
        if (state->reqHolder)
        {
            impl->releaseHolder(state->reqHolder.get());
        }
        ClientError result;
        if (errorCode == NGHTTP2_NO_ERROR)
        {
            result = state->finalHeadersReceived ? ClientError::kOk
                                                 : ClientError::kParseError;
        }
        else if (errorCode == NGHTTP2_REFUSED_STREAM)
        {
            result = ClientError::kDisconnected;
        }
        else
        {
            result = state->responseStarted ? ClientError::kParseError
                                            : ClientError::kDisconnected;
        }
        impl->completeStream(state, result);
        return 0;
    }

    // ---- teardown ----------------------------------------------------------

    void doTeardown()
    {
        std::vector<std::shared_ptr<Http2ClientStreamState>> states;
        states.reserve(streams.size());
        for (auto &kv : streams)
        {
            states.push_back(kv.second);
        }
        streams.clear();
        for (auto &state : states)
        {
            disarmTimer(state);
            state->completed = true;
        }
        if (blockedRetryArmed)
        {
            if (EventLoop *lp = getLoop())
            {
                lp->invalidateTimer(blockedTimerId);
            }
            blockedRetryArmed = false;
            blockedTimerId = InvalidTimerId;
        }
        connWindowPending = 0;
        // Destroy the nghttp2 session before invoking callbacks: the
        // stream map is already clear (nghttp2_session_del may report
        // stream closes into it harmlessly), and reentrant sendRequest()
        // calls observe the closed session and fail cleanly.
        destroySession();
        for (auto &state : states)
        {
            auto cb = std::move(state->cb);
            state->cb = nullptr;
            if (cb)
            {
                cb(ClientError::kDisconnected, nullptr);
            }
        }
        // Break the connection <-> session reference cycle: bindings
        // usually keep the session in the connection context, so the
        // session must not keep the connection alive after teardown.
        conn.reset();
    }

    void beginTeardown()
    {
        if (closed)
        {
            return;
        }
        if (recvDepth > 0 || flushing)
        {
            // A response callback closed the connection from inside an
            // nghttp2 callback: tearing the session down now would free
            // it under nghttp2_session_mem_recv/send. Defer to the
            // outermost frame (see flushWrites).
            closed = true;
            teardownPending = true;
            writePending = true;
            return;
        }
        closed = true;
        doTeardown();
    }
};

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

std::shared_ptr<Http2ClientSession> Http2ClientSession::create(
    const TcpConnectionPtr &conn,
    const http::HttpParserLimits &limits,
    bool useTls)
{
    if (!conn)
    {
        return nullptr;
    }
    auto sessionObj =
        std::shared_ptr<Http2ClientSession>(new Http2ClientSession());
    auto impl = std::make_shared<Impl>();
    impl->conn = conn;
    impl->loop = conn->getLoop();
    impl->limits = limits;
    impl->useTls = useTls || conn->isSSLConnection();

    if (nghttp2_session_callbacks_new(&impl->callbacks) != 0)
    {
        LOG_ERROR << "HTTP/2 client: nghttp2_session_callbacks_new failed";
        return nullptr;
    }
    nghttp2_session_callbacks_set_send_callback(impl->callbacks,
                                                &Impl::sendCallback);
    nghttp2_session_callbacks_set_on_begin_headers_callback(
        impl->callbacks, &Impl::onBeginHeaders);
    nghttp2_session_callbacks_set_on_header_callback(impl->callbacks,
                                                     &Impl::onHeader);
    nghttp2_session_callbacks_set_on_frame_recv_callback(
        impl->callbacks, &Impl::onFrameRecv);
    nghttp2_session_callbacks_set_on_invalid_frame_recv_callback(
        impl->callbacks, &Impl::onInvalidFrameRecv);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(
        impl->callbacks, &Impl::onDataChunkRecv);
    nghttp2_session_callbacks_set_on_stream_close_callback(
        impl->callbacks, &Impl::onStreamClose);

    nghttp2_option *option = nullptr;
    if (nghttp2_option_new(&option) != 0)
    {
        LOG_ERROR << "HTTP/2 client: nghttp2_option_new failed";
        return nullptr;
    }
    nghttp2_option_set_no_auto_window_update(option, 1);
    const int rc = nghttp2_session_client_new3(
        &impl->session, impl->callbacks, impl.get(), option, nullptr);
    nghttp2_option_del(option);
    if (rc != 0)
    {
        LOG_ERROR << "HTTP/2 client: nghttp2_session_client_new3 failed: "
                  << rc;
        return nullptr;
    }
    sessionObj->impl_ = impl;

    const std::uint32_t maxHeaderList =
        limits.maxHeaderBytes > 0
            ? static_cast<std::uint32_t>((std::min)(
                  limits.maxHeaderBytes,
                  static_cast<std::size_t>(
                      (std::numeric_limits<std::uint32_t>::max)())))
            : (std::numeric_limits<std::uint32_t>::max)();
    const nghttp2_settings_entry settings[] = {
        {NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, kInitialWindowSize},
        {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, maxHeaderList},
    };
    nghttp2_submit_settings(impl->session,
                            NGHTTP2_FLAG_NONE,
                            settings,
                            sizeof(settings) / sizeof(settings[0]));
    nghttp2_submit_window_update(impl->session,
                                 NGHTTP2_FLAG_NONE,
                                 0,
                                 static_cast<std::int32_t>(kInitialWindowSize));
    // Emits the client preface (plus SETTINGS and WINDOW_UPDATE) now; if
    // the transport cannot take it yet sendCallback reports WOULDBLOCK and
    // the first sendRequest()/onMessage() flush retries.
    impl->flushWrites();
    return sessionObj;
}

void Http2ClientSession::onMessage(MsgBuffer *buf)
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
    while (buf->readableBytes() > 0 && !impl->closed && impl->session != nullptr)
    {
        impl->recvDepth++;
        const ssize_t consumed = nghttp2_session_mem_recv(
            impl->session,
            reinterpret_cast<const std::uint8_t *>(buf->peek()),
            buf->readableBytes());
        impl->recvDepth--;
        if (consumed < 0)
        {
            LOG_ERROR << "HTTP/2 client: nghttp2_session_mem_recv failed: "
                      << consumed << ", closing connection";
            // Fail every in-flight stream now instead of waiting for the
            // TCP close callback (which a black-holing peer can delay
            // indefinitely); doTeardown also disarms the timers.
            auto connPtr = impl->conn;
            impl->closed = true;
            impl->doTeardown();
            buf->retrieveAll();
            if (connPtr && connPtr->connected())
            {
                connPtr->shutdown();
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
    if (!impl->closed && impl->session != nullptr && impl->goawayReceived &&
        impl->streams.empty() && !impl->goawayShutdownDone && impl->conn &&
        impl->conn->connected())
    {
        impl->goawayShutdownDone = true;
        impl->conn->shutdown();
    }
}

void Http2ClientSession::onDisconnect()
{
    auto impl = impl_;
    if (impl)
    {
        impl->beginTeardown();
    }
}

void Http2ClientSession::sendRequest(http::HttpClientRequest req,
                                     ResponseCallback cb)
{
    auto impl = impl_;
    if (!impl)
    {
        if (cb)
        {
            cb(ClientError::kConnectionFailed, nullptr);
        }
        return;
    }
    EventLoop *lp = impl->getLoop();
    if (lp != nullptr && !lp->isInLoopThread())
    {
        // The Impl copy alone keeps everything the queued task needs
        // alive; the session object itself may be released meanwhile.
        lp->queueInLoop([impl,
                         r = std::move(req),
                         c = std::move(cb)]() mutable {
            impl->submitRequest(std::move(r), std::move(c));
        });
        return;
    }
    impl->submitRequest(std::move(req), std::move(cb));
}

#else

// ---------------------------------------------------------------------------
// Fallback when the engine is built without libnghttp2.
// ---------------------------------------------------------------------------
struct Http2ClientSession::Impl
{
};

std::shared_ptr<Http2ClientSession> Http2ClientSession::create(
    const TcpConnectionPtr &conn,
    const http::HttpParserLimits &limits,
    bool useTls)
{
    (void)conn;
    (void)limits;
    (void)useTls;
    static std::once_flag once;
    std::call_once(once, []() {
        LOG_ERROR << "HTTP/2 client engine compiled without libnghttp2 "
                     "(USE_HTTP2 undefined); HTTP/2 connections cannot be "
                     "opened";
    });
    return nullptr;
}

void Http2ClientSession::onMessage(MsgBuffer *buf)
{
    if (buf != nullptr)
    {
        buf->retrieveAll();
    }
}

void Http2ClientSession::onDisconnect()
{
}

void Http2ClientSession::sendRequest(http::HttpClientRequest req,
                                     ResponseCallback cb)
{
    (void)req;
    if (cb)
    {
        cb(ClientError::kConnectionFailed, nullptr);
    }
}

#endif

Http2ClientSession::~Http2ClientSession() = default;

} // namespace http2
} // namespace ultrantor
