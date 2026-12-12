#include "HttpClientImpl.h"
#include "HttpAppFrameworkImpl.h"
#include "HttpRequestImpl.h"
#include "HttpResponseImpl.h"
#include "HttpResponseParser.h"

#include <drogon/config.h>
#include <drogon/plugins/Tracing.h>
#include <drogon/plugins/HeaderPropagator.h>
#include <drogon/utils/Utilities.h>
#include <stdlib.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <unordered_map>
#include <stdexcept>
#include <string_view>
#include <utility>

using namespace trantor;
using namespace drogon;
using namespace std::placeholders;

TLSPolicyPtr HttpClientImpl::makeTlsPolicy() const
{
    auto policy = TLSPolicy::defaultClientPolicy();
    policy->setValidate(validateCert_)
        .setHostname(domain_)
        .setConfCmds(sslConfCmds_)
        .setCertPath(clientCertPath_)
        .setKeyPath(clientKeyPath_);
    return policy;
}

std::string HttpClientImpl::connectionKey() const
{
    // Pool identity: resolved endpoint + TLS mode + proxy target.
    // One HttpClientImpl is bound to one endpoint, so in practice
    // the key is constant per instance; it still guards reuse after
    // a DNS re-resolution changes the peer address.
    std::string key = connectAddress().toIpPort();
    key += useSSL_ ? "|tls" : "|plain";
    if (proxy_)
        key += "|proxy:" + proxy_->targetAuthority;
    key += "|host:" + domain_;
    return key;
}

HttpClientImpl::ConnectionPtr HttpClientImpl::createConnection(
    const InetAddress &address)
{
    auto conn = std::make_shared<Connection>();
    conn->key = connectionKey();
    conn->tcpClient =
        std::make_shared<TcpClient>(loop_, address, "httpClient");
    activeConns_.push_back(conn);
    LOG_TRACE << "New TcpClient," << address.toIpPort();

    if (useSSL_ && !usesTunnel() && utils::supportsTls())
    {
        LOG_TRACE << "domain=" << domain_;
        conn->tcpClient->enableSSL(makeTlsPolicy());
    }

    std::weak_ptr<HttpClientImpl> weakPtr = shared_from_this();
    std::weak_ptr<Connection> weakConn = conn;
    // Resolve (client, connection) only while this connection is
    // still tracked (active or pooled); events for dropped
    // connections are ignored.
    auto resolve =
        [weakPtr, weakConn]() -> std::pair<HttpClientImplPtr, ConnectionPtr> {
        auto self = weakPtr.lock();
        auto state = weakConn.lock();
        if (!self || !state)
            return {};
        for (const auto &c : self->activeConns_)
            if (c == state)
                return {self, state};
        for (const auto &c : self->idleConns_)
            if (c == state)
                return {self, state};
        return {};
    };
    conn->tcpClient->setSockOptCallback([weakPtr](int fd) {
        auto thisPtr = weakPtr.lock();
        if (!thisPtr)
            return;
        if (thisPtr->sockOptCallback_)
            thisPtr->sockOptCallback_(fd);
    });
    conn->tcpClient->setConnectionCallback(
        [resolve](const TcpConnectionPtr &connPtr) {
            auto [thisPtr, conn] = resolve();
            if (!thisPtr)
                return;
            if (connPtr->connected())
            {
                conn->established = true;
                auto parser = std::make_shared<HttpResponseParser>(connPtr);
                connPtr->setContext(parser);
                LOG_TRACE << "Connection established!";
                if (thisPtr->usesTunnel())
                {
                    parser->setMaxHeaderSize(64 * 1024);
                    const auto &proxy = *thisPtr->proxy_;
                    auto request = "CONNECT " + proxy.targetAuthority;
                    if (!proxy.targetPortSpecified)
                        request += ":" + std::to_string(thisPtr->port());
                    request += " HTTP/1.1\r\nHost: " + proxy.targetAuthority +
                               "\r\n\r\n";
                    thisPtr->bytesSent_ += request.size();
                    connPtr->send(std::move(request));
                }
                else
                {
                    thisPtr->dispatchRequests();
                }
            }
            else
            {
                LOG_TRACE << "connection disconnect";
                thisPtr->onConnectionClosed(conn, connPtr);
            }
        });
    conn->tcpClient->setConnectionErrorCallback([resolve]() {
        auto [thisPtr, conn] = resolve();
        if (thisPtr)
            thisPtr->failConnection(conn, ReqResult::BadServerAddress);
    });
    conn->tcpClient->setMessageCallback(
        [resolve](const TcpConnectionPtr &connPtr, MsgBuffer *msg) {
            auto [thisPtr, conn] = resolve();
            if (thisPtr)
                thisPtr->onRecvMessage(conn, connPtr, msg);
        });
    conn->tcpClient->setSSLErrorCallback([resolve](SSLError err) {
        auto [thisPtr, conn] = resolve();
        if (!thisPtr)
            return;
        if (err == trantor::SSLError::kSSLHandshakeError)
            thisPtr->failConnection(conn, ReqResult::HandshakeError);
        else if (err == trantor::SSLError::kSSLInvalidCertificate)
            thisPtr->failConnection(conn, ReqResult::InvalidCertificate);
        else if (err == trantor::SSLError::kSSLProtocolError)
            thisPtr->failConnection(conn, ReqResult::EncryptionFailure);
        else
        {
            LOG_FATAL << "Invalid value for SSLError";
            abort();
        }
    });
    conn->tcpClient->connect();
    return conn;
}

void HttpClientImpl::onProxyConnectResponse(const ConnectionPtr &conn,
                                            const TcpConnectionPtr &connPtr,
                                            MsgBuffer *msg)
{
    auto parser = connPtr->getContext<HttpResponseParser>();
    while (msg->readableBytes() != 0)
    {
        const auto size = msg->readableBytes();
        const bool parsed = parser->parseResponse(msg, true);
        bytesReceived_ += size - msg->readableBytes();
        if (!parsed)
        {
            failConnection(conn, ReqResult::BadResponse);
            return;
        }
        if (!parser->gotAll())
            return;

        const auto code =
            static_cast<int>(parser->responseImpl()->statusCode());
        parser->reset();
        if (code >= 100 && code < 200 && code != k101SwitchingProtocols)
            continue;
        if (code < 200 || code >= 300)
        {
            failConnection(conn, ReqResult::BadResponse);
            return;
        }

        parser->setMaxHeaderSize(0);
        std::weak_ptr<Connection> weakConn = conn;
        connPtr->startEncryption(
            makeTlsPolicy(),
            false,
            [weakPtr = weak_from_this(),
             weakConn](const TcpConnectionPtr &connection) {
                auto thisPtr = weakPtr.lock();
                auto state = weakConn.lock();
                if (thisPtr && state && state->tcpClient &&
                    state->tcpClient->connection() == connection &&
                    connection->connected())
                {
                    state->tunnelReady = true;
                    thisPtr->dispatchRequests();
                }
            });
        return;
    }
}

HttpClientImpl::HttpClientImpl(trantor::EventLoop *loop,
                               const trantor::InetAddress &addr,
                               bool useSSL,
                               bool validateCert)
    : loop_(loop),
      serverAddr_(addr),
      useSSL_(useSSL),
      validateCert_(validateCert)
{
    if (!addr.isUnspecified())
    {
        domain_ = addr.toIp();
        isDomainName_ = false;
    }
}

HttpClientImpl::HttpClientImpl(trantor::EventLoop *loop,
                               const std::string &hostString,
                               bool validateCert)
    : loop_(loop), validateCert_(validateCert)
{
    auto lowerHost = hostString;
    std::transform(lowerHost.begin(),
                   lowerHost.end(),
                   lowerHost.begin(),
                   [](unsigned char c) { return tolower(c); });
    if (lowerHost.find("https://") == 0)
    {
        useSSL_ = true;
        lowerHost = lowerHost.substr(8);
    }
    else if (lowerHost.find("http://") == 0)
    {
        useSSL_ = false;
        lowerHost = lowerHost.substr(7);
    }
    else
    {
        return;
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
    if (serverAddr_.isUnspecified())
    {
        isDomainName_ = true;
    }
    LOG_TRACE << "userSSL=" << useSSL_ << " domain=" << domain_;
}

namespace
{
struct HttpEndpoint
{
    std::string host;
    InetAddress address;
    bool secure;
    bool portSpecified;
};

HttpEndpoint parseHttpEndpoint(std::string url, bool allowHttps)
{
    std::transform(url.begin(), url.end(), url.begin(), [](unsigned char ch) {
        return tolower(ch);
    });
    const bool secure = allowHttps && url.compare(0, 8, "https://") == 0;
    if (!secure && url.compare(0, 7, "http://") != 0)
        throw std::invalid_argument("Invalid HTTP endpoint scheme");

    std::string_view authority(url);
    authority.remove_prefix(secure ? 8 : 7);
    if (!authority.empty() && authority.back() == '/')
        authority.remove_suffix(1);

    const bool ipv6 = !authority.empty() && authority.front() == '[';
    std::string_view host;
    if (ipv6)
    {
        const auto end = authority.find(']');
        if (end == std::string_view::npos)
            throw std::invalid_argument("Invalid IPv6 endpoint");
        host = authority.substr(1, end - 1);
    }
    else
    {
        host = authority.substr(0, authority.find(':'));
    }
    authority.remove_prefix(host.size() + (ipv6 ? 2 : 0));
    const auto *validHostCharacters =
        ipv6 ? "0123456789abcdef:." : "abcdefghijklmnopqrstuvwxyz0123456789-._";
    if (host.empty() ||
        host.find_first_not_of(validHostCharacters) != std::string_view::npos)
        throw std::invalid_argument("Invalid HTTP endpoint host");

    uint16_t port = secure ? 443 : 80;
    const bool portSpecified = !authority.empty();
    if (portSpecified)
    {
        const auto end = authority.data() + authority.size();
        const auto parsed = std::from_chars(authority.data() + 1, end, port);
        if (authority.front() != ':' || parsed.ec != std::errc() ||
            parsed.ptr != end || port == 0)
            throw std::invalid_argument("Invalid HTTP endpoint port");
    }

    const std::string hostname(host);
    const InetAddress address(hostname, port, ipv6);
    if (ipv6 && address.isUnspecified())
        throw std::invalid_argument("Invalid IPv6 endpoint");
    return {hostname, address, secure, portSpecified};
}
}

HttpClientImpl::HttpClientImpl(trantor::EventLoop *loop,
                               const std::string &hostString,
                               const std::string &proxyUrl,
                               bool validateCert)
    : loop_(loop), validateCert_(validateCert)
{
    auto destination = parseHttpEndpoint(hostString, true);
    auto proxy = parseHttpEndpoint(proxyUrl, false);
    serverAddr_ = destination.address;
    domain_ = std::move(destination.host);
    useSSL_ = destination.secure;

    auto authority = serverAddr_.isIpV6() ? "[" + domain_ + "]" : domain_;
    if (destination.portSpecified)
        authority += ":" + std::to_string(port());
    proxy_.emplace(Proxy{std::move(proxy.host),
                         proxy.address,
                         std::move(authority),
                         destination.portSpecified});
}

HttpClientImpl::~HttpClientImpl()
{
    LOG_TRACE << "Deconstruction HttpClient";
    if (resolverPtr_ && !(loop_->isInLoopThread()))
    {
        loop_->queueInLoop([resolverPtr = std::move(resolverPtr_)]() {});
    }
}

namespace
{
// W3C injection, evaluated on the caller thread in sendRequest():
// the loop thread that later runs sendRequestInLoop() is usually a
// different thread and would not hold the server handler context.
// A user-set traceparent wins outright (tracestate/baggage are
// then not mixed in from our context). With no active context on
// this thread nothing is invented here. Retries resend the same
// request object, so they carry this one CLIENT span id.
void injectTraceHeaders(const HttpRequestPtr &req)
{
    if (!req || !req->getHeader("traceparent").empty())
        return;
    const auto *current = drogon::utils::getCurrentTraceContext();
    if (!current)
        return;
    drogon::utils::TraceContext child;
    if (!drogon::utils::makeChildTraceContext(*current, child))
    {
        LOG_ERROR << "HttpClient: CSPRNG failure, no traceparent injected";
        return;
    }
    req->addHeader("traceparent",
                   drogon::utils::formatTraceparent(child));
    if (!child.tracestate.empty() &&
        req->getHeader("tracestate").empty())
    {
        req->addHeader("tracestate", child.tracestate);
    }
    if (!child.baggage.empty() && req->getHeader("baggage").empty())
    {
        req->addHeader("baggage", child.baggage);
    }
}
}  // namespace

void HttpClientImpl::sendRequest(const drogon::HttpRequestPtr &req,
                                 const drogon::HttpReqCallback &callback,
                                 double timeout)
{
    injectTraceHeaders(req);
    drogon::utils::injectPropagatedHeaders(req);
    auto thisPtr = shared_from_this();
    loop_->runInLoop([thisPtr, req, callback = callback, timeout]() mutable {
        thisPtr->sendRequestInLoop(req, std::move(callback), timeout);
    });
}

void HttpClientImpl::sendRequest(const drogon::HttpRequestPtr &req,
                                 drogon::HttpReqCallback &&callback,
                                 double timeout)
{
    injectTraceHeaders(req);
    drogon::utils::injectPropagatedHeaders(req);
    auto thisPtr = shared_from_this();
    loop_->runInLoop(
        [thisPtr, req, callback = std::move(callback), timeout]() mutable {
            thisPtr->sendRequestInLoop(req, std::move(callback), timeout);
        });
}

struct RequestCallbackParams
{
    RequestCallbackParams(HttpReqCallback &&cb, HttpClientImplPtr client)
        : callback(std::move(cb)), clientPtr(std::move(client))
    {
    }

    drogon::HttpReqCallback callback;
    HttpClientImplPtr clientPtr;
    bool timeoutFlag{false};
};

struct TimedRequestCallback
{
    std::shared_ptr<RequestCallbackParams> params;

    void operator()(ReqResult result, const HttpResponsePtr &response) const
    {
        if (params->timeoutFlag)
            return;

        params->timeoutFlag = true;
        auto client = std::move(params->clientPtr);
        auto callback = std::exchange(params->callback, {});
        callback(result, response);
    }
};

void HttpClientImpl::sendRequestInLoop(const HttpRequestPtr &req,
                                       HttpReqCallback &&callback,
                                       double timeout)
{
    if (timeout <= 0)
    {
        auto callbackWithClient =
            [thisPtr = shared_from_this(),
             callback = std::move(callback)](ReqResult result,
                                             const HttpResponsePtr &response) {
                callback(result, response);
            };
        sendRequestInLoop(req, std::move(callbackWithClient));
        return;
    }

    auto callbackParamsPtr =
        std::make_shared<RequestCallbackParams>(std::move(callback),
                                                shared_from_this());

    loop_->runAfter(
        timeout,
        [weakCallbackBackPtr =
             std::weak_ptr<RequestCallbackParams>(callbackParamsPtr)] {
            auto callbackParamsPtr = weakCallbackBackPtr.lock();
            if (callbackParamsPtr != nullptr)
            {
                if (callbackParamsPtr->timeoutFlag)
                {
                    return;
                }

                callbackParamsPtr->timeoutFlag = true;
                auto thisPtr = std::move(callbackParamsPtr->clientPtr);
                auto callback = std::exchange(callbackParamsPtr->callback, {});

                for (auto iter = thisPtr->requestsBuffer_.begin();
                     iter != thisPtr->requestsBuffer_.end();
                     ++iter)
                {
                    const auto *queued =
                        iter->callback.target<TimedRequestCallback>();
                    if (queued && queued->params == callbackParamsPtr)
                    {
                        thisPtr->eraseRequest(iter);
                        thisPtr->outstandingRequests_.fetch_sub(
                            1, std::memory_order_relaxed);
                        break;
                    }
                }
                callback(ReqResult::Timeout, nullptr);
            }
        });
    sendRequestInLoop(req, TimedRequestCallback{std::move(callbackParamsPtr)});
}

static bool isValidIpAddr(const trantor::InetAddress &addr)
{
    if (addr.portNetEndian() == 0)
    {
        return false;
    }
    if (!addr.isIpV6())
    {
        return addr.ipNetEndian() != 0;
    }
    auto ipaddr = addr.ip6NetEndian();
    for (int i = 0; i < 4; ++i)
    {
        if (ipaddr[i] != 0)
        {
            return true;
        }
    }
    return false;
}

void HttpClientImpl::sendRequestInLoop(const drogon::HttpRequestPtr &req,
                                       drogon::HttpReqCallback &&callback)
{
    loop_->assertInLoopThread();
    // Per-host in-flight limit (opt-in, default unlimited): fail
    // fast instead of queueing. outstandingRequests_ counts every
    // accepted request until its final callback fires, across
    // retries. The endpoint is per-instance, so this is the host
    // limit.
    const auto inFlightLimit = maxInFlightRequests_.load(
        std::memory_order_relaxed);
    if (inFlightLimit > 0 &&
        outstandingRequests_.load(std::memory_order_relaxed) >=
            inFlightLimit)
    {
        LOG_WARN << "HttpClient in-flight request limit (" << inFlightLimit
                 << ") reached; rejecting request";
        callback(ReqResult::NetworkFailure, nullptr);
        return;
    }
    outstandingRequests_.fetch_add(1, std::memory_order_relaxed);
    for (const auto &header : headers_)
    {
        if (proxy_ && header.first == "proxy-authorization")
            continue;
        if (req->headers().find(header.first) == req->headers().end())
        {
            req->addHeader(header.first, header.second);
        }
    }
    if (!static_cast<drogon::HttpRequestImpl *>(req.get())->passThrough())
    {
        if (req->getHeader("connection").empty())
            req->addHeader("connection", "Keep-Alive");
        if (!userAgent_.empty() && req->getHeader("user-agent").empty())
            req->addHeader("user-agent", userAgent_);
    }
    if (req->getHeader("host").empty())
    {
        if (proxy_)
        {
            req->addHeader("host", proxy_->targetAuthority);
        }
        else if (onDefaultPort())
        {
            req->addHeader("host", host());
        }
        else
        {
            req->addHeader("host", host() + ":" + std::to_string(port()));
        }
    }

    for (auto &cookie : validCookies_)
    {
        if ((cookie.expiresDate().microSecondsSinceEpoch() == 0 ||
             cookie.expiresDate() > trantor::Date::now()) &&
            (cookie.path().empty() || req->path().find(cookie.path()) == 0))
        {
            req->addCookie(cookie.key(), cookie.value());
        }
    }

    enqueueRequest(req, std::move(callback));
    dispatchRequests();
}

void HttpClientImpl::connectToEndpoint()
{
    loop_->assertInLoopThread();
    if (dns_ || requestsBuffer_.empty())
        return;
    // Single-flight establishment, as before: while a connection is
    // being established, buffered requests wait for it (or for a
    // pooled connection) instead of spawning parallel connects.
    for (const auto &conn : activeConns_)
    {
        if (!conn->established)
            return;
    }

    if (usesTunnel() && !utils::supportsTls())
    {
        failPendingRequests(ReqResult::HandshakeError);
        return;
    }

    const auto &connectHost = proxy_ ? proxy_->host : domain_;
    const auto &address = connectAddress();
    if (proxy_ ? !address.isUnspecified()
               : (connectHost.empty() || !isDomainName_))
    {
        if (isValidIpAddr(address))
            createConnection(address);
        else
            failPendingRequests(ReqResult::BadServerAddress);
        return;
    }
    dns_ = true;
    if (!resolverPtr_)
    {
        resolverPtr_ = trantor::Resolver::newResolver(
            loop_, dnsCacheTimeout_.load(std::memory_order_relaxed));
    }
    auto thisPtr = shared_from_this();
    resolverPtr_->resolve(
        connectHost, [thisPtr](const trantor::InetAddress &addr) {
            thisPtr->loop_->runInLoop([thisPtr, addr]() {
                auto address = addr;
                address.setPortNetEndian(
                    thisPtr->connectAddress().portNetEndian());
                if (!thisPtr->proxy_)
                    thisPtr->serverAddr_ = address;
                LOG_TRACE << "dns:ip=" << address.toIp();
                thisPtr->dns_ = false;

                if (thisPtr->requestsBuffer_.empty())
                    return;

                if (isValidIpAddr(address))
                {
                    thisPtr->createConnection(address);
                    return;
                }
                thisPtr->failPendingRequests(ReqResult::BadServerAddress);
            });
        });
}

void HttpClientImpl::dispatchRequests()
{
    loop_->assertInLoopThread();
    while (!requestsBuffer_.empty())
    {
        auto conn = checkoutIdleConnection();
        const bool fromPool = conn != nullptr;
        if (!conn)
            conn = findPipeliningConnection();
        if (!conn)
        {
            auto maxTotal = maxPooledConnections_.load(
                std::memory_order_relaxed);
            if (maxTotal == 0)
                maxTotal = 1;
            if (activeConns_.size() + idleConns_.size() < maxTotal)
                connectToEndpoint();
            break;
        }
        auto tcpConn = conn->tcpClient ? conn->tcpClient->connection()
                                       : TcpConnectionPtr{};
        if (!tcpConn || !tcpConn->connected())
        {
            // Selected connection is already dead (server closed an
            // idle pooled connection, disconnect callback raced us):
            // drop it and retry selection. Each iteration either
            // sends, creates a connection, or drops one, so this
            // always progresses.
            dropConnection(conn);
            continue;
        }
        auto pending = std::move(requestsBuffer_.front());
        popFrontRequest();
        sendReq(tcpConn, pending.req);
        InflightRequest entry;
        entry.req = pending.req;
        entry.callback = std::move(pending.callback);
        entry.retriesUsed = pending.retriesUsed;
        entry.sentOnReusedConnection = fromPool;
        conn->inflight.push(std::move(entry));
    }
}

HttpClientImpl::ConnectionPtr HttpClientImpl::checkoutIdleConnection()
{
    loop_->assertInLoopThread();
    const auto key = connectionKey();
    for (auto it = idleConns_.begin(); it != idleConns_.end();)
    {
        auto conn = *it;
        auto tcpConn = conn->tcpClient ? conn->tcpClient->connection()
                                       : TcpConnectionPtr{};
        if (!conn->established || conn->closing || !tcpConn ||
            !tcpConn->connected())
        {
            // Dead idle connection (peer closed it while parked).
            it = idleConns_.erase(it);
            continue;
        }
        if (conn->key != key)
        {
            // Endpoint changed (e.g. DNS re-resolution): keep it
            // parked until idle timeout, never reuse across keys.
            ++it;
            continue;
        }
        idleConns_.erase(it);
        conn->fromPool = true;
        activeConns_.push_back(conn);
        return conn;
    }
    return nullptr;
}

HttpClientImpl::ConnectionPtr HttpClientImpl::findPipeliningConnection()
{
    loop_->assertInLoopThread();
    for (const auto &conn : activeConns_)
    {
        if (!conn->established || conn->closing)
            continue;
        if (usesTunnel() && !conn->tunnelReady)
            continue;
        if (conn->inflight.size() <= pipeliningDepth_)
            return conn;
    }
    return nullptr;
}

void HttpClientImpl::dropConnection(const ConnectionPtr &conn)
{
    loop_->assertInLoopThread();
    const auto eraseFrom = [](std::vector<ConnectionPtr> &list,
                              const ConnectionPtr &conn) {
        std::erase(list, conn);
    };
    eraseFrom(activeConns_, conn);
    eraseFrom(idleConns_, conn);
}

void HttpClientImpl::releaseConnection(const ConnectionPtr &conn)
{
    loop_->assertInLoopThread();
    const auto maxIdle =
        maxIdleConnections_.load(std::memory_order_relaxed);
    const auto idleTimeout =
        poolIdleTimeoutSeconds_.load(std::memory_order_relaxed);
    auto tcpConn = conn->tcpClient ? conn->tcpClient->connection()
                                   : TcpConnectionPtr{};
    if (!conn->inflight.empty() || conn->closing || !conn->established ||
        !tcpConn || !tcpConn->connected() || maxIdle == 0 || idleTimeout == 0)
    {
        dropConnection(conn);
        return;
    }
    size_t idleForKey = 0;
    for (const auto &idle : idleConns_)
        if (idle->key == conn->key)
            ++idleForKey;
    if (idleForKey >= maxIdle)
    {
        dropConnection(conn);
        return;
    }
    dropConnection(conn);  // removes from activeConns_
    conn->fromPool = false;
    conn->idleSince = std::chrono::steady_clock::now();
    idleConns_.push_back(conn);
    // Hard bound on total parked connections: evict oldest first.
    auto maxTotal =
        maxPooledConnections_.load(std::memory_order_relaxed);
    if (maxTotal == 0)
        maxTotal = 1;
    while (idleConns_.size() > maxTotal)
    {
        auto oldest = idleConns_.begin();
        for (auto it = idleConns_.begin(); it != idleConns_.end(); ++it)
            if ((*it)->idleSince < (*oldest)->idleSince)
                oldest = it;
        idleConns_.erase(oldest);
    }
    schedulePoolTimer();
}

void HttpClientImpl::schedulePoolTimer()
{
    loop_->assertInLoopThread();
    if (poolTimerId_ != trantor::InvalidTimerId || idleConns_.empty())
        return;
    const auto timeoutSeconds =
        poolIdleTimeoutSeconds_.load(std::memory_order_relaxed);
    if (timeoutSeconds == 0)
        return;
    auto oldest = idleConns_.front()->idleSince;
    for (const auto &conn : idleConns_)
        oldest = (std::min)(oldest, conn->idleSince);
    const auto deadline =
        oldest + std::chrono::seconds(static_cast<long long>(timeoutSeconds));
    double delay = std::chrono::duration<double>(
                       deadline - std::chrono::steady_clock::now())
                       .count();
    if (delay < 0)
        delay = 0;
    poolTimerId_ = loop_->runAfter(
        delay, [weakPtr = weak_from_this()]() {
            auto self = weakPtr.lock();
            if (!self)
                return;
            self->poolTimerId_ = trantor::InvalidTimerId;
            self->sweepIdleConnections();
        });
}

void HttpClientImpl::sweepIdleConnections()
{
    loop_->assertInLoopThread();
    const auto timeoutSeconds =
        poolIdleTimeoutSeconds_.load(std::memory_order_relaxed);
    if (timeoutSeconds == 0)
    {
        idleConns_.clear();
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto timeout = std::chrono::seconds(
        static_cast<long long>(timeoutSeconds));
    for (auto it = idleConns_.begin(); it != idleConns_.end();)
    {
        if (now - (*it)->idleSince >= timeout)
            it = idleConns_.erase(it);
        else
            ++it;
    }
    schedulePoolTimer();
}

static bool isIdempotentMethod(HttpMethod method)
{
    switch (method)
    {
        case Get:
        case Head:
        case Put:
        case Delete:
        case Options:
            return true;
        default:
            return false;
    }
}

bool HttpClientImpl::scheduleRetryOrFail(InflightRequest entry,
                                         ReqResult result)
{
    if (!entry.req || entry.responseStarted || entry.streamedBytes > 0)
        return false;
    if (result != ReqResult::BadServerAddress &&
        result != ReqResult::HandshakeError &&
        result != ReqResult::NetworkFailure)
        return false;
    const bool idempotent = isIdempotentMethod(entry.req->method());
    if (!idempotent &&
        !retryNonIdempotent_.load(std::memory_order_relaxed))
        return false;
    const size_t budget = maxRetries_.load(std::memory_order_relaxed);
    // Stale pooled connection: it was already dead when reused, so
    // this request never reached the server. One free resend on a
    // fresh connection for idempotent methods, independent of the
    // configured retry budget.
    const bool staleFree = idempotent && entry.sentOnReusedConnection &&
                           entry.retriesUsed == 0 &&
                           result == ReqResult::NetworkFailure;
    if (!staleFree && entry.retriesUsed >= budget)
        return false;
    PendingRequest pending{entry.req, std::move(entry.callback),
                           entry.retriesUsed + 1};
    scheduleRetry(std::move(pending));
    return true;
}

bool HttpClientImpl::scheduleRetryOrFail(PendingRequest entry,
                                         ReqResult result)
{
    InflightRequest inflight;
    inflight.req = entry.req;
    inflight.callback = std::move(entry.callback);
    inflight.retriesUsed = entry.retriesUsed;
    return scheduleRetryOrFail(std::move(inflight), result);
}

void HttpClientImpl::scheduleRetry(PendingRequest &&entry)
{
    loop_->assertInLoopThread();
    // Exponential backoff (200ms doubling from the first retry,
    // capped at 5s) with equal jitter, on the event-loop timer.
    const size_t shift = (std::min)(entry.retriesUsed - 1, size_t{4});
    const double capped = (std::min)(5.0, 0.2 * static_cast<double>(1u << shift));
    double delay = capped * 0.5;
    uint32_t rand32 = 0;
    if (utils::secureRandomBytes(&rand32, sizeof(rand32)))
    {
        delay += capped * 0.5 *
                 (static_cast<double>(rand32) /
                  static_cast<double>((std::numeric_limits<uint32_t>::max)()));
    }
    auto pending = std::make_shared<PendingRequest>(std::move(entry));
    loop_->runAfter(delay,
                    [weakPtr = weak_from_this(), pending]() mutable {
                        auto self = weakPtr.lock();
                        if (!self)
                            return;
                        if (const auto *timed = pending->callback.target<
                                  TimedRequestCallback>())
                        {
                            if (timed->params && timed->params->timeoutFlag)
                            {
                                // User already timed out and was
                                // notified; this request is no longer
                                // in any queue to account for it.
                                self->outstandingRequests_.fetch_sub(
                                    1, std::memory_order_relaxed);
                                return;
                            }
                        }
                        self->requestsBuffer_.push_front(std::move(*pending));
                        self->requestsBufferSize_.fetch_add(
                            1, std::memory_order_relaxed);
                        self->dispatchRequests();
                    });
}

void HttpClientImpl::failPendingRequests(ReqResult result)
{
    loop_->assertInLoopThread();
    auto buffered = std::move(requestsBuffer_);
    requestsBuffer_.clear();
    requestsBufferSize_.fetch_sub(buffered.size(),
                                  std::memory_order_relaxed);
    for (auto &entry : buffered)
    {
        auto pending = std::move(entry);
        const auto callback = pending.callback;
        if (!scheduleRetryOrFail(std::move(pending), result))
        {
            outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
            if (callback)
                callback(result, nullptr);
        }
    }
}

void HttpClientImpl::failConnection(const ConnectionPtr &conn,
                                    ReqResult result)
{
    loop_->assertInLoopThread();
    std::queue<InflightRequest> drained;
    drained.swap(conn->inflight);
    const bool hadInflight = !drained.empty();
    dropConnection(conn);

    while (!drained.empty())
    {
        auto entry = std::move(drained.front());
        drained.pop();
        const auto callback = entry.callback;
        if (!scheduleRetryOrFail(std::move(entry), result))
        {
            outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
            if (callback)
                callback(result, nullptr);
        }
    }

    // Establishment-class failures with nothing else to serve the
    // buffered queue must fail (or retry-schedule) it now, instead
    // of an async hot loop of fresh connect attempts to a dead peer.
    const bool establishmentFailure =
        result == ReqResult::BadServerAddress ||
        result == ReqResult::HandshakeError ||
        result == ReqResult::InvalidCertificate ||
        result == ReqResult::EncryptionFailure;
    bool otherCanServe = !idleConns_.empty();
    for (const auto &other : activeConns_)
        if (other->established)
            otherCanServe = true;
    if (!hadInflight && establishmentFailure && !otherCanServe &&
        !requestsBuffer_.empty())
    {
        failPendingRequests(result);
        return;
    }
    if (!requestsBuffer_.empty())
        dispatchRequests();
}

void HttpClientImpl::onConnectionClosed(const ConnectionPtr &conn,
                                        const trantor::TcpConnectionPtr &connPtr)
{
    loop_->assertInLoopThread();
    auto responseParser = connPtr->getContext<HttpResponseParser>();
    if (responseParser && responseParser->parseResponseOnClose() &&
        responseParser->gotAll() && !conn->inflight.empty())
    {
        auto &front = conn->inflight.front();
        if (front.req->method() == Head)
        {
            responseParser->setForHeadMethod();
        }
        if (streamCallback_)
        {
            auto respImpl = responseParser->responseImpl();
            const auto bodyLen = respImpl->getBodyLength();
            if (bodyLen > 0)
            {
                streamCallback_(respImpl->getBodyData(), bodyLen);
                front.streamedBytes += bodyLen;
                front.responseStarted = true;
                respImpl->setBody(std::string{});
            }
        }
        auto resp = responseParser->responseImpl();
        responseParser->reset();
        auto entry = std::move(conn->inflight.front());
        conn->inflight.pop();
        handleResponse(resp, std::move(entry), conn, connPtr);
        return;
    }
    failConnection(conn, ReqResult::NetworkFailure);
}

void HttpClientImpl::sendReq(const trantor::TcpConnectionPtr &connPtr,
                             const HttpRequestPtr &req)
{
    trantor::MsgBuffer buffer;
    assert(req);
    auto implPtr = static_cast<HttpRequestImpl *>(req.get());
    std::string_view proxyTarget;
    const std::string *proxyAuthorization = nullptr;
    if (proxy_ && !useSSL_)
    {
        proxyTarget = proxy_->targetAuthority;
        auto header = headers_.find("proxy-authorization");
        if (header != headers_.end())
            proxyAuthorization = &header->second;
    }
    implPtr->appendToBuffer(&buffer,
                            proxyTarget,
                            usesTunnel(),
                            proxyAuthorization);
    if (!proxyTarget.empty())
    {
        LOG_TRACE << "Send proxy request: " << buffer.readableBytes()
                  << " bytes";
    }
    else
    {
        LOG_TRACE << "Send request:"
                  << std::string(buffer.peek(), buffer.readableBytes());
    }
    bytesSent_ += buffer.readableBytes();
    connPtr->send(std::move(buffer));
}

bool HttpClientImpl::handleResponse(const HttpResponseImplPtr &resp,
                                    InflightRequest &&entry,
                                    const ConnectionPtr &conn,
                                    const trantor::TcpConnectionPtr &connPtr)
{
    loop_->assertInLoopThread();
    if (!streamCallback_)
    {
        auto &coding = resp->getHeaderBy("content-encoding");
        if (coding == "gzip")
        {
            resp->gunzip();
        }
#ifdef USE_BROTLI
        else if (coding == "br")
        {
            resp->brDecompress();
        }
#endif
#ifdef USE_ZSTD
        else if (coding == "zstd")
        {
            resp->zstdDecompress();
        }
#endif
    }
    else if (entry.streamedBytes > 0 &&
             !resp->getHeader("content-length").empty())
    {
        // Chunked responses: the parser stamps content-length from
        // the (drained) tail body at completion. Correct it to the
        // total streamed byte count. For content-length framed
        // responses this rewrites the same value.
        resp->addHeader("content-length",
                        std::to_string(entry.streamedBytes));
    }
    outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
    handleCookies(resp);
    auto callback = std::move(entry.callback);

    if (conn->closing || !connPtr->connected())
    {
        // Detach this connection's remaining in-flight requests and
        // drop the connection BEFORE invoking the callback: a
        // callback may submit new work, which must not land on the
        // dying connection.
        std::queue<InflightRequest> rest;
        rest.swap(conn->inflight);
        dropConnection(conn);
        if (callback)
            callback(ReqResult::Ok, resp);
        while (!rest.empty())
        {
            auto pending = std::move(rest.front());
            rest.pop();
            const auto cb = pending.callback;
            if (!scheduleRetryOrFail(std::move(pending),
                                     ReqResult::NetworkFailure))
            {
                outstandingRequests_.fetch_sub(1,
                                               std::memory_order_relaxed);
                if (cb)
                    cb(ReqResult::NetworkFailure, nullptr);
            }
        }
        if (!requestsBuffer_.empty())
            dispatchRequests();
        return false;
    }

    if (callback)
        callback(ReqResult::Ok, resp);
    // The callback may have submitted new requests (possibly already
    // dispatched onto this connection); park only if truly idle now.
    if (conn->inflight.empty())
        releaseConnection(conn);
    if (!requestsBuffer_.empty())
        dispatchRequests();
    return true;
}

void HttpClientImpl::onRecvMessage(const ConnectionPtr &conn,
                                   const trantor::TcpConnectionPtr &connPtr,
                                   trantor::MsgBuffer *msg)
{
    loop_->assertInLoopThread();
    if (usesTunnel() && !conn->tunnelReady)
    {
        onProxyConnectResponse(conn, connPtr, msg);
        return;
    }

    auto responseParser = connPtr->getContext<HttpResponseParser>();
    auto msgSize = msg->readableBytes();
    while (msg->readableBytes() > 0)
    {
        if (conn->inflight.empty())
        {
            LOG_ERROR << "More responses than expected!";
            connPtr->shutdown();
            return;
        }
        auto &front = conn->inflight.front();
        if (front.req->method() == Head)
        {
            responseParser->setForHeadMethod();
        }
        if (!responseParser->parseResponse(msg))
        {
            bytesReceived_ += (msgSize - msg->readableBytes());
            failConnection(conn, ReqResult::BadResponse);
            return;
        }
        if (responseParser->shouldCloseConnection())
            conn->closing = true;

        const auto respImpl = responseParser->responseImpl();
        const auto code = static_cast<int>(respImpl->statusCode());
        const bool informational =
            responseParser->gotAll() && code >= 100 && code < 200 &&
            code != k101SwitchingProtocols;
        if (!informational)
        {
            // Any parsed status line means the response has started:
            // retries are forbidden from here on for this request.
            if (code != 0)
                front.responseStarted = true;
            if (streamCallback_)
            {
                const auto bodyLen = respImpl->getBodyLength();
                if (bodyLen > 0)
                {
                    streamCallback_(respImpl->getBodyData(), bodyLen);
                    front.streamedBytes += bodyLen;
                    front.responseStarted = true;
                    respImpl->setBody(std::string{});
                }
            }
            else if (respImpl->getBodyLength() > 0)
            {
                front.responseStarted = true;
            }
        }

        if (responseParser->gotAll())
        {
            auto resp = responseParser->responseImpl();
            resp->setPeerCertificate(connPtr->peerCertificate());
            responseParser->reset();
            bytesReceived_ += (msgSize - msg->readableBytes());
            msgSize = msg->readableBytes();
            if (informational)
            {
                continue;
            }
            auto entry = std::move(conn->inflight.front());
            conn->inflight.pop();
            if (!handleResponse(resp, std::move(entry), conn, connPtr))
                return;
        }
        else
        {
            bytesReceived_ += (msgSize - msg->readableBytes());
            break;
        }
    }
}

HttpClientPtr HttpClient::newHttpClient(const std::string &ip,
                                        uint16_t port,
                                        bool useSSL,
                                        trantor::EventLoop *loop,
                                        bool validateCert)
{
    bool isIpv6 = ip.find(':') == std::string::npos ? false : true;
    return std::make_shared<HttpClientImpl>(
        loop == nullptr ? HttpAppFrameworkImpl::instance().getLoop() : loop,
        trantor::InetAddress(ip, port, isIpv6),
        useSSL,
        validateCert);
}

HttpClientPtr HttpClient::newHttpClient(const std::string &hostString,
                                        trantor::EventLoop *loop,
                                        bool validateCert)
{
    return std::make_shared<HttpClientImpl>(
        loop == nullptr ? HttpAppFrameworkImpl::instance().getLoop() : loop,
        hostString,
        validateCert);
}

HttpClientPtr HttpClient::newHttpClientWithProxy(const std::string &hostString,
                                                 const std::string &proxyUrl,
                                                 trantor::EventLoop *loop,
                                                 bool validateCert)
{
    return std::make_shared<HttpClientImpl>(
        loop == nullptr ? HttpAppFrameworkImpl::instance().getLoop() : loop,
        hostString,
        proxyUrl,
        validateCert);
}

// (Former global onError() is replaced by failConnection() /
// failPendingRequests() above: failures are now scoped to the
// connection they belong to, with retry evaluation per request.)

void HttpClientImpl::handleCookies(const HttpResponseImplPtr &resp)
{
    loop_->assertInLoopThread();
    if (!enableCookies_ ||
        (proxy_ && !useSSL_ &&
         resp->statusCode() == k407ProxyAuthenticationRequired))
        return;
    for (auto &iter : resp->getCookies())
    {
        auto &cookie = iter.second;
        if (!cookie.domain().empty() && cookie.domain() != domain_)
        {
            continue;
        }
        if (cookie.isSecure())
        {
            if (useSSL_)
            {
                validCookies_.emplace_back(cookie);
            }
        }
        else
        {
            validCookies_.emplace_back(cookie);
        }
    }
}

void HttpClientImpl::setCertPath(const std::string &cert,
                                 const std::string &key)
{
    clientCertPath_ = cert;
    clientKeyPath_ = key;
}

void HttpClientImpl::addSSLConfigs(
    const std::vector<std::pair<std::string, std::string>> &sslConfCmds)
{
    for (const auto &cmd : sslConfCmds)
    {
        sslConfCmds_.push_back(cmd);
    }
}

void HttpClientImpl::setStreamCallback(StreamCallback callback)
{
    streamCallback_ = std::move(callback);
}

// Enforce idle-pool caps on the loop thread after a setter shrinks
// them: evict oldest parked connections beyond either cap.
void HttpClientImpl::trimIdlePool()
{
    loop_->assertInLoopThread();
    const auto maxIdle =
        maxIdleConnections_.load(std::memory_order_relaxed);
    auto maxTotal =
        maxPooledConnections_.load(std::memory_order_relaxed);
    if (maxTotal == 0)
        maxTotal = 1;
    std::unordered_map<std::string, size_t> idlePerKey;
    for (auto it = idleConns_.begin(); it != idleConns_.end();)
    {
        if (idlePerKey[(*it)->key]++ >= maxIdle)
            it = idleConns_.erase(it);
        else
            ++it;
    }
    while (idleConns_.size() > maxTotal)
    {
        auto oldest = idleConns_.begin();
        for (auto it = idleConns_.begin(); it != idleConns_.end(); ++it)
            if ((*it)->idleSince < (*oldest)->idleSince)
                oldest = it;
        idleConns_.erase(oldest);
    }
    if (idleConns_.empty() && poolTimerId_ != trantor::InvalidTimerId)
    {
        loop_->invalidateTimer(poolTimerId_);
        poolTimerId_ = trantor::InvalidTimerId;
    }
}

void HttpClientImpl::setMaxIdleConnections(size_t maxIdle)
{
    maxIdleConnections_.store(maxIdle, std::memory_order_relaxed);
    auto trim = [weakPtr = weak_from_this()]() {
        if (auto self = weakPtr.lock())
            self->trimIdlePool();
    };
    if (loop_->isInLoopThread())
        trim();
    else
        loop_->queueInLoop(std::move(trim));
}

void HttpClientImpl::setMaxPooledConnections(size_t maxTotal)
{
    maxPooledConnections_.store(maxTotal, std::memory_order_relaxed);
    auto trim = [weakPtr = weak_from_this()]() {
        if (auto self = weakPtr.lock())
            self->trimIdlePool();
    };
    if (loop_->isInLoopThread())
        trim();
    else
        loop_->queueInLoop(std::move(trim));
}

void HttpClientImpl::setPoolIdleTimeout(std::chrono::seconds timeout)
{
    poolIdleTimeoutSeconds_.store(
        timeout.count() < 0
            ? size_t{0}
            : static_cast<size_t>(timeout.count()),
        std::memory_order_relaxed);
    // A pending sweep timer re-reads the timeout when it fires and
    // reschedules as needed; no immediate action required. Newly
    // parked connections are never retained when the timeout is 0.
}

void HttpClientImpl::setMaxRetries(size_t maxRetries)
{
    maxRetries_.store(maxRetries, std::memory_order_relaxed);
}

void HttpClientImpl::setRetryNonIdempotent(bool allow)
{
    retryNonIdempotent_.store(allow, std::memory_order_relaxed);
}

void HttpClientImpl::setDnsCacheTimeout(size_t seconds)
{
    dnsCacheTimeout_.store(seconds, std::memory_order_relaxed);
    // Drop the resolver so the next resolution recreates it with the
    // new TTL (both trantor resolvers validate their global cache
    // entries against their construction timeout).
    auto dropResolver = [weakPtr = weak_from_this()]() {
        if (auto self = weakPtr.lock())
            self->resolverPtr_.reset();
    };
    if (loop_->isInLoopThread())
        dropResolver();
    else
        loop_->queueInLoop(std::move(dropResolver));
}

void HttpClientImpl::setMaxInFlightRequests(size_t limit)
{
    maxInFlightRequests_.store(limit, std::memory_order_relaxed);
}
