#include <ultrantor/http/HttpServer.h>
#include <charconv>
#include <cstring>
#include <ctime>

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
        const std::size_t n = std::strftime(
            cache.buf, sizeof(cache.buf), "Date: %a, %d %b %Y %H:%M:%S GMT\r\n", &tmUtc);
        cache.len = n;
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

// Bodies below this size take the deferred sendv path in HttpResponseWriter
// (header buffer + payload slices, at most one copy). Larger bodies keep
// the contiguous-buffer path: measurements showed the two-slice writev
// regressing bulk transfer (~30% on 64 KiB-1 MiB responses) while helping
// small responses.
constexpr std::size_t kMaxDeferredBodyBytes = 32 * 1024;

// True if sv contains CR, LF or NUL - characters that would allow
// response splitting if they reached an outbound header field.
inline bool hasHeaderCtl(std::string_view sv) noexcept
{
    return sv.find_first_of("\r\n") != std::string_view::npos ||
           sv.find('\0') != std::string_view::npos;
}

// Appends sv to buf, stripping CR/LF/NUL only when needed (the common
// clean path stays allocation-free).
void appendHeaderSafe(MsgBuffer &buf, std::string_view sv)
{
    if (!hasHeaderCtl(sv))
    {
        buf.append(sv);
        return;
    }
    std::string cleaned;
    cleaned.reserve(sv.size());
    for (const char c : sv)
    {
        if (c != '\r' && c != '\n' && c != '\0')
            cleaned.push_back(c);
    }
    buf.append(cleaned);
}

}

void HttpResponseWriter::writeStatus(int statusCode, std::string_view reason)
{
    if (statusWritten_)
        return;
    statusWritten_ = true;
    if (reason.empty())
    {
        const auto fast = fastStatusLine(statusCode);
        if (!fast.empty())
        {
            outBuf_.append(fast);
            return;
        }
        reason = "OK";
    }
    outBuf_.append("HTTP/1.1 ", 9);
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
    char tail[96];
    std::memcpy(tail, "Content-Length: ", 16);
    auto res = std::to_chars(tail + 16, tail + 40, body.size());
    std::size_t pos = static_cast<std::size_t>(res.ptr - tail);
    if (keepAlive_)
    {
        std::memcpy(tail + pos, "\r\nConnection: keep-alive\r\n\r\n", 28);
        pos += 28;
    }
    else
    {
        std::memcpy(tail + pos, "\r\nConnection: close\r\n\r\n", 23);
        pos += 23;
    }
    outBuf_.append(tail, pos);
    // HEAD: Content-Length above already carries the would-be body size;
    // no body bytes follow (and nothing is deferred for sendv).
    if (headMethod_)
        return;
    if (deferBody_ && body.size() < kMaxDeferredBodyBytes)
    {
        // The caller (HttpServer::onMessage) sends the payload via sendv
        // next to the header buffer, so it is copied at most once instead
        // of once into outBuf_ and again into the write queue.
        bodyView_ = body;
        hasBodyView_ = true;
    }
    else if (!body.empty())
    {
        outBuf_.append(body);
    }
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
            char hdr[320];
            std::size_t pos = 0;
            std::memcpy(hdr, fast.data(), fast.size());
            pos += fast.size();
            if (!contentType.empty())
            {
                std::memcpy(hdr + pos, "Content-Type: ", 14);
                pos += 14;
                std::memcpy(hdr + pos, contentType.data(), contentType.size());
                pos += contentType.size();
                hdr[pos++] = '\r';
                hdr[pos++] = '\n';
            }
            if (includeDate_)
            {
                const auto dt = cachedHttpDateHeader();
                if (!dt.empty() && pos + dt.size() + 64 < sizeof(hdr))
                {
                    std::memcpy(hdr + pos, dt.data(), dt.size());
                    pos += dt.size();
                }
            }
            std::memcpy(hdr + pos, "Content-Length: ", 16);
            pos += 16;
            auto res = std::to_chars(hdr + pos, hdr + pos + 24, body.size());
            pos = static_cast<std::size_t>(res.ptr - hdr);
            if (keepAlive_)
            {
                std::memcpy(
                    hdr + pos, "\r\nConnection: keep-alive\r\n\r\n", 28);
                pos += 28;
            }
            else
            {
                std::memcpy(hdr + pos, "\r\nConnection: close\r\n\r\n", 23);
                pos += 23;
            }
            outBuf_.append(hdr, pos);
            if (!headMethod_)
            {
                if (deferBody_ && body.size() < kMaxDeferredBodyBytes)
                {
                    bodyView_ = body;
                    hasBodyView_ = true;
                }
                else if (!body.empty())
                {
                    outBuf_.append(body);
                }
            }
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

void HttpServer::start()
{
    tcpServer_.start();
}

void HttpServer::stop()
{
    tcpServer_.stop();
}

void HttpServer::onConnection(const TcpConnectionPtr &conn)
{
    if (conn->connected())
    {
        conn->setTcpNoDelay(true);
        conn->setContext(std::make_shared<ConnContext>(limits_));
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
        if (auto ctx = conn->getContext<ConnContext>();
            ctx && ctx->timeoutTimer != ultrantor::InvalidTimerId)
        {
            ++ctx->timeoutGeneration;
            conn->getLoop()->invalidateTimer(ctx->timeoutTimer);
            ctx->timeoutTimer = ultrantor::InvalidTimerId;
        }
        if (closedCallback_)
            closedCallback_(conn);
        conn->clearContext();
    }
}

void HttpServer::onMessage(const TcpConnectionPtr &conn, MsgBuffer *buf)
{
    auto ctx = conn->getContext<ConnContext>();
    if (!ctx)
        return;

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
            if (ctx->outBuf.capacityBytes() > 64 * 1024)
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
        if (ctx->outBuf.capacityBytes() > 64 * 1024)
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
