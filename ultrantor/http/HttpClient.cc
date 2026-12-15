#include <ultrantor/http/HttpClient.h>
#include <charconv>

namespace ultrantor
{
namespace http
{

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

    auto item = std::make_shared<PendingRequest>();
    item->headMethod = (req.method == "HEAD");
    item->req = std::move(req);
    item->cb = std::move(cb);

    if (item->req.timeoutSeconds > 0.0)
    {
        std::weak_ptr<HttpClient> weakSelf = shared_from_this();
        std::weak_ptr<PendingRequest> weakItem = item;
        item->timerId = loop_->runAfter(
            item->req.timeoutSeconds, [weakSelf, weakItem]() {
                auto self = weakSelf.lock();
                auto p = weakItem.lock();
                if (!self || !p || p->completed)
                    return;
                p->completed = true;
                auto cbMoved = std::move(p->cb);
                for (auto it = self->pending_.begin();
                     it != self->pending_.end();
                     ++it)
                {
                    if (*it == p)
                    {
                        self->pending_.erase(it);
                        break;
                    }
                }
                if (cbMoved)
                    cbMoved(ClientError::kTimeout, nullptr);
                if (self->conn_ && self->conn_->connected())
                    self->conn_->forceClose();
            });
    }

    const bool wasEmpty = pending_.empty();
    pending_.push_back(item);

    if (conn_ && conn_->connected())
    {
        if (wasEmpty)
        {
            dispatchNextInLoop();
        }
    }
    else if (!connecting_)
    {
        connectInLoop();
    }
}

void HttpClient::connectInLoop()
{
    loop_->assertInLoopThread();
    connecting_ = true;
    parser_.reset();
    tcpClient_ = std::make_shared<TcpClient>(loop_, serverAddr_, "UlultrantorHttpClient");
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

void HttpClient::serializeRequest(const HttpClientRequest &req,
                                  MsgBuffer &out) const
{
    out.retrieveAll();
    out.append(req.method);
    out.append(" ", 1);
    out.append(req.path.empty() ? std::string_view("/") : std::string_view(req.path));
    out.append(" HTTP/1.1\r\nHost: ", 17);
    out.append(req.host.empty() ? std::string_view(defaultHost_)
                                : std::string_view(req.host));
    out.append("\r\n", 2);

    for (const auto &h : req.headers)
    {
        out.append(h.first);
        out.append(": ", 2);
        out.append(h.second);
        out.append("\r\n", 2);
    }

    if (!req.body.empty() || req.method == "POST" || req.method == "PUT" ||
        req.method == "PATCH")
    {
        out.append("Content-Length: ", 16);
        char tmp[32];
        auto res = std::to_chars(tmp, tmp + sizeof(tmp), req.body.size());
        out.append(tmp, static_cast<std::size_t>(res.ptr - tmp));
        out.append("\r\n", 2);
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
    const auto &front = pending_.front();
    serializeRequest(front->req, sendBuf_);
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
    HttpResponseView resp;
    while (!pending_.empty() && buf->readableBytes() > 0)
    {
        auto front = pending_.front();
        std::size_t consumed = 0;
        const ParseStatus st =
            parser_.parse(*buf, resp, consumed, front->headMethod);
        if (st == ParseStatus::kIncomplete)
            break;
        if (st == ParseStatus::kError)
        {
            buf->retrieveAll();
            failAllPending(ClientError::kParseError);
            conn->forceClose();
            return;
        }

        buf->retrieve(consumed);
        pending_.pop_front();
        if (front->timerId != InvalidTimerId)
            loop_->invalidateTimer(front->timerId);

        if (!front->completed)
        {
            front->completed = true;
            if (front->cb)
                front->cb(ClientError::kOk, &resp);
        }

        if (!resp.keepAlive)
        {
            conn->shutdown();
            return;
        }
        if (!pending_.empty())
        {
            dispatchNextInLoop();
        }
    }
}

void HttpClient::failAllPending(ClientError err)
{
    while (!pending_.empty())
    {
        auto item = pending_.front();
        pending_.pop_front();
        if (item->timerId != InvalidTimerId)
            loop_->invalidateTimer(item->timerId);
        if (!item->completed)
        {
            item->completed = true;
            if (item->cb)
                item->cb(err, nullptr);
        }
    }
}

}  // namespace http
}  // namespace ultrantor
