#include <ultrantor/http/HttpClient.h>
#include <ultrantor/http/PicoScan.h>
#include <charconv>
#include <cstring>

namespace ultrantor
{
namespace http
{
namespace
{
// Strips CR/LF/NUL from outbound header fields in a single SWAR pass.
// Untrusted data reaching method/path/host/header values would otherwise
// allow request splitting on the wire.
void appendSanitized(MsgBuffer &out, std::string_view sv)
{
    if (!scan::hasCrLfOrNul(sv.data(), sv.size()))
    {
        out.append(sv);
        return;
    }
    out.ensureWritableBytes(sv.size());
    char *dst = out.beginWrite();
    std::size_t written = 0;
    for (const char c : sv)
    {
        if (c != '\r' && c != '\n' && c != '\0')
            dst[written++] = c;
    }
    out.hasWritten(written);
}
} // namespace

std::shared_ptr<HttpClient> HttpClient::newHttpClient(EventLoop *loop,
                                                      const InetAddress &addr,
                                                      bool useSSL,
                                                      TLSPolicyPtr tlsPolicy)
{
    return std::make_shared<HttpClient>(
        loop, addr, useSSL, std::move(tlsPolicy));
}

HttpClient::HttpClient(EventLoop *loop,
                       const InetAddress &serverAddr,
                       bool useSSL,
                       TLSPolicyPtr tlsPolicy)
    : loop_(loop),
      serverAddr_(serverAddr),
      useSSL_(useSSL),
      tlsPolicy_(std::move(tlsPolicy)),
      parser_(limits_),
      defaultHost_(serverAddr.toIpPort())
{
}

HttpClient::~HttpClient()
{
    if (deadlineTimerId_ != InvalidTimerId && loop_ != nullptr &&
        loop_->isInLoopThread())
    {
        loop_->invalidateTimer(deadlineTimerId_);
        deadlineTimerId_ = InvalidTimerId;
    }
    if (tcpClient_)
    {
        tcpClient_->stop();
    }
}

void HttpClient::sendRequest(HttpClientRequest req, HttpClientCallback cb)
{
    if (loop_->isInLoopThread())
    {
        sendRequestInLoop(std::move(req), std::move(cb));
    }
    else
    {
        auto self = shared_from_this();
        loop_->queueInLoop([self,
                            r = std::move(req),
                            c = std::move(cb)]() mutable {
            self->sendRequestInLoop(std::move(r), std::move(c));
        });
    }
}

void HttpClient::sendRequestView(std::string_view method,
                                 std::string_view path,
                                 std::string_view host,
                                 const HttpHeaderView *headers,
                                 std::size_t headerCount,
                                 std::string_view body,
                                 bool keepAlive,
                                 double timeoutSeconds,
                                 HttpClientCallback cb)
{
    if (loop_->isInLoopThread())
    {
        sendRequestViewInLoop(method,
                              path,
                              host,
                              headers,
                              headerCount,
                              body,
                              keepAlive,
                              timeoutSeconds,
                              std::move(cb));
        return;
    }
    HttpClientRequest req;
    req.method.assign(method);
    req.path.assign(path);
    req.host.assign(host);
    req.headers.reserve(headerCount);
    for (std::size_t i = 0; i < headerCount; ++i)
    {
        req.headers.emplace_back(std::string{headers[i].name},
                                 std::string{headers[i].value});
    }
    req.body.assign(body);
    req.keepAlive = keepAlive;
    req.timeoutSeconds = timeoutSeconds;
    sendRequest(std::move(req), std::move(cb));
}

void HttpClient::sendRequestViewInLoop(std::string_view method,
                                       std::string_view path,
                                       std::string_view host,
                                       const HttpHeaderView *headers,
                                       std::size_t headerCount,
                                       std::string_view body,
                                       bool keepAlive,
                                       double timeoutSeconds,
                                       HttpClientCallback cb)
{
    loop_->assertInLoopThread();
    if (pending_.size() >= maxPending_)
    {
        if (cb)
            cb(ClientError::kConnectionFailed, nullptr);
        return;
    }

    const bool wasEmpty = pending_.empty();
    const bool canSendNow =
        conn_ && conn_->connected() && (wasEmpty || pipeliningEnabled_);

    PendingRequest item;
    item.headMethod = (method == "HEAD");
    item.cb = std::move(cb);
    if (timeoutSeconds > 0.0)
    {
        item.hasDeadline = true;
        item.deadline =
            std::chrono::steady_clock::now() +
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(timeoutSeconds));
    }

    if (canSendNow)
    {
        sendBuf_.retrieveAll();
        serializeRequestView(
            method, path, host, headers, headerCount, body, keepAlive, sendBuf_);
        conn_->send(sendBuf_.peek(), sendBuf_.readableBytes());
        sendBuf_.retrieveAll();
        if (sendBuf_.capacityBytes() > 16 * 1024)
            sendBuf_.releaseAll();
        item.sent = true;
        pending_.push_back(std::move(item));
    }
    else
    {
        HttpClientRequest req;
        req.method.assign(method);
        req.path.assign(path);
        req.host.assign(host);
        req.headers.reserve(headerCount);
        for (std::size_t i = 0; i < headerCount; ++i)
        {
            req.headers.emplace_back(std::string{headers[i].name},
                                     std::string{headers[i].value});
        }
        req.body.assign(body);
        req.keepAlive = keepAlive;
        req.timeoutSeconds = timeoutSeconds;
        item.deferredReq = std::move(req);
        pending_.push_back(std::move(item));
        if (!conn_ && !connecting_)
        {
            connectInLoop();
        }
    }

    if (pending_.back().hasDeadline && deadlineTimerId_ == InvalidTimerId)
    {
        scheduleDeadlineTimer();
    }
}

void HttpClient::sendRequestInLoop(HttpClientRequest req,
                                   HttpClientCallback cb)
{
    loop_->assertInLoopThread();
    if (pending_.size() >= maxPending_)
    {
        if (cb)
            cb(ClientError::kConnectionFailed, nullptr);
        return;
    }

    const bool wasEmpty = pending_.empty();
    const bool canSendNow =
        conn_ && conn_->connected() && (wasEmpty || pipeliningEnabled_);

    PendingRequest item;
    item.headMethod = (req.method == "HEAD");
    item.cb = std::move(cb);
    if (req.timeoutSeconds > 0.0)
    {
        item.hasDeadline = true;
        item.deadline =
            std::chrono::steady_clock::now() +
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(req.timeoutSeconds));
    }

    if (canSendNow)
    {
        sendBuf_.retrieveAll();
        serializeRequest(req, sendBuf_);
        conn_->send(sendBuf_.peek(), sendBuf_.readableBytes());
        sendBuf_.retrieveAll();
        if (sendBuf_.capacityBytes() > 16 * 1024)
            sendBuf_.releaseAll();
        item.sent = true;
        pending_.push_back(std::move(item));
    }
    else
    {
        item.deferredReq = std::move(req);
        pending_.push_back(std::move(item));
        if (!conn_ && !connecting_)
        {
            connectInLoop();
        }
    }

    if (pending_.back().hasDeadline && deadlineTimerId_ == InvalidTimerId)
    {
        scheduleDeadlineTimer();
    }
}

void HttpClient::connectInLoop()
{
    loop_->assertInLoopThread();
    connecting_ = true;
    parser_.reset();
    tcpClient_ = std::make_shared<TcpClient>(loop_, serverAddr_, "UltrantorHttpClient");
    if (useSSL_)
    {
        if (tlsPolicy_)
            tcpClient_->enableSSL(tlsPolicy_);
        else
            tcpClient_->enableSSL(TLSPolicy::defaultClientPolicy());
    }
    std::weak_ptr<HttpClient> weakSelf = shared_from_this();
    tcpClient_->setConnectionCallback(
        [weakSelf](const TcpConnectionPtr &conn) {
            if (auto self = weakSelf.lock())
                self->onConnection(conn);
        });
    tcpClient_->setMessageCallback(
        [weakSelf](const TcpConnectionPtr &conn, MsgBuffer *buf) {
            if (auto self = weakSelf.lock())
                self->onMessage(conn, buf);
        });
    tcpClient_->setConnectionErrorCallback([weakSelf]() {
        if (auto self = weakSelf.lock())
        {
            self->connecting_ = false;
            self->conn_.reset();
            self->failAllPending(ClientError::kConnectionFailed);
        }
    });
    tcpClient_->connect();
}

void HttpClient::serializeRequestView(std::string_view method,
                                      std::string_view path,
                                      std::string_view host,
                                      const HttpHeaderView *headers,
                                      std::size_t headerCount,
                                      std::string_view body,
                                      bool keepAlive,
                                      MsgBuffer &out) const
{
    const std::string_view effPath =
        path.empty() ? std::string_view("/") : path;
    const std::string_view effHost =
        host.empty() ? std::string_view(defaultHost_) : host;
    bool userSuppliedHost = false;
    std::size_t est = method.size() + effPath.size() + effHost.size() +
                      body.size() + 128;
    for (std::size_t i = 0; i < headerCount; ++i)
    {
        est += headers[i].name.size() + headers[i].value.size() + 4;
        if (!userSuppliedHost && iequalsAscii(headers[i].name, "Host"))
            userSuppliedHost = true;
    }
    out.ensureWritableBytes(est);
    appendSanitized(out, method);
    out.append(" ", 1);
    appendSanitized(out, effPath);
    out.append(" HTTP/1.1\r\n", 11);
    // Emit the generated Host header only when the caller did not supply
    // one; duplicate Host fields are a routing differential (RFC 9112).
    if (!userSuppliedHost)
    {
        out.append("Host: ", 6);
        appendSanitized(out, effHost);
        out.append("\r\n", 2);
    }

    for (std::size_t i = 0; i < headerCount; ++i)
    {
        appendSanitized(out, headers[i].name);
        out.append(": ", 2);
        appendSanitized(out, headers[i].value);
        out.append("\r\n", 2);
    }

    if (!body.empty() || method == "POST" || method == "PUT" ||
        method == "PATCH")
    {
        out.ensureWritableBytes(40);
        char *dst = out.beginWrite();
        std::memcpy(dst, "Content-Length: ", 16);
        auto res = std::to_chars(dst + 16, dst + 38, body.size());
        std::size_t n = static_cast<std::size_t>(res.ptr - dst);
        dst[n++] = '\r';
        dst[n++] = '\n';
        out.hasWritten(n);
    }

    if (keepAlive)
        out.append("Connection: keep-alive\r\n\r\n", 26);
    else
        out.append("Connection: close\r\n\r\n", 21);

    if (!body.empty())
        out.append(body);
}

void HttpClient::serializeRequest(const HttpClientRequest &req,
                                  MsgBuffer &out) const
{
    const std::string_view effPath =
        req.path.empty() ? std::string_view("/") : std::string_view(req.path);
    const std::string_view effHost =
        req.host.empty() ? std::string_view(defaultHost_)
                         : std::string_view(req.host);
    bool userSuppliedHost = false;
    std::size_t est = req.method.size() + effPath.size() + effHost.size() +
                      req.body.size() + 128;
    for (const auto &h : req.headers)
    {
        est += h.first.size() + h.second.size() + 4;
        if (!userSuppliedHost && iequalsAscii(h.first, "Host"))
            userSuppliedHost = true;
    }
    out.ensureWritableBytes(est);
    appendSanitized(out, req.method);
    out.append(" ", 1);
    appendSanitized(out, effPath);
    out.append(" HTTP/1.1\r\n", 11);
    if (!userSuppliedHost)
    {
        out.append("Host: ", 6);
        appendSanitized(out, effHost);
        out.append("\r\n", 2);
    }

    for (const auto &h : req.headers)
    {
        appendSanitized(out, h.first);
        out.append(": ", 2);
        appendSanitized(out, h.second);
        out.append("\r\n", 2);
    }

    if (!req.body.empty() || req.method == "POST" || req.method == "PUT" ||
        req.method == "PATCH")
    {
        out.ensureWritableBytes(40);
        char *dst = out.beginWrite();
        std::memcpy(dst, "Content-Length: ", 16);
        auto res = std::to_chars(dst + 16, dst + 38, req.body.size());
        std::size_t n = static_cast<std::size_t>(res.ptr - dst);
        dst[n++] = '\r';
        dst[n++] = '\n';
        out.hasWritten(n);
    }

    if (req.keepAlive)
        out.append("Connection: keep-alive\r\n\r\n", 26);
    else
        out.append("Connection: close\r\n\r\n", 21);

    if (!req.body.empty())
        out.append(req.body);
}

void HttpClient::dispatchNextInLoop()
{
    if (!conn_ || !conn_->connected() || pending_.empty())
        return;
    if (pipeliningEnabled_)
    {
        sendBuf_.retrieveAll();
        bool anyToSend = false;
        for (auto &item : pending_)
        {
            if (item.sent || !item.deferredReq.has_value())
                continue;
            serializeRequest(*item.deferredReq, sendBuf_);
            item.deferredReq.reset();
            item.sent = true;
            anyToSend = true;
        }
        if (anyToSend && sendBuf_.readableBytes() > 0)
        {
            conn_->send(sendBuf_.peek(), sendBuf_.readableBytes());
            sendBuf_.retrieveAll();
            if (sendBuf_.capacityBytes() > 16 * 1024)
                sendBuf_.releaseAll();
        }
        return;
    }

    auto &front = pending_.front();
    if (front.sent || !front.deferredReq.has_value())
        return;
    sendBuf_.retrieveAll();
    serializeRequest(*front.deferredReq, sendBuf_);
    front.deferredReq.reset();
    front.sent = true;
    conn_->send(sendBuf_.peek(), sendBuf_.readableBytes());
    sendBuf_.retrieveAll();
}

void HttpClient::onConnection(const TcpConnectionPtr &conn)
{
    loop_->assertInLoopThread();
    if (conn->connected())
    {
        connecting_ = false;
        conn->setTcpNoDelay(true);
        conn_ = conn;
        dispatchNextInLoop();
    }
    else
    {
        connecting_ = false;
        if (conn_ == conn)
            conn_.reset();
        failAllPending(ClientError::kDisconnected);
    }
}

void HttpClient::onMessage(const TcpConnectionPtr &conn, MsgBuffer *buf)
{
    loop_->assertInLoopThread();
    while (!pending_.empty() && buf->readableBytes() > 0)
    {
        const bool headMethod = pending_.front().headMethod;
        std::size_t consumed = 0;
        const ParseStatus st =
            parser_.parse(*buf, resp_, consumed, headMethod);
        if (st == ParseStatus::kIncomplete)
            break;
        if (st == ParseStatus::kCloseDelimited)
        {
            // HttpClient does not finalize close-delimited bodies (the
            // parser-level kCloseDelimited flow targets drogon's client,
            // which consumes headers itself). Consume the bytes and wait;
            // the disconnect path fails the pending request. This branch
            // is only reachable when allowCloseDelimitedBody was enabled
            // via setParserLimits().
            buf->retrieve(consumed);
            break;
        }
        if (st == ParseStatus::kError)
        {
            buf->retrieveAll();
            failAllPending(ClientError::kParseError);
            conn->forceClose();
            return;
        }

        // Intermediate responses (1xx, e.g. 100 Continue or 103 Early
        // Hints) carry no body and are not the final answer. Delivering
        // one to the caller would consume the pending slot and desync the
        // connection: the real response would then be attributed to a
        // later request. Consume it and keep parsing the next response.
        if (resp_.statusCode >= 100 && resp_.statusCode < 200)
        {
            buf->retrieve(consumed);
            continue;
        }

        buf->retrieve(consumed);
        auto cb = std::move(pending_.front().cb);
        pending_.pop_front();

        if (cb)
            cb(ClientError::kOk, &resp_);

        if (!resp_.keepAlive)
        {
            conn->shutdown();
            return;
        }
        if (!pending_.empty() && !pending_.front().sent)
        {
            dispatchNextInLoop();
        }
    }
    if (pending_.empty() && deadlineTimerId_ != InvalidTimerId)
    {
        loop_->invalidateTimer(deadlineTimerId_);
        deadlineTimerId_ = InvalidTimerId;
    }
}

void HttpClient::scheduleDeadlineTimer()
{
    loop_->assertInLoopThread();
    if (deadlineTimerId_ != InvalidTimerId)
    {
        loop_->invalidateTimer(deadlineTimerId_);
        deadlineTimerId_ = InvalidTimerId;
    }
    const auto now = std::chrono::steady_clock::now();
    bool found = false;
    std::chrono::steady_clock::time_point earliest{};
    for (const auto &item : pending_)
    {
        if (!item.hasDeadline)
            continue;
        if (!found || item.deadline < earliest)
        {
            earliest = item.deadline;
            found = true;
        }
    }
    if (!found)
        return;

    double delaySec =
        std::chrono::duration<double>(earliest - now).count();
    if (delaySec < 0.001)
        delaySec = 0.001;
    std::weak_ptr<HttpClient> weakSelf = shared_from_this();
    deadlineTimerId_ = loop_->runAfter(delaySec, [weakSelf]() {
        if (auto self = weakSelf.lock())
        {
            self->deadlineTimerId_ = InvalidTimerId;
            self->onDeadlineTimer();
        }
    });
}

void HttpClient::onDeadlineTimer()
{
    loop_->assertInLoopThread();
    if (pending_.empty())
        return;
    const auto now = std::chrono::steady_clock::now();
    bool timedOut = false;
    for (const auto &item : pending_)
    {
        if (item.hasDeadline && item.deadline <= now)
        {
            timedOut = true;
            break;
        }
    }
    if (timedOut)
    {
        failAllPending(ClientError::kTimeout);
        if (conn_ && conn_->connected())
            conn_->forceClose();
        return;
    }
    scheduleDeadlineTimer();
}

void HttpClient::failAllPending(ClientError err)
{
    if (deadlineTimerId_ != InvalidTimerId)
    {
        loop_->invalidateTimer(deadlineTimerId_);
        deadlineTimerId_ = InvalidTimerId;
    }
    while (!pending_.empty())
    {
        auto cb = std::move(pending_.front().cb);
        pending_.pop_front();
        if (cb)
            cb(err, nullptr);
    }
}

}
}
