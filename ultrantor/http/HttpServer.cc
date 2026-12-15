#include <ultrantor/http/HttpServer.h>
#include <charconv>

namespace ultrantor
{
namespace http
{
namespace
{

std::string_view fastStatusLine(int code) noexcept
{
    switch (code)
    {
        case 200:
            return "HTTP/1.1 200 OK\r\n";
        case 201:
            return "HTTP/1.1 201 Created\r\n";
        case 204:
            return "HTTP/1.1 204 No Content\r\n";
        case 301:
            return "HTTP/1.1 301 Moved Permanently\r\n";
        case 302:
            return "HTTP/1.1 302 Found\r\n";
        case 304:
            return "HTTP/1.1 304 Not Modified\r\n";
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
        case 413:
            return "HTTP/1.1 413 Payload Too Large\r\n";
        case 429:
            return "HTTP/1.1 429 Too Many Requests\r\n";
        case 500:
            return "HTTP/1.1 500 Internal Server Error\r\n";
        case 502:
            return "HTTP/1.1 502 Bad Gateway\r\n";
        case 503:
            return "HTTP/1.1 503 Service Unavailable\r\n";
        default:
            return {};
    }
}

inline void appendUint(MsgBuffer &buf, std::size_t val)
{
    char tmp[32];
    auto res = std::to_chars(tmp, tmp + sizeof(tmp), val);
    buf.append(tmp, static_cast<std::size_t>(res.ptr - tmp));
}

}  // namespace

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
    outBuf_.append(reason);
    outBuf_.append("\r\n", 2);
}

void HttpResponseWriter::ensureStatusWritten(int defaultCode)
{
    if (!statusWritten_)
    {
        writeStatus(defaultCode);
    }
}

void HttpResponseWriter::addHeader(std::string_view name,
                                   std::string_view value)
{
    ensureStatusWritten(200);
    outBuf_.append(name);
    outBuf_.append(": ", 2);
    outBuf_.append(value);
    outBuf_.append("\r\n", 2);
}

void HttpResponseWriter::send(std::string_view body)
{
    if (sent_)
        return;
    sent_ = true;
    ensureStatusWritten(200);
    outBuf_.append("Content-Length: ", 16);
    appendUint(outBuf_, body.size());
    if (keepAlive_)
    {
        outBuf_.append("\r\nConnection: keep-alive\r\n\r\n", 28);
    }
    else
    {
        outBuf_.append("\r\nConnection: close\r\n\r\n", 23);
    }
    if (!body.empty())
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
    writeStatus(statusCode);
    if (!contentType.empty())
    {
        outBuf_.append("Content-Type: ", 14);
        outBuf_.append(contentType);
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
    }
    else
    {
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
    HttpRequestView req;

    // Pipelining loop: parse and batch-serialize all complete requests
    // currently in buf before issuing a single socket write.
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

        HttpResponseWriter writer(ctx->outBuf, req.keepAlive);
        if (handler_)
        {
            handler_(req, writer);
        }
        if (!writer.sent())
        {
            writer.sendEmpty(204);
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
    }
    if (closeAfterSend)
    {
        conn->shutdown();
    }
}

}  // namespace http
}  // namespace ultrantor
