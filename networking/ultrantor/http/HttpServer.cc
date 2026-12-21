#include <ultrantor/http/HttpServer.h>
#include <ultrantor/http/PicoScan.h>
#ifdef USE_HTTP2
#include <ultrantor/http2/Http2Server.h>
#endif
#include <charconv>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <vector>

namespace ultrantor
{
namespace http
{
namespace
{

constexpr std::string_view fastStatusLine(int code) noexcept
{
    switch (code)
    {
        case 100:
            return "HTTP/1.1 100 Continue\r\n";
        case 101:
            return "HTTP/1.1 101 Switching Protocols\r\n";
        case 200:
            return "HTTP/1.1 200 OK\r\n";
        case 201:
            return "HTTP/1.1 201 Created\r\n";
        case 202:
            return "HTTP/1.1 202 Accepted\r\n";
        case 204:
            return "HTTP/1.1 204 No Content\r\n";
        case 206:
            return "HTTP/1.1 206 Partial Content\r\n";
        case 301:
            return "HTTP/1.1 301 Moved Permanently\r\n";
        case 302:
            return "HTTP/1.1 302 Found\r\n";
        case 304:
            return "HTTP/1.1 304 Not Modified\r\n";
        case 307:
            return "HTTP/1.1 307 Temporary Redirect\r\n";
        case 308:
            return "HTTP/1.1 308 Permanent Redirect\r\n";
        case 400:
            return "HTTP/1.1 400 Bad Request\r\n";
        case 401:
            return "HTTP/1.1 401 Unauthorized\r\n";
        case 403:
            return "HTTP/1.1 403 Forbidden\r\n";
        case 404:
            return "HTTP/1.1 404 Not Found\r\n";
        case 405:
            return "HTTP/1.1 405 Method Not Allowed\r\n";
        case 408:
            return "HTTP/1.1 408 Request Timeout\r\n";
        case 409:
            return "HTTP/1.1 409 Conflict\r\n";
        case 413:
            return "HTTP/1.1 413 Payload Too Large\r\n";
        case 415:
            return "HTTP/1.1 415 Unsupported Media Type\r\n";
        case 422:
            return "HTTP/1.1 422 Unprocessable Entity\r\n";
        case 429:
            return "HTTP/1.1 429 Too Many Requests\r\n";
        case 500:
            return "HTTP/1.1 500 Internal Server Error\r\n";
        case 501:
            return "HTTP/1.1 501 Not Implemented\r\n";
        case 502:
            return "HTTP/1.1 502 Bad Gateway\r\n";
        case 503:
            return "HTTP/1.1 503 Service Unavailable\r\n";
        case 504:
            return "HTTP/1.1 504 Gateway Timeout\r\n";
        default:
            return {};
    }
}

std::string_view cachedHttpDateHeader() noexcept
{
    struct Cache
    {
        std::time_t lastSec{0};
        char buf[40]{};
        std::size_t len{0};
    };
    static constexpr const char kDays[7][4] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static constexpr const char kMonths[12][4] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    static constexpr char kDigits[201] =
        "0001020304050607080910111213141516171819"
        "2021222324252627282930313233343536373839"
        "4041424344454647484950515253545556575859"
        "6061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";

    thread_local Cache cache;
    const std::time_t now = std::time(nullptr);
    if (now != cache.lastSec || cache.len == 0)
    {
        cache.lastSec = now;
        std::tm tmUtc{};
#ifdef _WIN32
        gmtime_s(&tmUtc, &now);
#else
        gmtime_r(&now, &tmUtc);
#endif
        const int wday =
            (tmUtc.tm_wday >= 0 && tmUtc.tm_wday < 7) ? tmUtc.tm_wday : 0;
        const int mon =
            (tmUtc.tm_mon >= 0 && tmUtc.tm_mon < 12) ? tmUtc.tm_mon : 0;
        const int mday =
            (tmUtc.tm_mday >= 1 && tmUtc.tm_mday <= 31) ? tmUtc.tm_mday : 1;
        const int year = tmUtc.tm_year + 1900;
        const int hour =
            (tmUtc.tm_hour >= 0 && tmUtc.tm_hour <= 23) ? tmUtc.tm_hour : 0;
        const int min =
            (tmUtc.tm_min >= 0 && tmUtc.tm_min <= 59) ? tmUtc.tm_min : 0;
        const int sec =
            (tmUtc.tm_sec >= 0 && tmUtc.tm_sec <= 60) ? tmUtc.tm_sec : 0;

        char *b = cache.buf;
        std::memcpy(b, "Date: ", 6);
        std::memcpy(b + 6, kDays[wday], 3);
        b[9] = ',';
        b[10] = ' ';
        std::memcpy(b + 11, kDigits + mday * 2, 2);
        b[13] = ' ';
        std::memcpy(b + 14, kMonths[mon], 3);
        b[17] = ' ';
        const int yClamped = (year >= 0 && year <= 9999) ? year : 1970;
        std::memcpy(b + 18, kDigits + (yClamped / 100) * 2, 2);
        std::memcpy(b + 20, kDigits + (yClamped % 100) * 2, 2);
        b[22] = ' ';
        std::memcpy(b + 23, kDigits + hour * 2, 2);
        b[25] = ':';
        std::memcpy(b + 26, kDigits + min * 2, 2);
        b[28] = ':';
        std::memcpy(b + 29, kDigits + (sec < 60 ? sec : 59) * 2, 2);
        std::memcpy(b + 31, " GMT\r\n", 6);
        cache.len = 37;
    }
    return std::string_view(cache.buf, cache.len);
}

inline void appendUint(MsgBuffer &buf, std::size_t val)
{
    char tmp[32];
    auto res = std::to_chars(tmp, tmp + sizeof(tmp), val);
    buf.append(tmp, static_cast<std::size_t>(res.ptr - tmp));
}

// Pause reading from a peer once this many bytes are queued for writing; the
// write-complete callback resumes. This bounds userspace buffering per
// connection instead of letting it grow to the 16 MiB hard cap.
constexpr std::size_t kWriteHighWaterMarkBytes = 256 * 1024;

// Bodies in (kMinDeferredBodyBytes, kMaxDeferredBodyBytes) take the deferred
// sendv path (header buffer + payload slice, at most one copy). Tiny bodies
// (<= 1024 B, e.g. /hello, /json, small REST responses) are coalesced right
// into outBuf_ so single responses skip writev iovec setup and pipelined
// requests flush together in one send(). Larger bodies (>= 32 KiB) keep the
// contiguous path.
constexpr std::size_t kMinDeferredBodyBytes = 1024;
constexpr std::size_t kMaxDeferredBodyBytes = 32 * 1024;
constexpr std::size_t kOutBufShrinkBytes = 16 * 1024;
constexpr std::size_t kMaxPooledConnContexts = 256;

// True if sv contains CR, LF or NUL - characters that would allow
// response splitting if they reached an outbound header field.
inline bool hasHeaderCtl(std::string_view sv) noexcept
{
    return scan::hasCrLfOrNul(sv.data(), sv.size());
}

// Appends sv to buf, stripping CR/LF/NUL directly into buf only when needed
// (the common clean path stays zero-alloc).
void appendHeaderSafe(MsgBuffer &buf, std::string_view sv)
{
    if (!hasHeaderCtl(sv))
    {
        buf.append(sv);
        return;
    }
    buf.ensureWritableBytes(sv.size());
    char *dst = buf.beginWrite();
    std::size_t written = 0;
    for (const char c : sv)
    {
        if (c != '\r' && c != '\n' && c != '\0')
            dst[written++] = c;
    }
    buf.hasWritten(written);
}

}

void HttpResponseWriter::writeStatus(int statusCode, std::string_view reason)
{
    if (statusWritten_)
        return;
    statusWritten_ = true;
    if (reason.empty() && !http10_)
    {
        const auto fast = fastStatusLine(statusCode);
        if (!fast.empty())
        {
            outBuf_.append(fast);
            return;
        }
        reason = "OK";
    }
    outBuf_.append(http10_ ? "HTTP/1.0 " : "HTTP/1.1 ", 9);
    appendUint(outBuf_, static_cast<std::size_t>(statusCode));
    outBuf_.append(" ", 1);
    appendHeaderSafe(outBuf_, reason);
    outBuf_.append("\r\n", 2);
}

void HttpResponseWriter::ensureStatusWritten(int defaultCode)
{
    if (!statusWritten_)
    {
        writeStatus(defaultCode);
    }
}

void HttpResponseWriter::notifySent()
{
    if (onSent_)
    {
        // Fires exactly once; clearing first makes a late second send() a
        // no-op for the hook even if it (incorrectly) tries to notify again.
        auto hook = std::move(onSent_);
        onSent_ = nullptr;
        hook(upgraded_);
    }
}

void HttpResponseWriter::sendInterim(int statusCode, std::string_view reason)
{
    if (sent_)
        return;
    if (reason.empty())
    {
        const auto fast = fastStatusLine(statusCode);
        if (!fast.empty())
        {
            outBuf_.append(fast);
            outBuf_.append("\r\n", 2);
            return;
        }
        reason = "Continue";
    }
    outBuf_.append("HTTP/1.1 ", 9);
    appendUint(outBuf_, static_cast<std::size_t>(statusCode));
    outBuf_.append(" ", 1);
    appendHeaderSafe(outBuf_, reason);
    outBuf_.append("\r\n\r\n", 4);
}

bool HttpResponseWriter::enableChunkedEncoding()
{
    if (sent_ || chunkedEncoding_)
        return false;
    ensureStatusWritten(200);
    outBuf_.append("Transfer-Encoding: chunked\r\n", 28);
    if (keepAlive_)
    {
        outBuf_.append("Connection: keep-alive\r\n", 24);
    }
    else
    {
        outBuf_.append("Connection: close\r\n", 19);
    }
    outBuf_.append("\r\n", 2);
    chunkedEncoding_ = true;
    return true;
}

bool HttpResponseWriter::sendChunk(std::string_view chunk)
{
    if (!chunkedEncoding_ || chunkedFinished_ || sent_)
        return false;
    if (chunk.empty() || headMethod_)
        return true;
    char tmp[32];
    auto res = std::to_chars(tmp, tmp + sizeof(tmp), chunk.size(), 16);
    outBuf_.append(tmp, static_cast<std::size_t>(res.ptr - tmp));
    outBuf_.append("\r\n", 2);
    outBuf_.append(chunk);
    outBuf_.append("\r\n", 2);
    return true;
}

bool HttpResponseWriter::finishChunked()
{
    if (!chunkedEncoding_ || chunkedFinished_)
        return false;
    outBuf_.append("0\r\n\r\n", 5);
    chunkedFinished_ = true;
    sent_ = true;
    notifySent();
    return true;
}

void HttpResponseWriter::addHeader(std::string_view name,
                                   std::string_view value)
{
    ensureStatusWritten(200);
    appendHeaderSafe(outBuf_, name);
    outBuf_.append(": ", 2);
    appendHeaderSafe(outBuf_, value);
    outBuf_.append("\r\n", 2);
}

void HttpResponseWriter::send(std::string_view body)
{
    if (sent_)
        return;
    if (chunkedEncoding_)
    {
        // Single-chunk send in chunked mode (deferBody_ does not apply:
        // framing must be contiguous in outBuf_).
        (void)sendChunk(body);
        (void)finishChunked();
        return;
    }
    sent_ = true;
    ensureStatusWritten(200);
    const bool coalesceSmall =
        !headMethod_ && body.size() <= kMinDeferredBodyBytes;
    const std::size_t reserveBytes =
        72 + (coalesceSmall ? body.size() : 0);
    outBuf_.ensureWritableBytes(reserveBytes);
    char *dst = outBuf_.beginWrite();
    std::memcpy(dst, "Content-Length: ", 16);
    auto res = std::to_chars(dst + 16, dst + 40, body.size());
    std::size_t pos = static_cast<std::size_t>(res.ptr - dst);
    if (keepAlive_)
    {
        std::memcpy(dst + pos, "\r\nConnection: keep-alive\r\n\r\n", 28);
        pos += 28;
    }
    else
    {
        std::memcpy(dst + pos, "\r\nConnection: close\r\n\r\n", 23);
        pos += 23;
    }
    // HEAD: Content-Length above already carries the would-be body size;
    // no body bytes follow (and nothing is deferred for sendv).
    if (headMethod_)
    {
        outBuf_.hasWritten(pos);
        notifySent();
        return;
    }
    if (coalesceSmall)
    {
        if (!body.empty())
        {
            std::memcpy(dst + pos, body.data(), body.size());
            pos += body.size();
        }
        outBuf_.hasWritten(pos);
    }
    else if (deferBody_ && body.size() < kMaxDeferredBodyBytes)
    {
        outBuf_.hasWritten(pos);
        // The caller (HttpServer::onMessage) sends the payload via sendv
        // next to the header buffer, so it is copied at most once instead
        // of once into outBuf_ and again into the write queue.
        bodyView_ = body;
        hasBodyView_ = true;
    }
    else
    {
        outBuf_.hasWritten(pos);
        if (!body.empty())
            outBuf_.append(body);
    }
    notifySent();
}

void HttpResponseWriter::send(int statusCode,
                              std::string_view contentType,
                              std::string_view body)
{
    if (sent_)
        return;
    if (!statusWritten_ && !chunkedEncoding_ &&
        contentType.size() <= 128 && !hasHeaderCtl(contentType))
    {
        const auto fast = fastStatusLine(statusCode);
        if (!fast.empty())
        {
            sent_ = true;
            statusWritten_ = true;
            const bool coalesceSmall =
                !headMethod_ && body.size() <= kMinDeferredBodyBytes;
            const std::size_t reserveBytes =
                320 + (coalesceSmall ? body.size() : 0);
            outBuf_.ensureWritableBytes(reserveBytes);
            char *dst = outBuf_.beginWrite();
            std::size_t pos = 0;
            std::memcpy(dst, fast.data(), fast.size());
            pos += fast.size();
            if (!contentType.empty())
            {
                std::memcpy(dst + pos, "Content-Type: ", 14);
                pos += 14;
                std::memcpy(dst + pos, contentType.data(), contentType.size());
                pos += contentType.size();
                dst[pos++] = '\r';
                dst[pos++] = '\n';
            }
            if (includeDate_)
            {
                const auto dt = cachedHttpDateHeader();
                if (!dt.empty() && pos + dt.size() + 64 < 320)
                {
                    std::memcpy(dst + pos, dt.data(), dt.size());
                    pos += dt.size();
                }
            }
            std::memcpy(dst + pos, "Content-Length: ", 16);
            pos += 16;
            auto res = std::to_chars(dst + pos, dst + pos + 24, body.size());
            pos = static_cast<std::size_t>(res.ptr - dst);
            if (keepAlive_)
            {
                std::memcpy(
                    dst + pos, "\r\nConnection: keep-alive\r\n\r\n", 28);
                pos += 28;
            }
            else
            {
                std::memcpy(dst + pos, "\r\nConnection: close\r\n\r\n", 23);
                pos += 23;
            }
            if (headMethod_)
            {
                outBuf_.hasWritten(pos);
                notifySent();
                return;
            }
            if (coalesceSmall)
            {
                if (!body.empty())
                {
                    std::memcpy(dst + pos, body.data(), body.size());
                    pos += body.size();
                }
                outBuf_.hasWritten(pos);
            }
            else if (deferBody_ && body.size() < kMaxDeferredBodyBytes)
            {
                outBuf_.hasWritten(pos);
                bodyView_ = body;
                hasBodyView_ = true;
            }
            else
            {
                outBuf_.hasWritten(pos);
                if (!body.empty())
                    outBuf_.append(body);
            }
            notifySent();
            return;
        }
    }
    writeStatus(statusCode);
    // In chunked mode the header block was already terminated by
    // enableChunkedEncoding(); headers (incl. Content-Type) must be added
    // before enabling. Skip here rather than corrupt the framing.
    if (!contentType.empty() && !chunkedEncoding_)
    {
        outBuf_.append("Content-Type: ", 14);
        appendHeaderSafe(outBuf_, contentType);
        outBuf_.append("\r\n", 2);
    }
    send(body);
}

void HttpResponseWriter::sendJson(std::string_view jsonBody, int statusCode)
{
    send(statusCode, "application/json", jsonBody);
}

void HttpResponseWriter::sendText(std::string_view textBody, int statusCode)
{
    send(statusCode, "text/plain; charset=utf-8", textBody);
}

void HttpResponseWriter::sendEmpty(int statusCode)
{
    if (sent_)
        return;
    if (chunkedEncoding_)
    {
        // Headers were terminated at enable time; just close the stream.
        (void)finishChunked();
        return;
    }
    sent_ = true;
    writeStatus(statusCode);
    if (keepAlive_)
    {
        outBuf_.append("Connection: keep-alive\r\n\r\n", 26);
    }
    else
    {
        outBuf_.append("Connection: close\r\n\r\n", 21);
    }
    notifySent();
}

HttpServer::HttpServer(EventLoop *loop,
                       const InetAddress &listenAddr,
                       std::string name,
                       bool reUseAddr,
                       bool reUsePort)
    : tcpServer_(loop, listenAddr, std::move(name), reUseAddr, reUsePort)
{
    tcpServer_.setConnectionCallback(
        [this](const TcpConnectionPtr &conn) { onConnection(conn); });
    tcpServer_.setRecvMessageCallback(
        [this](const TcpConnectionPtr &conn, MsgBuffer *buf) {
            onMessage(conn, buf);
        });
}

void HttpServer::setIoLoopNum(std::size_t num)
{
    tcpServer_.setIoLoopNum(num);
    if (num > 1)
    {
        tcpServer_.setReusePortAcceptors(true);
        tcpServer_.setThreadPerCoreAffinity(true);
    }
}

void HttpServer::setThreadPerCoreAffinity(bool enable)
{
    tcpServer_.setThreadPerCoreAffinity(enable);
}

void HttpServer::setReusePortAcceptors(bool enable)
{
    tcpServer_.setReusePortAcceptors(enable);
}

void HttpServer::setZeroCopyEnabled(bool enable)
{
    tcpServer_.setZeroCopyEnabled(enable);
}

void HttpServer::setIdleTimeout(std::size_t seconds)
{
    tcpServer_.kickoffIdleConnections(seconds);
}

void HttpServer::setParserLimits(HttpParserLimits limits)
{
    limits_ = limits;
}

void HttpServer::enableSSL(TLSPolicyPtr policy)
{
    tcpServer_.enableSSL(std::move(policy));
}

void HttpServer::setIoLoops(const std::vector<EventLoop *> &ioLoops)
{
    tcpServer_.setIoLoops(ioLoops);
}

void HttpServer::reloadSSL()
{
    tcpServer_.reloadSSL();
}

void HttpServer::setAcceptCallback(TcpServer::AcceptCallback callback)
{
    tcpServer_.setAcceptCallback(std::move(callback));
}

void HttpServer::setTlsHandshakeTimeout(size_t timeoutSeconds)
{
    tcpServer_.setTlsHandshakeTimeout(timeoutSeconds);
}

void HttpServer::setBeforeListenSockOptCallback(
    SockOptCallback callback)
{
    tcpServer_.setBeforeListenSockOptCallback(std::move(callback));
}

void HttpServer::setAfterAcceptSockOptCallback(
    SockOptCallback callback)
{
    tcpServer_.setAfterAcceptSockOptCallback(std::move(callback));
}

void HttpServer::start()
{
    tcpServer_.start();
}

void HttpServer::stop()
{
    tcpServer_.stop();
}

namespace
{
std::vector<std::shared_ptr<void>> &connContextPoolStorage()
{
    thread_local std::vector<std::shared_ptr<void>> pool;
    return pool;
}
} // namespace

std::shared_ptr<HttpServer::ConnContext> HttpServer::acquireConnContext(
    const HttpParserLimits &limits)
{
    auto &pool = connContextPoolStorage();
    if (!pool.empty())
    {
        auto ctx = std::static_pointer_cast<ConnContext>(std::move(pool.back()));
        pool.pop_back();
        ctx->parser.setLimits(limits);
        ctx->parser.reset();
        ctx->req.reset();
        ctx->routeMatch.handler = nullptr;
        ctx->routeMatch.paramCount = 0;
        ctx->outBuf.retrieveAll();
        ctx->pending.clear();
        ctx->slotPool.clear();
        ctx->upgraded = false;
        ctx->http2Session.reset();
        ctx->http2Decided = false;
        ctx->timeoutTimer = ultrantor::InvalidTimerId;
        ctx->timeoutGeneration = 0;
        return ctx;
    }
    return std::make_shared<ConnContext>(limits);
}

void HttpServer::releaseConnContext(std::shared_ptr<ConnContext> &&ctx)
{
    if (!ctx || ctx.use_count() != 1)
        return;
    auto &pool = connContextPoolStorage();
    if (pool.size() >= kMaxPooledConnContexts)
        return;
    ctx->parser.reset();
    ctx->req.reset();
    ctx->routeMatch.handler = nullptr;
    ctx->routeMatch.paramCount = 0;
    ctx->outBuf.retrieveAll();
    ctx->pending.clear();
    ctx->slotPool.clear();
    ctx->http2Session.reset();
    ctx->http2Decided = false;
    ctx->upgraded = false;
    if (ctx->outBuf.capacityBytes() > kOutBufShrinkBytes)
        ctx->outBuf.releaseAll();
    ctx->timeoutTimer = ultrantor::InvalidTimerId;
    ctx->timeoutGeneration = 0;
    pool.push_back(std::move(ctx));
}

void HttpServer::flushAsyncResponses(const TcpConnectionPtr &conn,
                                     const std::shared_ptr<ConnContext> &ctx)
{
    // Loop thread only. Responses leave strictly in request order: a slot
    // blocks everything behind it until its handler completes it.
    auto recycleSlot = [&ctx](const std::shared_ptr<AsyncSlot> &slot) {
        slot->buf.retrieveAll();
        slot->done = false;
        slot->closeAfter = false;
        slot->upgraded = false;
        slot->hasSendfile = false;
        slot->sendfilePath.clear();
        slot->sendfileRange = {0, 0};
        if (ctx->slotPool.size() < 64)
            ctx->slotPool.push_back(slot);
    };
    while (!ctx->pending.empty())
    {
        auto slot = ctx->pending.front();
        if (!slot->done)
            break;
        ctx->pending.pop_front();
        if (slot->buf.readableBytes() > 0)
        {
            conn->send(slot->buf.peek(), slot->buf.readableBytes());
        }
        if (slot->hasSendfile)
        {
            conn->sendFile(slot->sendfilePath.c_str(),
                           static_cast<long long>(slot->sendfileRange.first),
                           static_cast<long long>(slot->sendfileRange.second));
        }
        if (slot->upgraded)
        {
            // The byte stream now belongs to the upgrade protocol.
            ctx->upgraded = true;
            ctx->pending.clear();
            recycleSlot(slot);
            break;
        }
        if (slot->closeAfter)
        {
            ctx->pending.clear();
            recycleSlot(slot);
            conn->shutdown();
            break;
        }
        recycleSlot(slot);
    }
}

void HttpServer::onConnection(const TcpConnectionPtr &conn)
{
    if (conn->connected())
    {
        conn->setTcpNoDelay(true);
        conn->setContext(acquireConnContext(limits_));
        conn->setHighWaterMarkCallback(
            [](const TcpConnectionPtr &c, std::size_t) { c->pauseReading(); },
            kWriteHighWaterMarkBytes);
        conn->setWriteCompleteCallback(
            [](const TcpConnectionPtr &c) { c->resumeReading(); });
        if (establishedCallback_)
            establishedCallback_(conn);
    }
    else
    {
        auto ctx = conn->getContext<ConnContext>();
#ifdef USE_HTTP2
        if (ctx && ctx->http2Session)
        {
            std::static_pointer_cast<http2::Http2ServerSession>(
                ctx->http2Session)
                ->onDisconnect();
            ctx->http2Session.reset();
        }
#endif
        if (ctx && ctx->timeoutTimer != ultrantor::InvalidTimerId)
        {
            ++ctx->timeoutGeneration;
            conn->getLoop()->invalidateTimer(ctx->timeoutTimer);
            ctx->timeoutTimer = ultrantor::InvalidTimerId;
        }
        if (closedCallback_)
            closedCallback_(conn);
        conn->clearContext();
        releaseConnContext(std::move(ctx));
    }
}

void HttpServer::onMessage(const TcpConnectionPtr &conn, MsgBuffer *buf)
{
    auto ctx = conn->getContext<ConnContext>();
    if (!ctx)
        return;
    if (ctx->upgraded)
    {
        if (upgradeCallback_)
            upgradeCallback_(conn, buf);
        return;
    }

#ifdef USE_HTTP2
    if (ctx->http2Session)
    {
        std::static_pointer_cast<http2::Http2ServerSession>(ctx->http2Session)
            ->onMessage(buf);
        return;
    }
    if (asyncHandler_ && !ctx->http2Decided && buf->readableBytes() > 0)
    {
        const char *data = buf->peek();
        const std::size_t len = buf->readableBytes();
        bool isH2 = conn->applicationProtocol() == "h2";
        if (!isH2)
        {
            if (http2::Http2ServerSession::looksLikeHttp2Preface(data, len))
            {
                if (len < 24)
                    return;  // partial preface: wait for the rest
                isH2 = true;
            }
            else
            {
                ctx->http2Decided = true;
            }
        }
        if (isH2)
        {
            ctx->http2Decided = true;
            if (auto session = http2::Http2ServerSession::create(
                    conn, asyncHandler_, limits_))
            {
                ctx->http2Session = session;
                session->onMessage(buf);
                return;
            }
            // No nghttp2 session: fall through to the HTTP/1.1 parser.
        }
    }
#endif

    ctx->outBuf.retrieveAll();
    bool closeAfterSend = false;
    HttpRequestView &req = ctx->req;

    while (buf->readableBytes() > 0)
    {
        std::size_t consumed = 0;
        const ParseStatus st = ctx->parser.parse(*buf, req, consumed);
        if (st == ParseStatus::kIncomplete)
        {
            break;
        }
        if (st == ParseStatus::kError)
        {
            HttpResponseWriter errWriter(ctx->outBuf, false);
            errWriter.sendText("Bad Request", 400);
            closeAfterSend = true;
            buf->retrieveAll();
            break;
        }

        if (asyncHandler_)
        {
            // Async dispatch: the handler owns the writer and completes it
            // later, possibly from another thread. deferBody stays off so
            // the body is copied into the slot buffer while it is alive;
            // the completion hook hops back to this loop to flush the
            // slots in request order.
            std::shared_ptr<AsyncSlot> slot;
            if (!ctx->slotPool.empty())
            {
                slot = std::move(ctx->slotPool.back());
                ctx->slotPool.pop_back();
            }
            else
            {
                slot = std::make_shared<AsyncSlot>();
            }
            slot->closeAfter = !req.keepAlive;
            ctx->pending.push_back(slot);
            auto awriter = std::make_shared<HttpResponseWriter>(
                slot->buf, req.keepAlive, includeDate_, false);
            awriter->setHeadMethod(req.method == HttpMethod::kHead);
            std::weak_ptr<TcpConnection> weakConn = conn;
            awriter->setCompletionHook([weakConn, slot, awriter](bool up) {
                slot->done = true;
                slot->upgraded = up || awriter->upgraded();
                if (awriter->closeAfterConnection())
                    slot->closeAfter = true;
                if (awriter->hasSendFile())
                {
                    slot->hasSendfile = true;
                    slot->sendfilePath = awriter->sendFilePath();
                    slot->sendfileRange = awriter->sendFileRange();
                }
                if (auto c = weakConn.lock())
                {
                    c->getLoop()->runInLoop([weakConn]() {
                        if (auto conn2 = weakConn.lock())
                        {
                            if (auto ctx2 =
                                    conn2->getContext<ConnContext>())
                            {
                                flushAsyncResponses(conn2, ctx2);
                            }
                        }
                    });
                }
            });
            asyncHandler_(req, awriter, conn);
            buf->retrieve(consumed);
            if (!req.keepAlive || req.upgrade)
                break;
            continue;
        }

        HttpResponseWriter writer(ctx->outBuf,
                                  req.keepAlive,
                                  includeDate_,
                                  true);
        writer.setHeadMethod(req.method == HttpMethod::kHead);
        if (router_.hasRoutes())
        {
            if (router_.match(req.method, req.path, ctx->routeMatch) &&
                ctx->routeMatch.handler && *ctx->routeMatch.handler)
            {
                (*ctx->routeMatch.handler)(req, writer);
            }
            else if (handler_)
            {
                handler_(req, writer);
            }
            else
            {
                writer.sendText("Not Found", 404);
            }
        }
        else if (handler_)
        {
            handler_(req, writer);
        }
        else
        {
            // No routes and no fallback handler: this is a configuration
            // error, not an empty-but-valid 204 response.
            writer.sendText("Not Found", 404);
        }
        if (!writer.sent())
        {
            // A handler ran but produced no response: 204 is a reasonable
            // default for that case.
            writer.sendEmpty(204);
        }
        if (writer.hasDeferredBody() && !writer.deferredBody().empty())
        {
            // Send this response's headers (accumulated in outBuf) and its
            // payload with one writev. sendv consumes the slices
            // synchronously: a direct writev when the socket accepts them
            // (the handler's body view outlives this call), otherwise a copy
            // into the write queue. Either way the payload is copied at
            // most once, and outBuf is drained before the next pipelined
            // request is handled.
            IoSlice slices[2];
            std::size_t sliceCount = 0;
            if (ctx->outBuf.readableBytes() > 0)
            {
                slices[sliceCount++] = IoSlice{ctx->outBuf.peek(),
                                               ctx->outBuf.readableBytes()};
            }
            slices[sliceCount++] = IoSlice{writer.deferredBody().data(),
                                           writer.deferredBody().size()};
            conn->sendv(slices, sliceCount);
            ctx->outBuf.retrieveAll();
            if (ctx->outBuf.capacityBytes() > kOutBufShrinkBytes)
            {
                ctx->outBuf.releaseAll();
            }
        }

        buf->retrieve(consumed);
        if (!writer.keepAlive())
        {
            closeAfterSend = true;
            break;
        }
    }

    if (ctx->outBuf.readableBytes() > 0)
    {
        conn->send(ctx->outBuf.peek(), ctx->outBuf.readableBytes());
        ctx->outBuf.retrieveAll();
        if (ctx->outBuf.capacityBytes() > kOutBufShrinkBytes)
        {
            ctx->outBuf.releaseAll();
        }
    }
    if (closeAfterSend)
    {
        conn->shutdown();
        return;
    }
    // Partial-request deadline: arm while an incomplete request sits in the
    // buffer, disarm once everything parsed. The generation guard makes a
    // stale timer a no-op after a completed request or connection close.
    if (requestTimeoutSec_ > 0)
    {
        if (buf->readableBytes() > 0)
        {
            if (ctx->timeoutTimer == ultrantor::InvalidTimerId)
            {
                std::weak_ptr<TcpConnection> weakConn = conn;
                const auto generation = ++ctx->timeoutGeneration;
                ctx->timeoutTimer = conn->getLoop()->runAfter(
                    requestTimeoutSec_,
                    [weakConn, ctxPtr = ctx, generation]() {
                        if (ctxPtr->timeoutGeneration != generation)
                            return;
                        ctxPtr->timeoutTimer = ultrantor::InvalidTimerId;
                        if (auto c = weakConn.lock())
                            c->forceClose();
                    });
            }
        }
        else if (ctx->timeoutTimer != ultrantor::InvalidTimerId)
        {
            ++ctx->timeoutGeneration;
            conn->getLoop()->invalidateTimer(ctx->timeoutTimer);
            ctx->timeoutTimer = ultrantor::InvalidTimerId;
        }
    }
}

}
}
