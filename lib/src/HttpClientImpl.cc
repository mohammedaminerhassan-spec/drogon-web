#include "HttpClientImpl.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <ultrantor/utils/Logger.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <string_view>

#include "HttpAppFrameworkImpl.h"
#include "HttpResponseImpl.h"

namespace drogon
{
namespace
{
bool looksLikeIpLiteral(const std::string &host)
{
    if (host.empty())
        return false;
    if (host.find(':') != std::string::npos)
        return true;  // IPv6 literal
    bool digitsAndDots = host.find('.') != std::string::npos;
    for (const char c : host)
    {
        if (!(std::isdigit(static_cast<unsigned char>(c)) || c == '.'))
        {
            digitsAndDots = false;
            break;
        }
    }
    return digitsAndDots;
}

void splitHostString(const std::string &hostString,
                     std::string &host,
                     uint16_t &port,
                     bool &useSSL)
{
    std::string rest = hostString;
    useSSL = false;
    if (rest.rfind("https://", 0) == 0)
    {
        useSSL = true;
        rest = rest.substr(8);
    }
    else if (rest.rfind("http://", 0) == 0)
    {
        rest = rest.substr(7);
    }
    const auto slash = rest.find('/');
    if (slash != std::string::npos)
        rest = rest.substr(0, slash);

    if (!rest.empty() && rest.front() == '[')
    {
        const auto close = rest.find(']');
        host = rest.substr(1, close == std::string::npos ? std::string::npos
                                                        : close - 1);
        port = useSSL ? 443 : 80;
        if (close != std::string::npos && close + 2 <= rest.size() &&
            rest[close + 1] == ':')
            port = static_cast<uint16_t>(std::atoi(rest.c_str() + close + 2));
        return;
    }

    const auto colon = rest.rfind(':');
    if (colon != std::string::npos && rest.find(':') == colon)
    {
        host = rest.substr(0, colon);
        port = static_cast<uint16_t>(std::atoi(rest.c_str() + colon + 1));
    }
    else
    {
        host = rest;
        port = useSSL ? 443 : 80;
    }
    if (host.empty())
        host = "127.0.0.1";
    if (port == 0)
        port = useSSL ? 443 : 80;
}

bool equalsIgnoreCase(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}
}  // namespace

HttpClientImpl::HttpClientImpl(ultrantor::EventLoop *loop,
                               const ultrantor::InetAddress &addr,
                               bool useSSL,
                               bool validateCert)
    : loop_(loop),
      host_(addr.toIp()),
      port_(addr.toPort()),
      useSSL_(useSSL),
      validateCert_(validateCert),
      serverAddr_(addr),
      addrKnown_(true)
{
}

HttpClientImpl::HttpClientImpl(ultrantor::EventLoop *loop,
                               const std::string &hostString,
                               bool validateCert)
    : loop_(loop), validateCert_(validateCert)
{
    splitHostString(hostString, host_, port_, useSSL_);
    if (looksLikeIpLiteral(host_))
    {
        serverAddr_ =
            ultrantor::InetAddress(host_, port_, host_.find(':') != std::string::npos);
        addrKnown_ = true;
    }
}

HttpClientImpl::HttpClientImpl(ultrantor::EventLoop *loop,
                               const std::string &hostString,
                               const std::string &proxyUrl,
                               bool validateCert)
    : HttpClientImpl(loop, hostString, validateCert)
{
    if (!proxyUrl.empty())
    {
        LOG_WARN << "HttpClient proxy '" << proxyUrl
                 << "' ignored: the ultrantor HTTP client has no proxy "
                    "support yet";
    }
}

HttpClientImpl::~HttpClientImpl() = default;

void HttpClientImpl::sendRequest(const HttpRequestPtr &req,
                                 const HttpReqCallback &callback,
                                 double timeout)
{
    sendRequest(req, HttpReqCallback(callback), timeout);
}

void HttpClientImpl::sendRequest(const HttpRequestPtr &req,
                                 HttpReqCallback &&callback,
                                 double timeout)
{
    PendingRequest pending{req, std::move(callback), timeout, 0};
    outstanding_.fetch_add(1, std::memory_order_relaxed);
    loop_->runInLoop([this,
                      self = shared_from_this(),
                      pending = std::move(pending)]() mutable {
        sendRequestInLoop(std::move(pending));
    });
}

bool HttpClientImpl::ensureResolved()
{
    if (addrKnown_)
        return true;
    if (resolving_)
        return false;
    resolving_ = true;
    if (!resolver_)
        resolver_ = ultrantor::Resolver::newResolver(loop_);
    resolver_->resolve(
        host_,
        [this, self = shared_from_this()](
            const std::vector<ultrantor::InetAddress> &addrs) {
            resolving_ = false;
            if (!addrs.empty())
            {
                serverAddr_ = addrs.front();
                addrKnown_ = true;
            }
            auto waiting = std::move(waitingForResolve_);
            waitingForResolve_.clear();
            for (auto &pending : waiting)
            {
                if (addrKnown_)
                    sendRequestInLoop(std::move(pending));
                else
                    onResponse(std::move(pending),
                               ultrantor::http::ClientError::kConnectionFailed,
                               nullptr);
            }
        });
    return false;
}

void HttpClientImpl::ensureHttp1Client()
{
    if (client_ || !addrKnown_)
        return;
    ultrantor::TLSPolicyPtr policy;
    if (useSSL_)
    {
        policy = ultrantor::TLSPolicy::defaultClientPolicy(host_);
        policy->setValidate(validateCert_);
        if (!sslConfCmds_.empty())
            policy->setConfCmds(sslConfCmds_);
        if (!certPath_.empty())
            policy->setCertPath(certPath_).setKeyPath(keyPath_);
    }
    client_ = std::make_shared<ultrantor::http::HttpClient>(loop_,
                                                            serverAddr_,
                                                            useSSL_,
                                                            policy);
    if (maxResponseBodySize_ > 0)
    {
        auto limits = client_->parserLimits();
        limits.maxBodyBytes = maxResponseBodySize_;
        client_->setParserLimits(limits);
    }
}

void HttpClientImpl::ensureH2Client()
{
    if (h2Session_ || h2TcpClient_ || h2Unavailable_)
        return;
    h2Connecting_ = true;
    auto tcpClient = std::make_shared<ultrantor::TcpClient>(
        loop_, serverAddr_, "drogonHttpClient");
    if (useSSL_)
    {
        auto policy = ultrantor::TLSPolicy::defaultClientPolicy(host_);
        policy->setValidate(validateCert_);
        policy->setAlpnProtocols({"h2", "http/1.1"});
        if (!sslConfCmds_.empty())
            policy->setConfCmds(sslConfCmds_);
        if (!certPath_.empty())
            policy->setCertPath(certPath_).setKeyPath(keyPath_);
        tcpClient->enableSSL(std::move(policy));
    }
    std::weak_ptr<HttpClientImpl> weakSelf = shared_from_this();
    tcpClient->setConnectionCallback(
        [weakSelf](const ultrantor::TcpConnectionPtr &conn) {
            auto self = weakSelf.lock();
            if (!self)
                return;
            if (!conn->connected())
            {
                self->onH2Disconnected();
                return;
            }
            const bool negotiatedH2 =
                !self->useSSL_ || conn->applicationProtocol() == "h2";
            if (negotiatedH2)
            {
                self->h2Session_ = ultrantor::http2::Http2ClientSession::create(
                    conn, {}, self->useSSL_);
                if (!self->h2Session_)
                    self->h2Unavailable_ = true;
            }
            else
            {
                self->h2Unavailable_ = true;
            }
            self->h2Connecting_ = false;
            auto waiting = std::move(self->waitingForH2_);
            self->waitingForH2_.clear();
            for (auto &pending : waiting)
                self->sendRequestInLoop(std::move(pending));
        });
    tcpClient->setConnectionErrorCallback([weakSelf]() {
        if (auto self = weakSelf.lock())
            self->onH2Disconnected();
    });
    tcpClient->setMessageCallback(
        [weakSelf](const ultrantor::TcpConnectionPtr &,
                   ultrantor::MsgBuffer *msg) {
            auto self = weakSelf.lock();
            if (self && self->h2Session_)
                self->h2Session_->onMessage(msg);
        });
    h2TcpClient_ = std::move(tcpClient);
    h2TcpClient_->connect();
}

void HttpClientImpl::onH2Disconnected()
{
    h2Connecting_ = false;
    h2TcpClient_.reset();
    if (h2Session_)
    {
        auto session = std::move(h2Session_);
        h2Session_.reset();
        session->onDisconnect();
    }
    auto waiting = std::move(waitingForH2_);
    waitingForH2_.clear();
    for (auto &pending : waiting)
    {
        onResponse(std::move(pending),
                   ultrantor::http::ClientError::kDisconnected,
                   nullptr);
    }
}

void HttpClientImpl::ensureH3Client()
{
    if (h3Client_)
        return;
#ifdef USE_HTTP3
    h3Client_ = ultrantor::http3::Http3Client::create(loop_,
                                                      serverAddr_,
                                                      useSSL_);
    if (h3Client_)
    {
        if (!certPath_.empty())
            h3Client_->setTlsCredentials(certPath_, keyPath_);
        h3Client_->connect();
    }
#endif
}

ultrantor::http::HttpClientRequest HttpClientImpl::buildUreq(
    const PendingRequest &pending)
{
    ultrantor::http::HttpClientRequest ureq;
    ureq.method = pending.req->methodString();
    std::string path(pending.req->path());
    const std::string &query = pending.req->query();
    if (!query.empty())
        path += "?" + query;
    ureq.path = std::move(path);

    ureq.host = host_;
    if ((useSSL_ && port_ != 443) || (!useSSL_ && port_ != 80))
        ureq.host += ":" + std::to_string(port_);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &header : defaultHeaders_)
            ureq.headers.push_back(header);
        for (const auto &kv : pending.req->headers())
            ureq.headers.emplace_back(kv.first, kv.second);
        if (!userAgent_.empty())
            ureq.headers.emplace_back("user-agent", userAgent_);
        if (cookiesEnabled_ && !cookies_.empty())
        {
            std::string cookieHeader;
            for (const auto &kv : cookies_)
            {
                if (!cookieHeader.empty())
                    cookieHeader += "; ";
                cookieHeader += kv.second.key() + "=" + kv.second.value();
            }
            ureq.headers.emplace_back("cookie", std::move(cookieHeader));
        }
    }

    ureq.body = std::string(pending.req->body());
    ureq.keepAlive = true;
    ureq.timeoutSeconds = pending.timeout > 0 ? pending.timeout : 60.0;
    return ureq;
}

void HttpClientImpl::sendRequestInLoop(PendingRequest pending)
{
    if (!pending.req)
    {
        onResponse(std::move(pending),
                   ultrantor::http::ClientError::kParseError,
                   nullptr);
        return;
    }
    if (!ensureResolved())
    {
        waitingForResolve_.push_back(std::move(pending));
        return;
    }

    if (http3Enabled_)
    {
        ensureH3Client();
        if (h3Client_)
        {
            auto ureq = buildUreq(pending);
            bytesSent_.fetch_add(ureq.method.size() + ureq.path.size() +
                                     ureq.body.size(),
                                 std::memory_order_relaxed);
            h3Client_->sendRequest(
                std::move(ureq),
                [self = shared_from_this(),
                 pending = std::move(pending)](
                    ultrantor::http3::ClientError err,
                    const ultrantor::http::HttpResponseView *resp) mutable {
                    self->onResponse(
                        std::move(pending),
                        static_cast<ultrantor::http::ClientError>(
                            static_cast<std::uint8_t>(err)),
                        resp);
                });
            return;
        }
        // HTTP/3 engine unavailable: fall through to HTTP/1.1.
    }

    if (http2Enabled_ && !h2Unavailable_)
    {
        if (h2Session_)
        {
            auto ureq = buildUreq(pending);
            bytesSent_.fetch_add(ureq.method.size() + ureq.path.size() +
                                     ureq.body.size(),
                                 std::memory_order_relaxed);
            h2Session_->sendRequest(
                std::move(ureq),
                [self = shared_from_this(),
                 pending = std::move(pending)](
                    ultrantor::http2::ClientError err,
                    const ultrantor::http::HttpResponseView *resp) mutable {
                    self->onResponse(
                        std::move(pending),
                        static_cast<ultrantor::http::ClientError>(
                            static_cast<std::uint8_t>(err)),
                        resp);
                });
            return;
        }
        ensureH2Client();
        if (h2Connecting_ || h2TcpClient_)
        {
            waitingForH2_.push_back(std::move(pending));
            return;
        }
        // Connection setup failed synchronously: fall through to HTTP/1.1.
    }

    ensureHttp1Client();
    auto ureq = buildUreq(pending);
    bytesSent_.fetch_add(
        ureq.method.size() + ureq.path.size() + ureq.body.size(),
        std::memory_order_relaxed);
    client_->sendRequest(
        std::move(ureq),
        [self = shared_from_this(),
         pending = std::move(pending)](
            ultrantor::http::ClientError err,
            const ultrantor::http::HttpResponseView *resp) mutable {
            self->onResponse(std::move(pending), err, resp);
        });
}


void HttpClientImpl::onResponse(PendingRequest pending,
                                ultrantor::http::ClientError err,
                                const ultrantor::http::HttpResponseView *resp)
{
    outstanding_.fetch_sub(1, std::memory_order_relaxed);

    if (err != ultrantor::http::ClientError::kOk || resp == nullptr)
    {
        ReqResult result = ReqResult::BadResponse;
        switch (err)
        {
            case ultrantor::http::ClientError::kTimeout:
                result = ReqResult::Timeout;
                break;
            case ultrantor::http::ClientError::kConnectionFailed:
                result = ReqResult::BadServerAddress;
                break;
            case ultrantor::http::ClientError::kDisconnected:
                result = ReqResult::NetworkFailure;
                break;
            default:
                result = ReqResult::BadResponse;
                break;
        }
        pending.callback(result, nullptr);
        return;
    }

    bytesReceived_.fetch_add(resp->body.size(), std::memory_order_relaxed);

    Version version = Version::kHttp11;
    if (resp->version == "HTTP/1.0")
        version = Version::kHttp10;

    // Cookies first: they may matter for the redirect hop below.
    if (cookiesEnabled_)
    {
        auto storeCookie = [this](std::string_view value) {
            const auto semi = value.find(';');
            const auto pair = value.substr(0, semi);
            const auto eq = pair.find('=');
            if (eq == std::string_view::npos || eq == 0)
                return;
            std::string key(pair.substr(0, eq));
            std::string val(pair.substr(eq + 1));
            std::lock_guard<std::mutex> lock(mutex_);
            cookies_[key] = Cookie(std::move(key), std::move(val));
        };
        for (std::size_t i = 0; i < resp->inlineHeaderCount; ++i)
        {
            if (equalsIgnoreCase(resp->inlineHeaders[i].name, "set-cookie"))
                storeCookie(resp->inlineHeaders[i].value);
        }
        for (const auto &header : resp->extraHeaders)
        {
            if (equalsIgnoreCase(header.name, "set-cookie"))
                storeCookie(header.value);
        }
    }

    // Simple same-host redirect following (ultrantor's client does not
    // follow redirects itself).
    if (followRedirects_ && pending.redirectHops < followRedirectMaxHops_ &&
        (resp->statusCode == 301 || resp->statusCode == 302 ||
         resp->statusCode == 303 || resp->statusCode == 307 ||
         resp->statusCode == 308))
    {
        std::string_view location;
        for (std::size_t i = 0; i < resp->inlineHeaderCount; ++i)
        {
            if (equalsIgnoreCase(resp->inlineHeaders[i].name, "location"))
                location = resp->inlineHeaders[i].value;
        }
        for (const auto &header : resp->extraHeaders)
        {
            if (location.empty() && equalsIgnoreCase(header.name, "location"))
                location = header.value;
        }
        if (!location.empty())
        {
            std::string target(location);
            if (target.rfind("http://", 0) == 0 || target.rfind("https://", 0) == 0)
            {
                std::string redirectHost;
                uint16_t redirectPort = 0;
                bool redirectSsl = false;
                splitHostString(target, redirectHost, redirectPort, redirectSsl);
                if (redirectHost != host_)
                {
                    // Cross-host redirect: hand the response to the caller.
                    target.clear();
                }
                else
                {
                    const auto schemeEnd = target.find("://");
                    const auto pathStart = target.find('/', schemeEnd + 3);
                    target = pathStart == std::string::npos ? "/"
                                                           : target.substr(pathStart);
                }
            }
            if (!target.empty())
            {
                pending.req->setPath(target);
                pending.redirectHops++;
                // The response for this hop was already accounted above.
                outstanding_.fetch_add(1, std::memory_order_relaxed);
                sendRequestInLoop(std::move(pending));
                return;
            }
        }
    }

    auto response = std::make_shared<HttpResponseImpl>(
        static_cast<HttpStatusCode>(resp->statusCode), CT_NONE);
    response->setVersion(version);
    response->setBody(std::string(resp->body));
    for (std::size_t i = 0; i < resp->inlineHeaderCount; ++i)
    {
        response->addHeader(std::string(resp->inlineHeaders[i].name),
                            std::string(resp->inlineHeaders[i].value));
    }
    for (const auto &header : resp->extraHeaders)
    {
        response->addHeader(std::string(header.name), std::string(header.value));
    }

    StreamCallback streamCallback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        streamCallback = streamCallback_;
    }
    if (streamCallback && !resp->body.empty())
    {
        // The ultrantor client delivers complete responses; the stream
        // callback receives the body in one piece.
        streamCallback(resp->body.data(), resp->body.size());
    }

    pending.callback(ReqResult::Ok, response);
}

void HttpClientImpl::setPipeliningDepth(size_t depth)
{
    (void)depth;  // pipelining policy lives in ultrantor
}

void HttpClientImpl::enableCookies(bool flag)
{
    std::lock_guard<std::mutex> lock(mutex_);
    cookiesEnabled_ = flag;
}

void HttpClientImpl::addCookie(const std::string &key,
                               const std::string &value)
{
    std::lock_guard<std::mutex> lock(mutex_);
    cookies_[key] = Cookie(key, value);
}

void HttpClientImpl::addCookie(const Cookie &cookie)
{
    std::lock_guard<std::mutex> lock(mutex_);
    cookies_[cookie.key()] = cookie;
}

void HttpClientImpl::addHeader(std::string field, const std::string &value)
{
    std::lock_guard<std::mutex> lock(mutex_);
    defaultHeaders_.emplace_back(std::move(field), value);
}

void HttpClientImpl::setUserAgent(const std::string &userAgent)
{
    std::lock_guard<std::mutex> lock(mutex_);
    userAgent_ = userAgent;
}

void HttpClientImpl::setCertPath(const std::string &cert,
                                 const std::string &key)
{
    certPath_ = cert;
    keyPath_ = key;
}

void HttpClientImpl::addSSLConfigs(
    const std::vector<std::pair<std::string, std::string>> &sslConfCmds)
{
    sslConfCmds_ = sslConfCmds;
}

void HttpClientImpl::setStreamCallback(StreamCallback callback)
{
    std::lock_guard<std::mutex> lock(mutex_);
    streamCallback_ = std::move(callback);
}

void HttpClientImpl::setMaxIdleConnections(size_t maxIdle)
{
    (void)maxIdle;
}

void HttpClientImpl::setMaxPooledConnections(size_t maxTotal)
{
    (void)maxTotal;
}

void HttpClientImpl::setPoolIdleTimeout(std::chrono::seconds timeout)
{
    (void)timeout;
}

void HttpClientImpl::setMaxPooledBytes(size_t maxBytes)
{
    (void)maxBytes;
}

void HttpClientImpl::setMaxRetries(size_t maxRetries)
{
    (void)maxRetries;
}

void HttpClientImpl::setRetryNonIdempotent(bool allow)
{
    (void)allow;
}

void HttpClientImpl::setConnectTimeout(double seconds)
{
    connectTimeout_ = seconds;
}

double HttpClientImpl::connectTimeout() const
{
    return connectTimeout_;
}

void HttpClientImpl::setDnsCacheTimeout(size_t seconds)
{
    (void)seconds;
}

void HttpClientImpl::setMaxInFlightRequests(size_t limit)
{
    (void)limit;
}

void HttpClientImpl::setMaxResponseBodySize(size_t maxBytes)
{
    maxResponseBodySize_ = maxBytes;
}

void HttpClientImpl::setHttp2Enabled(bool enabled)
{
    http2Enabled_ = enabled;
    if (enabled)
        h2Unavailable_ = false;
}

void HttpClientImpl::setHttp3Enabled(bool enabled)
{
    http3Enabled_ = enabled;
}

void HttpClientImpl::setFollowRedirects(bool enabled, size_t maxHops)
{
    followRedirects_ = enabled;
    followRedirectMaxHops_ = maxHops;
}

void HttpClientImpl::setSockOptCallback(std::function<void(int)> cb)
{
    sockOptCallback_ = std::move(cb);
}

}  // namespace drogon

namespace drogon
{
HttpClientPtr HttpClient::newHttpClient(const std::string &ip,
                                        uint16_t port,
                                        bool useSSL,
                                        ultrantor::EventLoop *loop,
                                        bool validateCert)
{
    return std::make_shared<HttpClientImpl>(
        loop == nullptr ? HttpAppFrameworkImpl::instance().getLoop() : loop,
        ultrantor::InetAddress(ip, port, ip.find(':') != std::string::npos),
        useSSL,
        validateCert);
}

HttpClientPtr HttpClient::newHttpClient(const std::string &hostString,
                                        ultrantor::EventLoop *loop,
                                        bool validateCert)
{
    return std::make_shared<HttpClientImpl>(
        loop == nullptr ? HttpAppFrameworkImpl::instance().getLoop() : loop,
        hostString,
        validateCert);
}

HttpClientPtr HttpClient::newHttpClientWithProxy(
    const std::string &hostString,
    const std::string &proxyUrl,
    ultrantor::EventLoop *loop,
    bool validateCert)
{
    return std::make_shared<HttpClientImpl>(
        loop == nullptr ? HttpAppFrameworkImpl::instance().getLoop() : loop,
        hostString,
        proxyUrl,
        validateCert);
}
}  // namespace drogon
