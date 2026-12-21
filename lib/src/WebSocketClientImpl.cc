#include "WebSocketClientImpl.h"
#include "HttpResponseImpl.h"
#include "HttpRequestImpl.h"
#include <ultrantor/http/HttpParser.h>
#include "HttpUtils.h"
#include "WebSocketConnectionImpl.h"
#include "HttpAppFrameworkImpl.h"
#include <drogon/utils/Utilities.h>
#include <algorithm>
#include <cctype>
#include <limits>
#include <drogon/config.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/Utilities.h>

using namespace drogon;
using namespace ultrantor;

namespace
{
// WS client handshake state: ultrantor's HTTP/1.1 wire parser plus the view
// of the 101 response it produced.
struct WsHandshakeState
{
    explicit WsHandshakeState(ultrantor::http::HttpParserLimits limits)
        : parser(limits)
    {
    }
    ultrantor::http::HttpResponseParser parser;
    ultrantor::http::HttpResponseView view;
};
}  // namespace

WebSocketClientImpl::~WebSocketClientImpl()
{
}

WebSocketConnectionPtr WebSocketClientImpl::getConnection()
{
    // websockConnPtr_ is owned by the loop thread; reading it from another
    // thread races with the upgrade/teardown assignments.
    if (loop_)
        loop_->assertInLoopThread();
    return websockConnPtr_;
}

void WebSocketClientImpl::stop()
{
    stop_.store(true, std::memory_order_relaxed);
    reconnectScheduled_.store(false, std::memory_order_relaxed);
    if (loop_ && !loop_->isInLoopThread())
    {
        // Member teardown must happen on the loop thread; the connection
        // and TcpClient shared_ptrs are otherwise read and written across
        // threads. The atomic flags above already block pending reconnects.
        loop_->queueInLoop(
            [weakPtr = std::weak_ptr<WebSocketClientImpl>(
                 shared_from_this())]() {
                if (auto self = weakPtr.lock())
                    self->stopInLoop();
            });
        return;
    }
    stopInLoop();
}

void WebSocketClientImpl::stopInLoop()
{
    loop_->assertInLoopThread();
    if (websockConnPtr_)
    {
        websockConnPtr_->shutdown();
        websockConnPtr_.reset();
    }
    tcpClientPtr_.reset();
}

void WebSocketClientImpl::createTcpClient()
{
    LOG_TRACE << "New TcpClient," << serverAddr_.toIpPort();
    tcpClientPtr_ =
        std::make_shared<ultrantor::TcpClient>(loop_, serverAddr_, "httpClient");
    if (useSSL_)
    {
        auto policy = ultrantor::TLSPolicy::defaultClientPolicy();
        policy->setValidate(validateCert_)
            .setHostname(domain_)
            .setConfCmds(sslConfCmds_)
            .setCertPath(clientCertPath_)
            .setKeyPath(clientKeyPath_);
        tcpClientPtr_->enableSSL(std::move(policy));
    }
    auto thisPtr = shared_from_this();
    std::weak_ptr<WebSocketClientImpl> weakPtr = thisPtr;

    tcpClientPtr_->setConnectionCallback(
        [weakPtr](const ultrantor::TcpConnectionPtr &connPtr) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
                return;
            if (connPtr->connected())
            {
                connPtr->setHighWaterMarkCallback(
                    [](const TcpConnectionPtr &, size_t) {}, 1024 * 1024);
                // The handshake is parsed by ultrantor's HTTP/1.1 wire
                // parser; WebSocketSession validates the 101 response.
                ultrantor::http::HttpParserLimits limits;
                limits.maxHeaderBytes = 64 * 1024;
                const auto maxBody =
                    HttpAppFrameworkImpl::instance().getClientMaxBodySize();
                if (maxBody > 0)
                    limits.maxBodyBytes = maxBody;
                auto handshake = std::make_shared<WsHandshakeState>(limits);
                connPtr->setContext(std::move(handshake));
                LOG_TRACE << "Connection established!";
                thisPtr->sendReq(connPtr);
            }
            else
            {
                LOG_TRACE << "connection disconnect";
                thisPtr->connectionClosedCallback_(thisPtr);
                thisPtr->websockConnPtr_.reset();
                thisPtr->scheduleReconnect();
            }
        });
    tcpClientPtr_->setConnectionErrorCallback([weakPtr]() {
        auto thisPtr = weakPtr.lock();
        if (!thisPtr)
            return;
        LOG_TRACE << "error connecting to server";
        thisPtr->requestCallback_(ReqResult::NetworkFailure, nullptr, thisPtr);
        thisPtr->scheduleReconnect();
    });
    tcpClientPtr_->setMessageCallback(
        [weakPtr](const ultrantor::TcpConnectionPtr &connPtr,
                  ultrantor::MsgBuffer *msg) {
            auto thisPtr = weakPtr.lock();
            if (thisPtr)
            {
                thisPtr->onRecvMessage(connPtr, msg);
            }
        });
    tcpClientPtr_->connect();
}

void WebSocketClientImpl::connectToServerInLoop()
{
    loop_->assertInLoopThread();
    if (stop_.load(std::memory_order_relaxed))
        return;
    upgradeRequest_->addHeader("Connection", "Upgrade");
    upgradeRequest_->addHeader("Upgrade", "websocket");
    bool usePort = ((serverAddr_.toPort() != 80 && !useSSL_) ||
                    (serverAddr_.toPort() != 443 && useSSL_));
    upgradeRequest_->addHeader(
        "Host",
        domain_.empty()
            ? (usePort ? serverAddr_.toIpPort() : serverAddr_.toIp())
            : (usePort ? domain_ + ":" + std::to_string(serverAddr_.toPort())
                       : domain_));
    upgradeRequest_->addHeader("Sec-WebSocket-Version", "13");
    upgradeRequest_->addHeader("Sec-WebSocket-Extensions",
                               "permessage-deflate");
    std::string randStr;
    try
    {
        randStr = utils::genRandomString(16);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "WebSocketClient: failed to generate handshake key: "
                  << e.what();
        if (requestCallback_)
        {
            requestCallback_(ReqResult::NetworkFailure, nullptr,
                             shared_from_this());
        }
        scheduleReconnect();
        return;
    }
    wsKey_ = utils::base64Encode((const unsigned char *)randStr.data(),
                                 (unsigned int)randStr.length());

    auto wsKey = wsKey_;
    wsKey.append("258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    unsigned char accKey[20];
    static_assert(sizeof(accKey) == sizeof(ultrantor::utils::Hash160));
    auto sha1 = ultrantor::utils::sha1(wsKey);
    memcpy(accKey, &sha1, sizeof(sha1));
    wsAccept_ = utils::base64Encode(accKey, 20);

    upgradeRequest_->addHeader("Sec-WebSocket-Key", wsKey_);
    assert(!tcpClientPtr_);

    bool hasIpv6Address = false;
    if (serverAddr_.isIpV6())
    {
        auto ipaddr = serverAddr_.ip6NetEndian();
        for (int i = 0; i < 4; ++i)
        {
            if (ipaddr[i] != 0)
            {
                hasIpv6Address = true;
                break;
            }
        }
    }

    if (serverAddr_.ipNetEndian() == 0 && !hasIpv6Address && !domain_.empty() &&
        serverAddr_.portNetEndian() != 0)
    {
        if (!resolver_)
        {
            resolver_ = ultrantor::Resolver::newResolver(loop_);
        }
        resolver_->resolve(
            domain_,
            [thisPtr = shared_from_this(),
             hasIpv6Address](const ultrantor::InetAddress &addr) {
                thisPtr->loop_->runInLoop([thisPtr, addr, hasIpv6Address]() {
                    if (thisPtr->stop_.load(std::memory_order_relaxed))
                        return;
                    auto port = thisPtr->serverAddr_.portNetEndian();
                    thisPtr->serverAddr_ = addr;
                    thisPtr->serverAddr_.setPortNetEndian(port);
                    thisPtr->dnsResolved_ = true;
                    LOG_TRACE << "dns:domain=" << thisPtr->domain_
                              << ";ip=" << thisPtr->serverAddr_.toIp();
                    if ((thisPtr->serverAddr_.ipNetEndian() != 0 ||
                         hasIpv6Address) &&
                        thisPtr->serverAddr_.portNetEndian() != 0)
                    {
                        thisPtr->createTcpClient();
                    }
                    else
                    {
                        thisPtr->requestCallback_(ReqResult::BadServerAddress,
                                                  nullptr,
                                                  thisPtr);
                        return;
                    }
                });
            });
        return;
    }

    if ((serverAddr_.ipNetEndian() != 0 || hasIpv6Address) &&
        serverAddr_.portNetEndian() != 0)
    {
        createTcpClient();
    }
    else
    {
        requestCallback_(ReqResult::BadServerAddress,
                         nullptr,
                         shared_from_this());
        return;
    }
}

void WebSocketClientImpl::onRecvWsMessage(
    const ultrantor::TcpConnectionPtr &connPtr,
    ultrantor::MsgBuffer *msgBuffer)
{
    if (websockConnPtr_)
    {
        websockConnPtr_->onNewMessage(connPtr, msgBuffer);
    }
}

void WebSocketClientImpl::onRecvMessage(
    const ultrantor::TcpConnectionPtr &connPtr,
    ultrantor::MsgBuffer *msgBuffer)
{
    if (upgraded_)
    {
        onRecvWsMessage(connPtr, msgBuffer);
        return;
    }
    auto handshake = connPtr->getContext<WsHandshakeState>();
    if (!handshake)
    {
        requestCallback_(ReqResult::BadResponse, nullptr, shared_from_this());
        connPtr->shutdown();
        websockConnPtr_.reset();
        tcpClientPtr_.reset();
        return;
    }
    std::size_t consumed = 0;
    const auto parseStatus =
        handshake->parser.parse(*msgBuffer, handshake->view, consumed);
    if (parseStatus == ultrantor::http::ParseStatus::kError)
    {
        requestCallback_(ReqResult::BadResponse, nullptr, shared_from_this());
        connPtr->shutdown();
        websockConnPtr_.reset();
        tcpClientPtr_.reset();
        return;
    }
    if (parseStatus != ultrantor::http::ParseStatus::kComplete)
        return;

    auto &view = handshake->view;
    auto resp = std::make_shared<HttpResponseImpl>(
        static_cast<HttpStatusCode>(view.statusCode), CT_NONE);
    if (view.version == "HTTP/1.0")
        resp->setVersion(Version::kHttp10);
    resp->setBody(std::string(view.body));
    for (std::size_t i = 0; i < view.inlineHeaderCount; ++i)
    {
        resp->addHeader(std::string(view.inlineHeaders[i].name),
                        std::string(view.inlineHeaders[i].value));
    }
    for (const auto &header : view.extraHeaders)
    {
        resp->addHeader(std::string(header.name), std::string(header.value));
    }
    msgBuffer->retrieve(consumed);
    handshake->parser.reset();
    handshake->view.reset();

    const auto acceptStr = resp->getHeaderBy("sec-websocket-accept");
    if (resp->statusCode() != k101SwitchingProtocols ||
        !drogon::utils::ci_equals(resp->getHeaderBy("upgrade"), "websocket") ||
        !containsHttpToken(resp->getHeaderBy("connection"), "upgrade") ||
        !ultrantor::ws::WebSocketSession::validateServerHandshake(acceptStr,
                                                                   wsKey_))
    {
        requestCallback_(ReqResult::BadResponse, nullptr, shared_from_this());
        connPtr->shutdown();
        websockConnPtr_.reset();
        tcpClientPtr_.reset();
        return;
    }

    {
        upgraded_ = true;
        reconnectAttempt_.store(0, std::memory_order_relaxed);
        websockConnPtr_ =
            std::make_shared<WebSocketConnectionImpl>(connPtr, false);
        websockConnPtr_->setPingMessage("", std::chrono::seconds{30});
        if (resp->getHeaderBy("sec-websocket-extensions").find(
                "permessage-deflate") != std::string::npos)
        {
            websockConnPtr_->setPermessageDeflateEnabled(true);
        }
        auto thisPtr = shared_from_this();
        std::weak_ptr<WebSocketClientImpl> weakPtr = thisPtr;
        websockConnPtr_->setMessageCallback(
            [weakPtr](std::string &&message,
                      const WebSocketConnectionImplPtr &,
                      const WebSocketMessageType &type) {
                auto thisPtr = weakPtr.lock();
                if (!thisPtr)
                    return;
                thisPtr->messageCallback_(std::move(message), thisPtr, type);
            });
        requestCallback_(ReqResult::Ok, resp, thisPtr);
        if (msgBuffer->readableBytes() > 0)
        {
            onRecvWsMessage(connPtr, msgBuffer);
        }
    }
}

double WebSocketClientImpl::reconnectDelaySeconds()
{
    const size_t attempt =
        reconnectAttempt_.load(std::memory_order_relaxed);
    const size_t shift = (std::min)(attempt, size_t{5});
    const double capped =
        (std::min)(30.0, 1.0 * static_cast<double>(1u << shift));
    double delay = capped;
    uint32_t rand32 = 0;
    if (drogon::utils::secureRandomBytes(&rand32, sizeof(rand32)))
    {
        const double fraction =
            static_cast<double>(rand32) /
            static_cast<double>((std::numeric_limits<uint32_t>::max)());
        delay = capped * (0.5 + 0.5 * fraction);
    }
    return delay;
}

void WebSocketClientImpl::scheduleReconnect()
{
    if (stop_.load(std::memory_order_relaxed))
        return;
    if (reconnectScheduled_.exchange(true, std::memory_order_acq_rel))
        return;
    const double delay = reconnectDelaySeconds();
    reconnectAttempt_.fetch_add(1, std::memory_order_relaxed);
    loop_->runAfter(delay,
                    [weakPtr = std::weak_ptr<WebSocketClientImpl>(
                         shared_from_this())]() {
                        auto self = weakPtr.lock();
                        if (!self)
                            return;
                        self->reconnectScheduled_.store(
                            false, std::memory_order_relaxed);
                        self->reconnect();
                    });
}

void WebSocketClientImpl::reconnect()
{
    if (stop_.load(std::memory_order_relaxed))
        return;
    tcpClientPtr_.reset();
    websockConnPtr_.reset();
    upgraded_ = false;
    if (dnsResolved_ && !domain_.empty())
    {
        // Drop the cached IP so connectToServerInLoop re-resolves the
        // domain; otherwise the client stays pinned to the first IP it
        // ever saw for its entire lifetime.
        serverAddr_ = ultrantor::InetAddress(domain_,
                                             serverAddr_.toPort());
        dnsResolved_ = false;
    }
    connectToServerInLoop();
}

WebSocketClientImpl::WebSocketClientImpl(ultrantor::EventLoop *loop,
                                         const ultrantor::InetAddress &addr,
                                         bool useSSL,
                                         bool validateCert)
    : loop_(loop),
      serverAddr_(addr),
      useSSL_(useSSL),
      validateCert_(validateCert)
{
    if (addr.isUnspecified())
    {
        LOG_ERROR << "Bad IP passed to WebSocket client";
    }
    else
    {
        domain_ = addr.toIp();
    }
}

WebSocketClientImpl::WebSocketClientImpl(ultrantor::EventLoop *loop,
                                         const std::string &hostString,
                                         bool validateCert)
    : loop_(loop), validateCert_(validateCert)
{
    auto lowerHost = hostString;
    std::transform(lowerHost.begin(),
                   lowerHost.end(),
                   lowerHost.begin(),
                   [](unsigned char c) { return tolower(c); });
    if (lowerHost.compare(0, 6, "wss://") == 0)
    {
        useSSL_ = true;
        lowerHost = lowerHost.substr(6);
    }
    else if (lowerHost.compare(0, 5, "ws://") == 0)
    {
        useSSL_ = false;
        lowerHost = lowerHost.substr(5);
    }
    else
    {
        return;
    }
    {
        const auto authorityEnd = lowerHost.find('/');
        const auto atPos = lowerHost.find('@');
        if (atPos != std::string::npos &&
            (authorityEnd == std::string::npos || atPos < authorityEnd))
        {
            LOG_WARN << "WebSocketClient host string contains unsupported "
                        "userinfo; rejecting";
            return;
        }
    }
    auto pos = lowerHost.find(']');
    if (lowerHost[0] == '[' && pos != std::string::npos)
    {
        domain_ = lowerHost.substr(1, pos - 1);
        if (lowerHost[pos + 1] == ':')
        {
            auto portStr = lowerHost.substr(pos + 2);
            pos = portStr.find('/');
            if (pos != std::string::npos)
            {
                portStr = portStr.substr(0, pos);
            }
            auto port = atoi(portStr.c_str());
            if (port > 0 && port < 65536)
            {
                serverAddr_ = InetAddress(domain_, port, true);
            }
        }
        else
        {
            if (useSSL_)
            {
                serverAddr_ = InetAddress(domain_, 443, true);
            }
            else
            {
                serverAddr_ = InetAddress(domain_, 80, true);
            }
        }
    }
    else
    {
        auto pos = lowerHost.find(':');
        if (pos != std::string::npos)
        {
            domain_ = lowerHost.substr(0, pos);
            auto portStr = lowerHost.substr(pos + 1);
            pos = portStr.find('/');
            if (pos != std::string::npos)
            {
                portStr = portStr.substr(0, pos);
            }
            auto port = atoi(portStr.c_str());
            if (port > 0 && port < 65536)
            {
                serverAddr_ = InetAddress(domain_, port);
            }
        }
        else
        {
            domain_ = lowerHost;
            pos = domain_.find('/');
            if (pos != std::string::npos)
            {
                domain_ = domain_.substr(0, pos);
            }
            if (useSSL_)
            {
                serverAddr_ = InetAddress(domain_, 443);
            }
            else
            {
                serverAddr_ = InetAddress(domain_, 80);
            }
        }
    }
    LOG_TRACE << "userSSL=" << useSSL_ << " domain=" << domain_;
}

void WebSocketClientImpl::sendReq(const ultrantor::TcpConnectionPtr &connPtr)
{
    ultrantor::MsgBuffer buffer;
    assert(upgradeRequest_);
    auto implPtr = static_cast<HttpRequestImpl *>(upgradeRequest_.get());
    implPtr->appendToBuffer(&buffer);
    // Build the redacted dump only when trace logging is actually enabled;
    // the LOG_TRACE stream itself is level-guarded but the redaction work
    // below is not.
    if (ultrantor::Logger::logLevel() <= ultrantor::Logger::kTrace)
    {
        std::string_view buf(buffer.peek(), buffer.readableBytes());
        std::string redacted;
        redacted.reserve(buf.size());
        size_t pos = 0;
        while (pos < buf.size())
        {
            auto eol = buf.find('\n', pos);
            if (eol == std::string_view::npos)
                eol = buf.size();
            const auto line = buf.substr(pos, eol - pos);
            const auto startsWithCi = [](std::string_view text,
                                         std::string_view prefix) {
                if (text.size() < prefix.size())
                    return false;
                for (size_t i = 0; i < prefix.size(); ++i)
                {
                    if (std::tolower(
                            static_cast<unsigned char>(text[i])) !=
                        std::tolower(static_cast<unsigned char>(prefix[i])))
                        return false;
                }
                return true;
            };
            if (startsWithCi(line, "authorization:") ||
                startsWithCi(line, "proxy-authorization:"))
            {
                const auto colon = line.find(':');
                redacted.append(line.substr(0, colon + 1));
                redacted.append(" ***");
            }
            else
            {
                redacted.append(line);
            }
            if (eol < buf.size())
                redacted.push_back('\n');
            pos = eol + 1;
        }
        LOG_TRACE << "Send request:" << redacted;
    }
    connPtr->send(std::move(buffer));
}

void WebSocketClientImpl::connectToServer(
    const HttpRequestPtr &request,
    const WebSocketRequestCallback &callback)
{
    assert(callback);
    reconnectAttempt_.store(0, std::memory_order_relaxed);
    if (loop_->isInLoopThread())
    {
        upgradeRequest_ = request;
        requestCallback_ = callback;
        connectToServerInLoop();
    }
    else
    {
        auto thisPtr = shared_from_this();
        loop_->queueInLoop([request, callback, thisPtr] {
            thisPtr->upgradeRequest_ = request;
            thisPtr->requestCallback_ = callback;
            thisPtr->connectToServerInLoop();
        });
    }
}

void WebSocketClientImpl::setCertPath(const std::string &cert,
                                      const std::string &key)
{
    clientCertPath_ = cert;
    clientKeyPath_ = key;
}

void WebSocketClientImpl::addSSLConfigs(
    const std::vector<std::pair<std::string, std::string>> &sslConfCmds)
{
    for (const auto &cmd : sslConfCmds)
    {
        sslConfCmds_.push_back(cmd);
    }
}

WebSocketClientPtr WebSocketClient::newWebSocketClient(const std::string &ip,
                                                       uint16_t port,
                                                       bool useSSL,
                                                       ultrantor::EventLoop *loop,
                                                       bool validateCert)
{
    bool isIpv6 = ip.find(':') == std::string::npos ? false : true;
    return std::make_shared<WebSocketClientImpl>(
        loop == nullptr ? HttpAppFrameworkImpl::instance().getLoop() : loop,
        ultrantor::InetAddress(ip, port, isIpv6),
        useSSL,
        validateCert);
}

WebSocketClientPtr WebSocketClient::newWebSocketClient(
    const std::string &hostString,
    ultrantor::EventLoop *loop,
    bool validateCert)
{
    return std::make_shared<WebSocketClientImpl>(
        loop == nullptr ? HttpAppFrameworkImpl::instance().getLoop() : loop,
        hostString,
        validateCert);
}
