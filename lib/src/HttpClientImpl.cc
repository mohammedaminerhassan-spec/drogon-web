#include "HttpClientImpl.h"
#include "HttpAppFrameworkImpl.h"
#include "HttpFileUploadRequest.h"
#include "HttpRequestImpl.h"
#include "HttpResponseImpl.h"
#include "HttpResponseParser.h"

#ifdef USE_HTTP3
#if defined(__has_include)
#if __has_include("http3/Http3Client.h")
#define DROGON_HTTPCLIENT_HAVE_HTTP3_CLIENT 1
#include "http3/Http3Client.h"
#endif
#endif
#endif

#include <drogon/config.h>
#include <drogon/plugins/Tracing.h>
#include <drogon/plugins/HeaderPropagator.h>
#include <drogon/utils/Utilities.h>
#include <stdlib.h>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <unordered_map>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

using namespace trantor;
using namespace drogon;
using namespace std::placeholders;

namespace
{
template <typename ReqImpl, typename = void>
struct AppendToIovecs4Trait : std::false_type
{
};
template <typename ReqImpl>
struct AppendToIovecs4Trait<
    ReqImpl,
    std::void_t<decltype(std::declval<const ReqImpl &>().appendToIovecs(
        std::declval<std::vector<trantor::IoSlice> &>(),
        std::declval<std::string_view>(),
        std::declval<bool>(),
        std::declval<const std::string *>()))>> : std::true_type
{
};
template <typename ReqImpl, typename = void>
struct AppendToIovecs1Trait : std::false_type
{
};
template <typename ReqImpl>
struct AppendToIovecs1Trait<
    ReqImpl,
    std::void_t<decltype(std::declval<const ReqImpl &>().appendToIovecs(
        std::declval<std::vector<trantor::IoSlice> &>()))>> : std::true_type
{
};

template <typename ReqImpl, typename ConnPtr>
bool trySendRequestGathered(ReqImpl *reqImpl,
                            const ConnPtr &connPtr,
                            std::string_view proxyTarget,
                            bool tunneled,
                            const std::string *proxyAuthorization,
                            size_t &totalBytes)
{
    totalBytes = 0;
    if constexpr (AppendToIovecs4Trait<ReqImpl>::value)
    {
        std::vector<trantor::IoSlice> slices;
        reqImpl->appendToIovecs(slices,
                                proxyTarget,
                                tunneled,
                                proxyAuthorization);
        if (slices.empty())
            return false;
        for (const auto &slice : slices)
        {
            if (slice.data != nullptr)
                totalBytes += slice.size;
        }
        if (totalBytes == 0)
            return false;
        connPtr->sendv(std::move(slices));
        return true;
    }
    else if constexpr (AppendToIovecs1Trait<ReqImpl>::value)
    {
        if (!proxyTarget.empty() || tunneled || proxyAuthorization != nullptr)
            return false;
        std::vector<trantor::IoSlice> slices;
        reqImpl->appendToIovecs(slices);
        if (slices.empty())
            return false;
        for (const auto &slice : slices)
        {
            if (slice.data != nullptr)
                totalBytes += slice.size;
        }
        if (totalBytes == 0)
            return false;
        connPtr->sendv(std::move(slices));
        return true;
    }
    else
    {
        (void)reqImpl;
        (void)connPtr;
        (void)proxyTarget;
        (void)tunneled;
        (void)proxyAuthorization;
        return false;
    }
}
}

static bool isIdempotentMethod(HttpMethod method);
TLSPolicyPtr HttpClientImpl::makeTlsPolicy() const
{
    auto policy = TLSPolicy::defaultClientPolicy();
    policy->setValidate(validateCert_)
        .setHostname(domain_)
        .setConfCmds(sslConfCmds_)
        .setCertPath(clientCertPath_)
        .setKeyPath(clientKeyPath_);
#ifdef USE_HTTP2
    if (http2Enabled_.load(std::memory_order_relaxed))
    {
        policy->setAlpnProtocols({"h2", "http/1.1"});
    }
#endif
    return policy;
}

const std::string &HttpClientImpl::connectionKey()
{
    loop_->assertInLoopThread();
    const bool h2 = http2Enabled_.load(std::memory_order_relaxed);
    if (!keyCacheValid_ || keyCacheHttp2_ != h2)
    {
        std::string key = connectAddress().toIpPort();
        key += useSSL_ ? "|tls" : "|plain";
        if (h2)
        {
            key += useSSL_ ? "|h2cand" : (proxy_ ? "" : "|h2c");
        }
        if (proxy_)
            key += "|proxy:" + proxy_->targetAuthority;
        key += "|host:" + domain_;
        if (useSSL_)
        {
            key += validateCert_ ? "|vcert:1" : "|vcert:0";
            key += "|cert:" + clientCertPath_ + "|" + clientKeyPath_;
            uint64_t confHash = 1469598103934665603ULL;
            const auto mixBytes = [&confHash](const std::string &text) {
                for (const unsigned char ch : text)
                {
                    confHash ^= ch;
                    confHash *= 1099511628211ULL;
                }
                confHash ^= 0xffULL;
                confHash *= 1099511628211ULL;
            };
            for (const auto &cmd : sslConfCmds_)
            {
                mixBytes(cmd.first);
                mixBytes(cmd.second);
            }
            key += "|sslconf:" + std::to_string(sslConfCmds_.size()) + ":" +
                   std::to_string(confHash);
        }
        keyCache_ = std::move(key);
        keyCacheHttp2_ = h2;
        keyCacheValid_ = true;
    }
    return keyCache_;
}

void HttpClientImpl::refreshHostCache()
{
    auto snapshot = std::make_shared<const std::string>(
        domain_.empty() ? serverAddr_.toIp() : domain_);
    {
        std::lock_guard<std::mutex> lock(hostMutex_);
        hostCache_ = std::move(snapshot);
    }
    cachedPort_.store(serverAddr_.toPort(), std::memory_order_relaxed);
}

HttpClientImpl::ConnectionPtr HttpClientImpl::createConnection(
    const InetAddress &address,
    uint64_t happyEyeballsGeneration)
{
    auto conn = std::make_shared<Connection>();
    conn->tracked = true;
    conn->owner = weak_from_this();
    conn->happyEyeballsGeneration = happyEyeballsGeneration;
    conn->socketOptionsApplied = sockOptCallback_ != nullptr;
    conn->key = connectionKey();
    conn->http2CleartextCandidate =
        http2Enabled_.load(std::memory_order_relaxed) && !useSSL_ && !proxy_;
    conn->tcpClient =
        std::make_shared<TcpClient>(loop_, address, "httpClient");
#if defined(__linux__)
    conn->tcpClient->setZeroCopyEnabled(true);
#endif
    conn->tcpClient->setConnectTimeout(
        connectTimeoutSeconds_.load(std::memory_order_relaxed));
    activeConns_.push_back(conn);
    LOG_TRACE << "New TcpClient," << address.toIpPort();

    if (useSSL_ && !usesTunnel() && utils::supportsTls())
    {
        LOG_TRACE << "domain=" << domain_;
        conn->tcpClient->enableSSL(makeTlsPolicy());
    }

    std::weak_ptr<HttpClientImpl> weakPtr = shared_from_this();
    std::weak_ptr<Connection> weakConn = conn;
    auto resolve =
        [weakConn]() -> std::pair<HttpClientImplPtr, ConnectionPtr> {
        auto state = weakConn.lock();
        if (!state || !state->tracked)
            return {};
        auto self = state->owner.lock();
        if (!self)
            return {};
        return {self, state};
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
                connPtr->setHighWaterMarkCallback(
                    [](const TcpConnectionPtr &, size_t) {},
                    1024 * 1024);
                if (conn->happyEyeballsGeneration != 0 &&
                    !thisPtr->handleHappyEyeballsEstablished(conn))
                {
                    return;
                }
                LOG_TRACE << "Connection established!";
                bool wantHttp2 = false;
                if (thisPtr->http2Enabled_.load(std::memory_order_relaxed) &&
                    !thisPtr->usesTunnel())
                {
                    wantHttp2 = thisPtr->useSSL_
                                    ? connPtr->applicationProtocol() == "h2"
                                    : conn->http2CleartextCandidate;
                }
                if (wantHttp2)
                {
                    if (thisPtr->installHttp2Session(conn, connPtr))
                    {
                        thisPtr->dispatchRequests();
                    }
                    else
                    {
                        thisPtr->failConnection(
                            conn, ReqResult::NetworkFailure);
                    }
                }
                else
                {
                    auto parser =
                        std::make_shared<HttpResponseParser>(connPtr);
                    parser->setMaxBodySize(
                        thisPtr->streamCallback_
                            ? 0
                            : thisPtr->maxResponseBodySize_.load(
                                  std::memory_order_relaxed));
                    connPtr->setContext(parser);
                    if (thisPtr->usesTunnel())
                    {
                        parser->setMaxHeaderSize(64 * 1024);
                        const auto &proxy = *thisPtr->proxy_;
                        auto request = "CONNECT " + proxy.targetAuthority;
                        if (!proxy.targetPortSpecified)
                            request += ":" + std::to_string(thisPtr->port());
                        request += " HTTP/1.1\r\nHost: " +
                                   proxy.targetAuthority + "\r\n";
                        if (auto it = thisPtr->headers_.find(
                                "proxy-authorization");
                            it != thisPtr->headers_.end() &&
                            !it->second.empty() &&
                            it->second.find_first_of("\r\n") ==
                                std::string::npos)
                        {
                            request += "Proxy-Authorization: " + it->second +
                                       "\r\n";
                        }
                        request += "\r\n";
                        thisPtr->bytesSent_.fetch_add(request.size(),
                                                      std::memory_order_relaxed);
                        connPtr->send(std::move(request));
                    }
                    else
                    {
                        thisPtr->dispatchRequests();
                    }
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
        bytesReceived_.fetch_add(size - msg->readableBytes(),
                                 std::memory_order_relaxed);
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
        parser->setMaxHeaderSize(64 * 1024);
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
                    const bool wantHttp2 =
                        thisPtr->http2Enabled_.load(
                            std::memory_order_relaxed) &&
                        connection->applicationProtocol() == "h2";
                    if (wantHttp2)
                    {
                        if (thisPtr->installHttp2Session(state, connection))
                            thisPtr->dispatchRequests();
                        else
                            thisPtr->failConnection(
                                state, ReqResult::NetworkFailure);
                    }
                    else
                    {
                        thisPtr->dispatchRequests();
                    }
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
    refreshHostCache();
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
        refreshHostCache();
        return;
    }
    {
        const auto authorityEnd = lowerHost.find('/');
        const auto atPos = lowerHost.find('@');
        if (atPos != std::string::npos &&
            (authorityEnd == std::string::npos || atPos < authorityEnd))
        {
            LOG_WARN << "HttpClient host string contains unsupported "
                        "userinfo; rejecting";
            refreshHostCache();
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
    if (serverAddr_.isUnspecified())
    {
        isDomainName_ = true;
    }
    refreshHostCache();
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
        authority += ":" + std::to_string(serverAddr_.toPort());
    proxy_.emplace(Proxy{std::move(proxy.host),
                         proxy.address,
                         std::move(authority),
                         destination.portSpecified});
    refreshHostCache();
}

HttpClientImpl::~HttpClientImpl()
{
    LOG_TRACE << "Deconstruction HttpClient";
    if (resolverPtr_ && loop_ && loop_->isRunning() &&
        !(loop_->isInLoopThread()))
    {
        loop_->queueInLoop([resolverPtr = std::move(resolverPtr_)]() {});
    }
    if (loop_ && loop_->isRunning())
    {
        auto *loopPtr = loop_;
        loop_->queueInLoop([loopPtr]() {
            auto &pool = HttpClientImpl::sharedPoolForLoop(loopPtr);
            const auto now = std::chrono::steady_clock::now();
            for (auto it = pool.begin(); it != pool.end();)
            {
                auto &entries = it->second;
                for (auto eit = entries.begin(); eit != entries.end();)
                {
                    const auto &conn = eit->conn;
                    const auto tcpConn =
                        conn && conn->tcpClient ? conn->tcpClient->connection()
                                                : TcpConnectionPtr{};
                    if (!conn || eit->expiresAt <= now || !tcpConn ||
                        !tcpConn->connected())
                    {
                        if (conn)
                            conn->tracked = false;
                        eit = entries.erase(eit);
                    }
                    else
                    {
                        ++eit;
                    }
                }
                if (entries.empty())
                    it = pool.erase(it);
                else
                    ++it;
            }
        });
    }
}

namespace
{
constexpr const char *kClientSpanAttributeKey = "drogon.clientSpan";

std::shared_ptr<const security::SsrfPolicy> ssrfPolicySnapshot(
    std::mutex &mutex,
    const std::shared_ptr<const security::SsrfPolicy> &slot)
{
    std::lock_guard<std::mutex> lock(mutex);
    return slot;
}
bool ssrfBlocksDestination(std::mutex &mutex,
                           const std::shared_ptr<const security::SsrfPolicy> &slot,
                           const trantor::InetAddress &address,
                           const std::string &configuredHost)
{
    const auto snapshot = ssrfPolicySnapshot(mutex, slot);
    if (!snapshot)
        return false;
    if (security::SsrfGuard::isBlocked(address, *snapshot, configuredHost))
    {
        LOG_WARN << "HttpClient: SSRF guard blocked destination "
                 << address.toIpPort() << " ("
                 << security::SsrfGuard::blockReason(address.toIp(),
                                                     *snapshot)
                 << ") for host '" << configuredHost << "'";
        return true;
    }
    return false;
}
bool ssrfBlocksDestinationLiteral(
    std::mutex &mutex,
    const std::shared_ptr<const security::SsrfPolicy> &slot,
    const std::string &host)
{
    const auto snapshot = ssrfPolicySnapshot(mutex, slot);
    if (!snapshot)
        return false;
    if (security::SsrfGuard::isBlockedIpString(host, *snapshot, host))
    {
        LOG_WARN << "HttpClient: SSRF guard blocked destination literal "
                 << host << " ("
                 << security::SsrfGuard::blockReason(host, *snapshot)
                 << ")";
        return true;
    }
    return false;
}
struct DnsCacheEntry
{
    std::shared_ptr<const std::vector<InetAddress>> addresses;
    std::chrono::steady_clock::time_point expiresAt{};
};

std::mutex &dnsCacheMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, DnsCacheEntry> &dnsCacheMap()
{
    static std::unordered_map<std::string, DnsCacheEntry> cache;
    return cache;
}

std::shared_ptr<const std::vector<InetAddress>> dnsCacheLookup(
    const std::string &host,
    size_t ttlSeconds)
{
    if (ttlSeconds == 0 || host.empty())
        return nullptr;
    std::lock_guard<std::mutex> lock(dnsCacheMutex());
    auto &cache = dnsCacheMap();
    auto it = cache.find(host);
    if (it == cache.end())
        return nullptr;
    if (it->second.expiresAt <= std::chrono::steady_clock::now())
    {
        cache.erase(it);
        return nullptr;
    }
    return it->second.addresses;
}

void dnsCacheInsert(const std::string &host,
                    std::shared_ptr<const std::vector<InetAddress>> stored,
                    std::chrono::steady_clock::time_point expiresAt)
{
    std::lock_guard<std::mutex> lock(dnsCacheMutex());
    auto &cache = dnsCacheMap();
    constexpr size_t kMaxDnsCacheEntries = 1024;
    if (cache.size() >= kMaxDnsCacheEntries && cache.count(host) == 0)
    {
        const auto now = std::chrono::steady_clock::now();
        for (auto it = cache.begin();
             it != cache.end() && cache.size() >= kMaxDnsCacheEntries;)
        {
            if (it->second.expiresAt <= now)
                it = cache.erase(it);
            else
                ++it;
        }
        if (cache.size() >= kMaxDnsCacheEntries)
            cache.erase(cache.begin());
    }
    cache[host] = DnsCacheEntry{std::move(stored), expiresAt};
}

void dnsCacheStore(const std::string &host,
                   const std::vector<InetAddress> &addresses,
                   size_t ttlSeconds)
{
    if (ttlSeconds == 0 || host.empty() || addresses.empty())
        return;
    auto stored = std::make_shared<const std::vector<InetAddress>>(addresses);
    dnsCacheInsert(host,
                   std::move(stored),
                   std::chrono::steady_clock::now() +
                       std::chrono::seconds(
                           static_cast<long long>(ttlSeconds)));
}

void dnsNegativeCacheStore(const std::string &host, size_t ttlSeconds)
{
    if (ttlSeconds == 0 || host.empty())
        return;
    constexpr size_t kMaxNegativeDnsCacheTtlSeconds = 30;
    const size_t negativeTtl =
        (std::min)(ttlSeconds, kMaxNegativeDnsCacheTtlSeconds);
    if (negativeTtl == 0)
        return;
    auto stored = std::make_shared<const std::vector<InetAddress>>();
    dnsCacheInsert(host,
                   std::move(stored),
                   std::chrono::steady_clock::now() +
                       std::chrono::seconds(
                           static_cast<long long>(negativeTtl)));
}

void injectTraceHeaders(const HttpRequestPtr &req)
{
    if (!req || !req->getHeader("traceparent").empty())
        return;
    const auto *current = drogon::utils::getCurrentTraceContext();
    if (!current)
        return;
    const drogon::utils::TraceContext parent = *current;
    drogon::utils::TraceContext child;
    bool haveChild = false;
    if (parent.isValid())
    {
        std::string spanName = "HTTP ";
        if (const char *methodName = req->methodString())
            spanName += methodName;
        auto clientSpan = std::make_shared<drogon::utils::SpanScope>(
            drogon::utils::recordClientSpanStart(std::move(spanName)));
        if (clientSpan->active())
        {
            if (auto attrs = req->attributes())
                attrs->insert(kClientSpanAttributeKey, clientSpan);
            child = clientSpan->context();
            haveChild = true;
            drogon::utils::setCurrentTraceContext(parent);
        }
    }
    if (!haveChild &&
        !drogon::utils::makeChildTraceContext(parent, child))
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
void finishClientSpanForRequest(const HttpRequestPtr &req,
                                uint16_t httpStatus)
{
    if (!req)
        return;
    auto attrs = req->attributes();
    if (!attrs || !attrs->find(kClientSpanAttributeKey))
        return;
    auto scope = attrs->get<std::shared_ptr<drogon::utils::SpanScope>>(
        kClientSpanAttributeKey);
    attrs->erase(kClientSpanAttributeKey);
    if (scope)
        scope->finish(httpStatus);
}
}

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

void HttpClientImpl::armRequestDeadlineTimer()
{
    loop_->assertInLoopThread();
    if (requestDeadlines_.empty())
        return;
    const auto earliest = requestDeadlines_.top().deadline;
    if (requestDeadlineTimerArmed_ &&
        requestDeadlineTimerId_ != trantor::InvalidTimerId &&
        requestDeadlineTimerAt_ == earliest)
    {
        return;
    }
    if (requestDeadlineTimerId_ != trantor::InvalidTimerId)
        loop_->invalidateTimer(requestDeadlineTimerId_);
    double delay = std::chrono::duration<double>(
                       earliest - std::chrono::steady_clock::now())
                       .count();
    if (delay < 0)
        delay = 0;
    requestDeadlineTimerAt_ = earliest;
    requestDeadlineTimerArmed_ = true;
    requestDeadlineTimerId_ = loop_->runAfter(
        delay, [weakPtr = weak_from_this()]() {
            auto self = weakPtr.lock();
            if (!self)
                return;
            self->requestDeadlineTimerId_ = trantor::InvalidTimerId;
            self->requestDeadlineTimerArmed_ = false;
            self->drainRequestDeadlines();
        });
}

void HttpClientImpl::drainRequestDeadlines()
{
    loop_->assertInLoopThread();
    const auto now = std::chrono::steady_clock::now();
    while (!requestDeadlines_.empty() &&
           requestDeadlines_.top().deadline <= now)
    {
        const auto entry = requestDeadlines_.top();
        requestDeadlines_.pop();
        auto params = entry.params.lock();
        if (!params || params->timeoutFlag)
            continue;
        fireRequestDeadline(params);
    }
    armRequestDeadlineTimer();
}

void HttpClientImpl::fireRequestDeadline(
    const std::shared_ptr<RequestCallbackParams> &callbackParamsPtr)
{
    loop_->assertInLoopThread();
    if (callbackParamsPtr->timeoutFlag)
        return;
    callbackParamsPtr->timeoutFlag = true;
    auto thisPtr = std::move(callbackParamsPtr->clientPtr);
    auto callback = std::exchange(callbackParamsPtr->callback, {});

    HttpRequestPtr timedOutReq;
    for (auto iter = thisPtr->requestsBuffer_.begin();
         iter != thisPtr->requestsBuffer_.end();
         ++iter)
    {
        const auto *queued = iter->callback.target<TimedRequestCallback>();
        if (queued && queued->params == callbackParamsPtr)
        {
            timedOutReq = iter->req;
            thisPtr->eraseRequest(iter);
            thisPtr->outstandingRequests_.fetch_sub(
                1, std::memory_order_relaxed);
            break;
        }
    }
    bool cancelledInFlight = false;
    if (!timedOutReq)
    {
        ConnectionPtr matchedConn;
        for (auto &conn : thisPtr->activeConns_)
        {
            bool found = false;
            if (!conn->inflight.empty())
            {
                const auto *timed =
                    conn->inflight.front().callback.target<
                        TimedRequestCallback>();
                found = timed && timed->params == callbackParamsPtr;
            }
            if (!found)
            {
                for (auto &kv : conn->http2Inflight)
                {
                    const auto *timed = kv.second.callback.target<
                        TimedRequestCallback>();
                    if (timed && timed->params == callbackParamsPtr)
                    {
                        found = true;
                        break;
                    }
                }
            }
            if (found)
            {
                matchedConn = conn;
                break;
            }
        }
        if (matchedConn)
        {
            cancelledInFlight = true;
            thisPtr->failConnection(matchedConn, ReqResult::Timeout);
        }
    }
    if (!cancelledInFlight)
    {
        finishClientSpanForRequest(timedOutReq, 0);
    }
    callback(ReqResult::Timeout, nullptr);
}

void HttpClientImpl::sendRequestInLoop(const drogon::HttpRequestPtr &req,
                                       drogon::HttpReqCallback &&callback,
                                       double timeout)
{
    loop_->assertInLoopThread();
    if (timeout > 0)
    {
        auto callbackParamsPtr = std::make_shared<RequestCallbackParams>(
            std::move(callback), shared_from_this());
        // Clamp absurd timeouts so the microsecond cast stays in range.
        const double cappedTimeout = (std::min)(timeout, 31557600.0);
        const auto deadline =
            std::chrono::steady_clock::now() +
            std::chrono::microseconds(static_cast<int64_t>(
                cappedTimeout * 1000000.0));
        requestDeadlines_.push(DeadlineEntry{
            deadline,
            ++requestDeadlineSequence_,
            std::weak_ptr<RequestCallbackParams>(callbackParamsPtr)});
        armRequestDeadlineTimer();
        callback = TimedRequestCallback{std::move(callbackParamsPtr)};
    }
    const auto inFlightLimit = maxInFlightRequests_.load(
        std::memory_order_relaxed);
    if (inFlightLimit > 0 &&
        outstandingRequests_.load(std::memory_order_relaxed) >=
            inFlightLimit)
    {
        LOG_WARN << "HttpClient in-flight request limit (" << inFlightLimit
                 << ") reached; rejecting request";
        finishClientSpanForRequest(req, 0);
        callback(ReqResult::NetworkFailure, nullptr);
        return;
    }
    if (!breakerAllowsRequest())
    {
        LOG_TRACE << "HttpClient circuit breaker is open; failing fast";
        finishClientSpanForRequest(req, 0);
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
            if (domain_.empty())
                req->addHeader("host", serverAddr_.toIp());
            else
                req->addHeader("host", domain_);
        }
        else
        {
            std::string hostHeader =
                domain_.empty() ? serverAddr_.toIp() : domain_;
            hostHeader.push_back(':');
            char portBuf[8];
            const auto portResult = std::to_chars(portBuf,
                                                  portBuf + sizeof(portBuf),
                                                  port());
            hostHeader.append(portBuf,
                              static_cast<size_t>(portResult.ptr -
                                                  portBuf));
            req->addHeader("host", hostHeader);
        }
    }

    const auto cookieNow = trantor::Date::now();
    for (auto &cookie : validCookies_)
    {
        if ((cookie.expiresDate().microSecondsSinceEpoch() == 0 ||
             cookie.expiresDate() > cookieNow) &&
            (cookie.path().empty() || req->path().find(cookie.path()) == 0))
        {
            req->addCookie(cookie.key(), cookie.value());
        }
    }

#ifdef DROGON_HTTPCLIENT_HAVE_HTTP3_CLIENT
#ifdef __cpp_impl_coroutine
    if (http3Enabled_.load(std::memory_order_relaxed) && useSSL_ && !proxy_ &&
        !streamCallback_ &&
        !ssrfPolicySnapshot(ssrfPolicyMutex_, ssrfPolicy_) &&
        req->getHeader("upgrade").empty() &&
        dynamic_cast<HttpFileUploadRequest *>(req.get()) == nullptr &&
        !static_cast<drogon::HttpRequestImpl *>(req.get())->passThrough())
    {
        std::shared_ptr<drogon::http3::Http3Client> client3;
        try
        {
            client3 = drogon::http3::makeHttp3Client(loop_);
        }
        catch (...)
        {
            LOG_TRACE << "HttpClient HTTP/3 setup failed; using "
                         "HTTP/1.1 and HTTP/2 path";
            client3.reset();
        }
        if (client3)
        {
            auto launchHttp3 =
                [](std::shared_ptr<drogon::http3::Http3Client> h3Client,
                   HttpRequestPtr h3Req,
                   std::string h3Host,
                   uint16_t h3Port,
                   double h3Timeout,
                   HttpReqCallback h3Callback,
                   trantor::EventLoop *h3Loop,
                   std::weak_ptr<HttpClientImpl> weakSelf,
                   bool h3Idempotent) mutable -> drogon::AsyncTask {
                HttpResponsePtr h3Resp;
                bool h3Threw = false;
                try
                {
                    h3Resp = co_await h3Client->sendRequest(
                        h3Req, std::move(h3Host), h3Port, h3Timeout);
                }
                catch (...)
                {
                    h3Threw = true;
                }
                h3Loop->runInLoop(
                    [weakSelf, h3Req = std::move(h3Req),
                     h3Callback = std::move(h3Callback),
                     h3Resp = std::move(h3Resp), h3Threw, h3Timeout,
                     h3Idempotent]() mutable {
                        if (auto self = weakSelf.lock())
                        {
                            self->completeHttp3Attempt(h3Req,
                                                       std::move(h3Callback),
                                                       h3Resp,
                                                       h3Threw,
                                                       h3Timeout,
                                                       h3Idempotent);
                        }
                        else if (h3Callback)
                        {
                            h3Callback(h3Resp ? ReqResult::Ok
                                              : ReqResult::NetworkFailure,
                                       h3Resp);
                        }
                    });
            };
            auto http3Task = launchHttp3(client3,
                                         req,
                                         domain_.empty() ? serverAddr_.toIp()
                                                       : domain_,
                                         port(),
                                         timeout,
                                         std::move(callback),
                                         loop_,
                                         weak_from_this(),
                                         isIdempotentMethod(req->method()));
            (void)http3Task;
            return;
        }
    }
#endif
#endif
    enqueueRequest(req, std::move(callback), timeout);
    dispatchRequests();
}

void HttpClientImpl::connectToEndpoint()
{
    loop_->assertInLoopThread();
    if (dns_ || requestsBuffer_.empty())
        return;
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
    if (proxy_ &&
        ssrfBlocksDestinationLiteral(ssrfPolicyMutex_, ssrfPolicy_, domain_))
    {
        failPendingRequests(ReqResult::BadServerAddress, false);
        return;
    }
    const bool literalFastPath =
        !address.isUnspecified() && address.toIp() == connectHost;
    if (proxy_ ? !address.isUnspecified()
               : (connectHost.empty() || !isDomainName_ || literalFastPath))
    {
        if (isValidIpAddr(address))
        {
            if (ssrfBlocksDestination(ssrfPolicyMutex_,
                                       ssrfPolicy_,
                                       address,
                                       connectHost))
            {
                failPendingRequests(ReqResult::BadServerAddress, false);
                return;
            }
            createConnection(address);
        }
        else
            failPendingRequests(ReqResult::BadServerAddress);
        return;
    }
    dns_ = true;
    const auto dnsTtl =
        dnsCacheTimeout_.load(std::memory_order_relaxed);
    if (auto cached = dnsCacheLookup(connectHost, dnsTtl))
    {
        handleResolvedAddresses(*cached);
        return;
    }
    if (!resolverPtr_)
    {
        resolverPtr_ = trantor::Resolver::newResolver(loop_, dnsTtl);
    }
    auto thisPtr = shared_from_this();
    const std::string resolveHost = connectHost;
    try
    {
        resolverPtr_->resolve(
            resolveHost,
            [thisPtr, resolveHost, dnsTtl](
                const std::vector<InetAddress> &addresses) {
                thisPtr->loop_->runInLoop(
                    [thisPtr, resolveHost, dnsTtl, addresses]() {
                        thisPtr->dns_ = false;
                        bool hasValidAddress = false;
                        const auto portNetEndian =
                            thisPtr->connectAddress().portNetEndian();
                        for (auto candidate : addresses)
                        {
                            candidate.setPortNetEndian(portNetEndian);
                            if (isValidIpAddr(candidate))
                            {
                                hasValidAddress = true;
                                break;
                            }
                        }
                        if (hasValidAddress)
                            dnsCacheStore(resolveHost, addresses, dnsTtl);
                        else
                            dnsNegativeCacheStore(resolveHost, dnsTtl);
                        thisPtr->handleResolvedAddresses(addresses);
                    });
            });
    }
    catch (...)
    {
        LOG_TRACE << "HttpClient multi-address resolve failed; "
                     "falling back to single-address resolve";
        resolverPtr_->resolve(
            resolveHost,
            [thisPtr, resolveHost, dnsTtl](const InetAddress &addr) {
                thisPtr->loop_->runInLoop(
                    [thisPtr, resolveHost, dnsTtl, addr]() {
                        thisPtr->dns_ = false;
                        auto address = addr;
                        address.setPortNetEndian(
                            thisPtr->connectAddress().portNetEndian());
                        std::vector<InetAddress> addresses{addr};
                        if (isValidIpAddr(address))
                            dnsCacheStore(resolveHost, addresses, dnsTtl);
                        else
                            dnsNegativeCacheStore(resolveHost, dnsTtl);
                        thisPtr->handleResolvedAddresses(
                            std::move(addresses));
                    });
            });
    }
}

void HttpClientImpl::handleResolvedAddresses(
    std::vector<InetAddress> addresses)
{
    loop_->assertInLoopThread();
    dns_ = false;
    if (requestsBuffer_.empty())
        return;
    const std::string &resolvedHost =
        proxy_ ? proxy_->host : domain_;
    const auto portNetEndian = connectAddress().portNetEndian();
    std::vector<InetAddress> candidates;
    candidates.reserve(addresses.size());
    for (auto &addr : addresses)
    {
        addr.setPortNetEndian(portNetEndian);
        if (!isValidIpAddr(addr))
            continue;
        const auto ipPort = addr.toIpPort();
        bool duplicate = false;
        for (const auto &seen : candidates)
        {
            if (seen.toIpPort() == ipPort)
            {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
            candidates.push_back(addr);
    }
    if (candidates.empty())
    {
        failPendingRequests(ReqResult::BadServerAddress);
        return;
    }
    if (!proxy_)
    {
        serverAddr_ = candidates.front();
        keyCacheValid_ = false;
        refreshHostCache();
    }
    LOG_TRACE << "dns: candidates=" << candidates.size();
    if (candidates.size() == 1)
    {
        const auto &address = candidates.front();
        if (ssrfBlocksDestination(ssrfPolicyMutex_,
                                  ssrfPolicy_,
                                  address,
                                  resolvedHost))
        {
            failPendingRequests(ReqResult::BadServerAddress, false);
            return;
        }
        createConnection(address);
        return;
    }
    std::vector<InetAddress> ipv6;
    std::vector<InetAddress> ipv4;
    for (const auto &candidate : candidates)
    {
        if (candidate.isIpV6())
            ipv6.push_back(candidate);
        else
            ipv4.push_back(candidate);
    }
    std::vector<InetAddress> ordered;
    ordered.reserve(candidates.size());
    for (size_t i = 0; i < ipv6.size() || i < ipv4.size(); ++i)
    {
        if (i < ipv6.size())
            ordered.push_back(ipv6[i]);
        if (i < ipv4.size())
            ordered.push_back(ipv4[i]);
    }
    auto race = std::make_shared<HappyEyeballsRace>();
    race->generation = ++happyEyeballsGenerationCounter_;
    race->candidates = std::move(ordered);
    happyEyeballsRace_ = race;
    launchHappyEyeballsAttempt(race);
}

void HttpClientImpl::launchHappyEyeballsAttempt(
    const std::shared_ptr<HappyEyeballsRace> &race)
{
    loop_->assertInLoopThread();
    const std::string &resolvedHost =
        proxy_ ? proxy_->host : domain_;
    while (race->nextIndex < race->candidates.size())
    {
        const auto candidate = race->candidates[race->nextIndex++];
        if (ssrfBlocksDestination(ssrfPolicyMutex_,
                                  ssrfPolicy_,
                                  candidate,
                                  resolvedHost))
        {
            if (race->attempts.empty() &&
                race->nextIndex >= race->candidates.size())
            {
                race->finished = true;
                if (race->staggerTimer != trantor::InvalidTimerId)
                {
                    loop_->invalidateTimer(race->staggerTimer);
                    race->staggerTimer = trantor::InvalidTimerId;
                }
                if (happyEyeballsRace_ == race)
                    happyEyeballsRace_.reset();
                failPendingRequests(ReqResult::BadServerAddress, false);
                return;
            }
            continue;
        }
        if (!proxy_)
        {
            serverAddr_ = candidate;
            keyCacheValid_ = false;
            refreshHostCache();
        }
        auto conn = createConnection(candidate, race->generation);
        race->attempts.push_back(conn);
        break;
    }
    if (!race->finished && !race->winnerChosen &&
        race->nextIndex < race->candidates.size() &&
        !requestsBuffer_.empty())
    {
        if (race->staggerTimer != trantor::InvalidTimerId)
        {
            loop_->invalidateTimer(race->staggerTimer);
            race->staggerTimer = trantor::InvalidTimerId;
        }
        race->staggerTimer = loop_->runAfter(
            0.25, [weakPtr = weak_from_this(), race]() {
                auto self = weakPtr.lock();
                if (!self)
                    return;
                if (self->happyEyeballsRace_ != race || race->finished ||
                    race->winnerChosen)
                    return;
                if (self->requestsBuffer_.empty())
                    return;
                self->launchHappyEyeballsAttempt(race);
            });
    }
}

void HttpClientImpl::cancelHappyEyeballsConnection(const ConnectionPtr &conn)
{
    loop_->assertInLoopThread();
    dropConnection(conn);
    teardownHttp2Connection(conn);
    if (conn->tcpClient)
    {
        conn->tcpClient->stop();
        conn->tcpClient->disconnect();
    }
}

bool HttpClientImpl::handleHappyEyeballsEstablished(
    const ConnectionPtr &conn)
{
    loop_->assertInLoopThread();
    auto race = happyEyeballsRace_;
    if (!race || race->generation != conn->happyEyeballsGeneration ||
        race->finished || race->winnerChosen)
    {
        cancelHappyEyeballsConnection(conn);
        return false;
    }
    race->winnerChosen = true;
    race->finished = true;
    if (race->staggerTimer != trantor::InvalidTimerId)
    {
        loop_->invalidateTimer(race->staggerTimer);
        race->staggerTimer = trantor::InvalidTimerId;
    }
    for (const auto &attempt : race->attempts)
    {
        if (attempt != conn)
            cancelHappyEyeballsConnection(attempt);
    }
    race->attempts.clear();
    happyEyeballsRace_.reset();
    return true;
}

bool HttpClientImpl::handleHappyEyeballsAttemptFailed(
    const ConnectionPtr &conn,
    ReqResult result)
{
    loop_->assertInLoopThread();
    auto race = happyEyeballsRace_;
    if (!race || race->generation != conn->happyEyeballsGeneration ||
        race->finished || race->winnerChosen)
        return false;
    std::erase(race->attempts, conn);
    dropConnection(conn);
    teardownHttp2Connection(conn);
    if (conn->tcpClient)
        conn->tcpClient->stop();
    if (requestsBuffer_.empty())
    {
        race->finished = true;
        if (race->staggerTimer != trantor::InvalidTimerId)
        {
            loop_->invalidateTimer(race->staggerTimer);
            race->staggerTimer = trantor::InvalidTimerId;
        }
        happyEyeballsRace_.reset();
        return true;
    }
    if (race->nextIndex < race->candidates.size())
    {
        launchHappyEyeballsAttempt(race);
        return true;
    }
    if (!race->attempts.empty())
        return true;
    race->finished = true;
    if (race->staggerTimer != trantor::InvalidTimerId)
    {
        loop_->invalidateTimer(race->staggerTimer);
        race->staggerTimer = trantor::InvalidTimerId;
    }
    happyEyeballsRace_.reset();
    failPendingRequests(result);
    return true;
}

void HttpClientImpl::dispatchRequests()
{
    loop_->assertInLoopThread();
    while (!requestsBuffer_.empty())
    {
        const bool frontIsFileUpload =
            dynamic_cast<HttpFileUploadRequest *>(
                requestsBuffer_.front().req.get()) != nullptr;
        const bool preferHttp2 =
            http2Enabled_.load(std::memory_order_relaxed) &&
            !frontIsFileUpload;

        auto conn = checkoutIdleConnection();
        bool fromPool = conn != nullptr;
        if (conn && conn->http2Session && !preferHttp2)
        {
            if (conn->http2Inflight.empty() &&
                conn->http2Session->activeStreams() == 0)
            {
                releaseConnection(conn);
            }
            conn = nullptr;
            fromPool = false;
        }
        else if (conn && conn->http2Session && preferHttp2 &&
                 !conn->http2Session->canSubmit())
        {
            if (conn->http2Session->isUnavailable())
            {
                dropConnection(conn);
                teardownHttp2Connection(conn);
            }
            else
            {
                releaseConnection(conn);
            }
            conn = nullptr;
            fromPool = false;
        }
        if (!conn && preferHttp2)
        {
            bool http2Full = false;
            conn = findHttp2Connection(http2Full);
            if (!conn && http2Full)
            {
                break;
            }
        }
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
            if (!conn->inflight.empty() || !conn->http2Inflight.empty())
                failConnection(conn, ReqResult::NetworkFailure);
            else
            {
                dropConnection(conn);
                teardownHttp2Connection(conn);
            }
            continue;
        }
        auto pending = std::move(requestsBuffer_.front());
        popFrontRequest();
        if (conn->http2Session)
        {
            sendHttp2Request(conn, tcpConn, std::move(pending), fromPool);
            continue;
        }
        sendReq(tcpConn, pending.req);
        InflightRequest entry;
        entry.req = pending.req;
        entry.callback = std::move(pending.callback);
        entry.retriesUsed = pending.retriesUsed;
        entry.sentOnReusedConnection = fromPool;
        entry.timeout = pending.timeout;
        entry.clientRef = std::move(pending.clientRef);
        armStreamTotalTimer(conn, entry, false, 0);
        conn->inflight.push(std::move(entry));
    }
}

HttpClientImpl::ConnectionPtr HttpClientImpl::checkoutIdleConnection()
{
    loop_->assertInLoopThread();
    ConnectionPtr sharedConn;
    if (tryCheckoutSharedConnection(sharedConn))
        return sharedConn;
    if (idleConns_.empty())
        return nullptr;
    const std::string &key = connectionKey();
    for (auto it = idleConns_.begin(); it != idleConns_.end();)
    {
        auto conn = *it;
        auto tcpConn = conn->tcpClient ? conn->tcpClient->connection()
                                       : TcpConnectionPtr{};
        if (!conn->established || conn->closing || !tcpConn ||
            !tcpConn->connected() ||
            (conn->http2Session &&
             conn->http2Session->isUnavailable()))
        {
            conn->tracked = false;
            teardownHttp2Connection(conn);
            it = idleConns_.erase(it);
            continue;
        }
        if (conn->key != key)
        {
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
        if (conn->http2Session)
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
    conn->tracked = false;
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
    const bool http2Busy =
        conn->http2Session &&
        (conn->http2Session->activeStreams() > 0 ||
         !conn->http2Inflight.empty());
    if (!conn->inflight.empty() || http2Busy || conn->closing ||
        !conn->established || !tcpConn || !tcpConn->connected() ||
        maxIdle == 0 || idleTimeout == 0)
    {
        dropConnection(conn);
        teardownHttp2Connection(conn);
        return;
    }
    if (sharingEligible() && !conn->socketOptionsApplied)
    {
        if (releaseConnectionToSharedPool(conn))
            return;
        dropConnection(conn);
        teardownHttp2Connection(conn);
        return;
    }
    if (idleConns_.size() >= maxIdle)
    {
        size_t idleForKey = 0;
        for (const auto &idle : idleConns_)
            if (idle->key == conn->key)
                ++idleForKey;
        if (idleForKey >= maxIdle)
        {
            dropConnection(conn);
            teardownHttp2Connection(conn);
            return;
        }
    }
    dropConnection(conn);
    conn->fromPool = false;
    conn->idleSince = std::chrono::steady_clock::now();
    conn->retainedBytes = samplePooledConnectionBytes(conn);
    idleConns_.push_back(conn);
    conn->tracked = true;
    auto maxTotal =
        maxPooledConnections_.load(std::memory_order_relaxed);
    if (maxTotal == 0)
        maxTotal = 1;
    while (idleConns_.size() > maxTotal)
    {
        auto oldest = idleConns_.begin();
        (*oldest)->tracked = false;
        teardownHttp2Connection(*oldest);
        idleConns_.erase(oldest);
    }
    evictIdleByBytes();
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
    const auto oldest = idleConns_.front()->idleSince;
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
        for (const auto &idle : idleConns_)
        {
            idle->tracked = false;
            teardownHttp2Connection(idle);
        }
        idleConns_.clear();
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto timeout = std::chrono::seconds(
        static_cast<long long>(timeoutSeconds));
    for (auto it = idleConns_.begin(); it != idleConns_.end();)
    {
        if (now - (*it)->idleSince >= timeout)
        {
            (*it)->tracked = false;
            teardownHttp2Connection(*it);
            it = idleConns_.erase(it);
        }
        else
        {
            break;
        }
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
    disarmStreamTimer(entry);
    const bool retried =
        scheduleRetryOrFailInternal(std::move(entry), result);
    if (!retried)
        recordRequestFailure();
    return retried;
}

bool HttpClientImpl::scheduleRetryOrFailInternal(InflightRequest entry,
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
    const bool staleFree = idempotent && entry.sentOnReusedConnection &&
                           entry.retriesUsed == 0 &&
                           result == ReqResult::NetworkFailure;
    if (!staleFree && entry.retriesUsed >= budget)
        return false;
    PendingRequest pending{entry.req,
                           std::move(entry.callback),
                           entry.retriesUsed + 1,
                           0,
                           std::move(entry.clientRef)};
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
    inflight.clientRef = std::move(entry.clientRef);
    return scheduleRetryOrFail(std::move(inflight), result);
}

void HttpClientImpl::scheduleRetry(PendingRequest &&entry)
{
    loop_->assertInLoopThread();
    const size_t shift = (std::min)(entry.retriesUsed - 1, size_t{4});
    const double capped = (std::min)(5.0, 0.2 * static_cast<double>(1u << shift));
    double delay = capped * 0.5;
    uint32_t rand32 = 0;
    if (utils::secureRandomBytes(&rand32, sizeof(rand32)))
    {
        delay = capped * (static_cast<double>(rand32) /
                          static_cast<double>(
                              (std::numeric_limits<uint32_t>::max)()));
        if (delay < 0.01)
            delay = 0.01;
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
                                finishClientSpanForRequest(pending->req, 0);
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

void HttpClientImpl::failPendingRequests(ReqResult result, bool allowRetry)
{
    loop_->assertInLoopThread();
    [[maybe_unused]] auto selfGuard = weak_from_this().lock();
    auto buffered = std::move(requestsBuffer_);
    requestsBuffer_.clear();
    requestsBufferSize_.fetch_sub(buffered.size(),
                                  std::memory_order_relaxed);
    for (auto &entry : buffered)
    {
        auto pending = std::move(entry);
        const auto callback = pending.callback;
        const auto reqForSpan = pending.req;
        const bool retried =
            allowRetry && scheduleRetryOrFail(std::move(pending), result);
        if (!retried)
        {
            finishClientSpanForRequest(reqForSpan, 0);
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
    [[maybe_unused]] auto selfGuard = weak_from_this().lock();
    if (conn->happyEyeballsGeneration != 0 && !conn->established &&
        handleHappyEyeballsAttemptFailed(conn, result))
    {
        return;
    }
    std::queue<InflightRequest> drained;
    drained.swap(conn->inflight);
    std::vector<Http2ClientSession::DrainedStream> drainedH2;
    if (conn->http2Session)
    {
        drainedH2 = conn->http2Session->failAllStreams(result);
    }
    auto http2Entries = std::move(conn->http2Inflight);
    conn->http2Inflight.clear();
    const bool hadInflight =
        !drained.empty() || !http2Entries.empty();
    dropConnection(conn);
    teardownHttp2Connection(conn);

    drainHttp2Entries(conn,
                      TcpConnectionPtr{},
                      std::move(drainedH2),
                      std::move(http2Entries),
                      result);
    while (!drained.empty())
    {
        auto entry = std::move(drained.front());
        drained.pop();
        const auto callback = entry.callback;
        const auto reqForSpan = entry.req;
        if (!scheduleRetryOrFail(std::move(entry), result))
        {
            finishClientSpanForRequest(reqForSpan, 0);
            outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
            if (callback)
                callback(result, nullptr);
        }
    }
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
    if (conn->http2Session)
    {
        conn->closing = true;
        failConnection(conn, ReqResult::NetworkFailure);
        return;
    }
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
                front.streamedBytes += bodyLen;
                front.responseStarted = true;
                try
                {
                    streamCallback_(respImpl->getBodyData(), bodyLen);
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR << "HttpClient stream callback threw: "
                              << e.what();
                    failConnection(conn, ReqResult::NetworkFailure);
                    return;
                }
                catch (...)
                {
                    LOG_ERROR << "HttpClient stream callback threw an "
                                 "unknown exception";
                    failConnection(conn, ReqResult::NetworkFailure);
                    return;
                }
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

namespace
{
std::string redactCredentialHeadersForLog(std::string_view buf)
{
    const auto startsWithCi = [](std::string_view line,
                                 std::string_view prefix) {
        if (line.size() < prefix.size())
            return false;
        for (size_t i = 0; i < prefix.size(); ++i)
        {
            if (std::tolower(static_cast<unsigned char>(line[i])) !=
                std::tolower(static_cast<unsigned char>(prefix[i])))
                return false;
        }
        return true;
    };
    std::string out;
    out.reserve(buf.size());
    size_t pos = 0;
    while (pos < buf.size())
    {
        auto eol = buf.find('\n', pos);
        if (eol == std::string_view::npos)
            eol = buf.size();
        const auto line = buf.substr(pos, eol - pos);
        if (startsWithCi(line, "authorization:") ||
            startsWithCi(line, "proxy-authorization:"))
        {
            const auto colon = line.find(':');
            out.append(line.substr(0, colon + 1));
            out.append(" ***");
        }
        else
        {
            out.append(line);
        }
        if (eol < buf.size())
            out.push_back('\n');
        pos = eol + 1;
    }
    return out;
}
}

void HttpClientImpl::sendReq(const trantor::TcpConnectionPtr &connPtr,
                             const HttpRequestPtr &req)
{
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
    size_t gatheredBytes = 0;
    if (trySendRequestGathered(implPtr,
                               connPtr,
                               proxyTarget,
                               usesTunnel(),
                               proxyAuthorization,
                               gatheredBytes))
    {
        bytesSent_.fetch_add(gatheredBytes, std::memory_order_relaxed);
        if (!proxyTarget.empty())
        {
            LOG_TRACE << "Send proxy request: " << gatheredBytes << " bytes";
        }
        else
        {
            LOG_TRACE << "Send request: " << gatheredBytes
                      << " bytes (gathered)";
        }
        return;
    }
    auto &buffer = sendScratch_;
    buffer.retrieveAll();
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
                  << redactCredentialHeadersForLog(
                         std::string_view(buffer.peek(),
                                          buffer.readableBytes()));
    }
    bytesSent_.fetch_add(buffer.readableBytes(),
                         std::memory_order_relaxed);
    connPtr->send(buffer);
    buffer.retrieveAll();
}

bool HttpClientImpl::handleResponse(const HttpResponseImplPtr &resp,
                                    InflightRequest &&entry,
                                    const ConnectionPtr &conn,
                                    const trantor::TcpConnectionPtr &connPtr)
{
    loop_->assertInLoopThread();
    [[maybe_unused]] auto selfGuard = weak_from_this().lock();
    disarmStreamTimer(entry);
    const bool overCap = !prepareClientResponse(resp, entry.streamedBytes);
    const auto finalResult =
        overCap ? ReqResult::BadResponse : ReqResult::Ok;
    if (!overCap)
        recordRequestSuccess();
    outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
    handleCookies(resp);
    auto callback = std::move(entry.callback);
    const uint16_t spanStatus =
        resp ? static_cast<uint16_t>(resp->statusCode()) : 0;

    if (conn->closing || !connPtr->connected())
    {
        std::queue<InflightRequest> rest;
        rest.swap(conn->inflight);
        dropConnection(conn);
        finishClientSpanForRequest(entry.req, spanStatus);
        if (callback)
            callback(finalResult, overCap ? nullptr : resp);
        while (!rest.empty())
        {
            auto pending = std::move(rest.front());
            rest.pop();
            const auto cb = pending.callback;
            const auto reqForSpan = pending.req;
            if (!scheduleRetryOrFail(std::move(pending),
                                     ReqResult::NetworkFailure))
            {
                finishClientSpanForRequest(reqForSpan, 0);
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

    finishClientSpanForRequest(entry.req, spanStatus);
    if (callback)
        callback(finalResult, overCap ? nullptr : resp);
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
    if (conn->http2Session)
    {
        conn->http2Session->onMessage(msg);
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
        responseParser->setMaxBodySize(
            streamCallback_ ? 0
                            : maxResponseBodySize_.load(
                                  std::memory_order_relaxed));
        if (!responseParser->parseResponse(msg))
        {
            bytesReceived_.fetch_add(msgSize - msg->readableBytes(),
                                     std::memory_order_relaxed);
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
            if (code != 0)
            {
                front.responseStarted = true;
                noteStreamProgress(conn, front, false, 0);
            }
            if (streamCallback_)
            {
                const auto bodyLen = respImpl->getBodyLength();
                if (bodyLen > 0)
                {
                    front.streamedBytes += bodyLen;
                    front.responseStarted = true;
                    noteStreamProgress(conn, front, false, 0);
                    try
                    {
                        streamCallback_(respImpl->getBodyData(), bodyLen);
                    }
                    catch (const std::exception &e)
                    {
                        LOG_ERROR << "HttpClient stream callback threw: "
                                  << e.what();
                        bytesReceived_.fetch_add(msgSize - msg->readableBytes(),
                                 std::memory_order_relaxed);
                        failConnection(conn, ReqResult::NetworkFailure);
                        return;
                    }
                    catch (...)
                    {
                        LOG_ERROR << "HttpClient stream callback threw "
                                     "an unknown exception";
                        bytesReceived_.fetch_add(msgSize - msg->readableBytes(),
                                 std::memory_order_relaxed);
                        failConnection(conn, ReqResult::NetworkFailure);
                        return;
                    }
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
            bytesReceived_.fetch_add(msgSize - msg->readableBytes(),
                                 std::memory_order_relaxed);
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
            bytesReceived_.fetch_add(msgSize - msg->readableBytes(),
                                 std::memory_order_relaxed);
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
namespace
{
constexpr size_t kMaxStoredCookies = 512;
constexpr size_t kMaxStoredCookieBytes = 64 * 1024;
constexpr size_t kCookieStoredOverheadBytes = 64;

size_t cookieStoredBytes(const Cookie &cookie)
{
    size_t total = kCookieStoredOverheadBytes;
    total += cookie.key().size();
    if (total > kMaxStoredCookieBytes)
        return total;
    total += cookie.value().size();
    if (total > kMaxStoredCookieBytes)
        return total;
    total += cookie.domain().size();
    if (total > kMaxStoredCookieBytes)
        return total;
    total += cookie.path().size();
    return total;
}
}  // namespace

void HttpClientImpl::pruneExpiredCookies()
{
    const auto now = trantor::Date::now();
    size_t expiredBytes = 0;
    for (const auto &cookie : validCookies_)
    {
        const auto expires = cookie.expiresDate().microSecondsSinceEpoch();
        if (expires != 0 && cookie.expiresDate() <= now)
            expiredBytes += cookieStoredBytes(cookie);
    }
    if (expiredBytes == 0)
        return;
    validCookies_.erase(
        std::remove_if(validCookies_.begin(),
                       validCookies_.end(),
                       [now](const Cookie &cookie) {
                           const auto expires =
                               cookie.expiresDate().microSecondsSinceEpoch();
                           return expires != 0 && cookie.expiresDate() <= now;
                       }),
        validCookies_.end());
    validCookiesBytes_ = expiredBytes >= validCookiesBytes_
                             ? 0
                             : validCookiesBytes_ - expiredBytes;
}

void HttpClientImpl::storeCookie(Cookie &&cookie)
{
    const size_t bytes = cookieStoredBytes(cookie);
    if (bytes > kMaxStoredCookieBytes)
    {
        if (!cookieOversizeWarned_)
        {
            cookieOversizeWarned_ = true;
            LOG_WARN << "HttpClient cookie dropped: stored size exceeds "
                        "the cookie jar byte cap";
        }
        return;
    }
    pruneExpiredCookies();
    while (!validCookies_.empty() &&
           (validCookies_.size() >= kMaxStoredCookies ||
            validCookiesBytes_ + bytes > kMaxStoredCookieBytes))
    {
        const size_t frontBytes = cookieStoredBytes(validCookies_.front());
        validCookiesBytes_ = frontBytes >= validCookiesBytes_
                                 ? 0
                                 : validCookiesBytes_ - frontBytes;
        validCookies_.erase(validCookies_.begin());
    }
    validCookiesBytes_ += bytes;
    validCookies_.push_back(std::move(cookie));
}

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
        if (cookie.isSecure() && !useSSL_)
        {
            continue;
        }
        storeCookie(Cookie(cookie));
    }
}

void HttpClientImpl::applyAddSSLConfigs(
    const std::vector<std::pair<std::string, std::string>> &sslConfCmds)
{
    for (const auto &cmd : sslConfCmds)
    {
        sslConfCmds_.push_back(cmd);
    }
    keyCacheValid_ = false;
}
void HttpClientImpl::setCertPath(const std::string &cert,
                                 const std::string &key)
{
    if (!loop_ || loop_->isInLoopThread())
    {
        clientCertPath_ = cert;
        clientKeyPath_ = key;
        keyCacheValid_ = false;
        return;
    }
    loop_->queueInLoop(
        [weakPtr = weak_from_this(), cert, key]() mutable {
            if (auto self = weakPtr.lock())
            {
                self->clientCertPath_ = std::move(cert);
                self->clientKeyPath_ = std::move(key);
                self->keyCacheValid_ = false;
            }
        });
}

void HttpClientImpl::addSSLConfigs(
    const std::vector<std::pair<std::string, std::string>> &sslConfCmds)
{
    if (!loop_ || loop_->isInLoopThread())
    {
        applyAddSSLConfigs(sslConfCmds);
        return;
    }
    loop_->queueInLoop(
        [weakPtr = weak_from_this(), sslConfCmds]() mutable {
            if (auto self = weakPtr.lock())
                self->applyAddSSLConfigs(sslConfCmds);
        });
}

void HttpClientImpl::setStreamCallback(StreamCallback callback)
{
    if (!loop_ || loop_->isInLoopThread())
    {
        streamCallback_ = std::move(callback);
        return;
    }
    loop_->queueInLoop(
        [weakPtr = weak_from_this(),
         callback = std::move(callback)]() mutable {
            if (auto self = weakPtr.lock())
                self->streamCallback_ = std::move(callback);
        });
}
auto HttpClientImpl::resolveTrackedConnection(
    const std::weak_ptr<Connection> &weakConn)
    -> std::pair<HttpClientImplPtr, ConnectionPtr>
{
    auto state = weakConn.lock();
    if (!state || !state->tracked)
        return {};
    auto self = state->owner.lock();
    if (!self)
        return {};
    return {self, state};
}

void HttpClientImpl::teardownHttp2Connection(const ConnectionPtr &conn)
{
    if (!conn->http2Session)
        return;
    conn->http2Session->onDisconnect();
    conn->http2Session.reset();
    conn->http2Capable = false;
    if (conn->tcpClient)
    {
        if (auto tcpConn = conn->tcpClient->connection())
            tcpConn->clearContext();
    }
}

bool HttpClientImpl::installHttp2Session(
    const ConnectionPtr &conn,
    const trantor::TcpConnectionPtr &connPtr)
{
    std::string authority;
    if (proxy_)
    {
        authority = proxy_->targetAuthority;
    }
    else if (onDefaultPort())
    {
        authority = host();
    }
    else
    {
        authority = host() + ":" + std::to_string(port());
    }
    auto session = Http2ClientSession::create(connPtr, authority);
    if (!session)
        return false;

    std::weak_ptr<Connection> weakConn = conn;
    Http2ClientSession::Callbacks callbacks;
    callbacks.onData =
        [weakPtr = weak_from_this(), weakConn](int32_t streamId,
                                               const char *data,
                                               size_t len) {
            auto self = weakPtr.lock();
            if (!self)
                return false;
            auto resolved = self->resolveTrackedConnection(weakConn);
            if (!resolved.first || !resolved.second)
                return false;
            auto entryIt = resolved.second->http2Inflight.find(streamId);
            if (entryIt != resolved.second->http2Inflight.end())
            {
                self->noteStreamProgress(resolved.second,
                                         entryIt->second,
                                         true,
                                         streamId);
            }
            if (!self->streamCallback_)
                return false;
            try
            {
                self->streamCallback_(data, len);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR << "HttpClient stream callback threw: " << e.what();
                return false;
            }
            catch (...)
            {
                LOG_ERROR << "HttpClient stream callback threw an unknown "
                             "exception";
                return false;
            }
            return true;
        };
    callbacks.onComplete =
        [weakPtr = weak_from_this(), weakConn](
            int32_t streamId,
            ReqResult result,
            const HttpResponseImplPtr &resp,
            bool responseStarted,
            size_t streamedBytes) {
            auto self = weakPtr.lock();
            if (!self)
                return;
            auto resolved = self->resolveTrackedConnection(weakConn);
            if (!resolved.first || !resolved.second)
                return;
            auto connState = resolved.second;
            auto it = connState->http2Inflight.find(streamId);
            if (it == connState->http2Inflight.end())
                return;
            auto entry = std::move(it->second);
            connState->http2Inflight.erase(it);
            auto tcpConn = connState->tcpClient
                               ? connState->tcpClient->connection()
                               : TcpConnectionPtr{};
            self->completeHttp2Request(connState,
                                       tcpConn,
                                       std::move(entry),
                                       result,
                                       resp,
                                       responseStarted,
                                       streamedBytes);
        };
    callbacks.onWireBytes =
        [weakConn](size_t sent, size_t received) {
            auto state = weakConn.lock();
            if (!state)
                return;
            if (auto self = state->owner.lock())
            {
                self->bytesSent_.fetch_add(sent,
                                           std::memory_order_relaxed);
                self->bytesReceived_.fetch_add(received,
                                               std::memory_order_relaxed);
            }
        };
    callbacks.onGoAway =
        [weakPtr = weak_from_this(), weakConn](int32_t lastStreamId) {
            auto self = weakPtr.lock();
            if (!self)
                return;
            auto resolved = self->resolveTrackedConnection(weakConn);
            if (resolved.second)
            {
                resolved.second->closing = true;
                LOG_TRACE << "HTTP/2 GOAWAY last_stream_id=" << lastStreamId;
            }
        };
    callbacks.onSettingsChanged =
        [weakPtr = weak_from_this(), weakConn]() {
            auto self = weakPtr.lock();
            if (!self)
                return;
            auto resolved = self->resolveTrackedConnection(weakConn);
            if (resolved.second)
                self->dispatchRequests();
        };
    session->setCallbacks(std::move(callbacks));
    session->setMaxBodySize(
        maxResponseBodySize_.load(std::memory_order_relaxed));

    conn->http2Session = session;
    conn->http2Capable = true;
    connPtr->setContext(session);
    return true;
}

HttpClientImpl::ConnectionPtr HttpClientImpl::findHttp2Connection(bool &full)
{
    loop_->assertInLoopThread();
    full = false;
    for (const auto &conn : activeConns_)
    {
        if (!conn->http2Session || !conn->established || conn->closing)
            continue;
        if (usesTunnel() && !conn->tunnelReady)
            continue;
        if (conn->http2Session->canSubmit())
            return conn;
        if (!conn->http2Session->isUnavailable())
            full = true;
    }
    return nullptr;
}

void HttpClientImpl::sendHttp2Request(const ConnectionPtr &conn,
                                      const trantor::TcpConnectionPtr &connPtr,
                                      PendingRequest &&pending,
                                      bool fromPool)
{
    loop_->assertInLoopThread();
    InflightRequest entry;
    entry.req = pending.req;
    entry.callback = std::move(pending.callback);
    entry.retriesUsed = pending.retriesUsed;
    entry.sentOnReusedConnection = fromPool;
    entry.timeout = pending.timeout;
    entry.clientRef = std::move(pending.clientRef);
    int32_t streamId = 0;
    const bool ok = conn->http2Session &&
                    connPtr &&
                    conn->http2Session->sendRequest(pending.req,
                                                    entry.timeout,
                                                    &streamId);
    if (!ok || streamId <= 0)
    {
        completeHttp2Request(conn,
                             connPtr,
                             std::move(entry),
                             ReqResult::NetworkFailure,
                             nullptr,
                             false,
                             0);
        return;
    }
    auto inserted = conn->http2Inflight.emplace(streamId, std::move(entry));
    if (inserted.second)
        armStreamTotalTimer(conn, inserted.first->second, true, streamId);
}

bool HttpClientImpl::prepareClientResponse(const HttpResponseImplPtr &resp,
                                           size_t streamedBytes)
{
    loop_->assertInLoopThread();
    const auto cap = maxResponseBodySize_.load(std::memory_order_relaxed);
    if (!streamCallback_)
    {
        if (cap > 0 && resp->getBodyLength() > cap)
            return false;
        auto &coding = resp->getHeaderBy("content-encoding");
        bool decodedOk = true;
        if (utils::ci_equals(coding, "gzip"))
        {
            decodedOk = cap > 0 ? resp->gunzipLimited(cap)
                                : (resp->gunzip(), true);
        }
#ifdef USE_BROTLI
        else if (utils::ci_equals(coding, "br"))
        {
            decodedOk = cap > 0 ? resp->brDecompressLimited(cap)
                                : (resp->brDecompress(), true);
        }
#endif
#ifdef USE_ZSTD
        else if (utils::ci_equals(coding, "zstd"))
        {
            decodedOk = cap > 0 ? resp->zstdDecompressLimited(cap)
                                : (resp->zstdDecompress(), true);
        }
#endif
        if (!decodedOk)
            return false;
        if (cap > 0 && resp->getBodyLength() > cap)
            return false;
    }
    else if (streamedBytes > 0 &&
             !resp->getHeaderBy("content-length").empty())
    {
        resp->addHeader("content-length", std::to_string(streamedBytes));
    }
    return true;
}

void HttpClientImpl::completeHttp2Request(const ConnectionPtr &conn,
                                          const trantor::TcpConnectionPtr &connPtr,
                                          InflightRequest &&entry,
                                          ReqResult result,
                                          const HttpResponseImplPtr &resp,
                                          bool responseStarted,
                                          size_t streamedBytes)
{
    loop_->assertInLoopThread();
    [[maybe_unused]] auto selfGuard = weak_from_this().lock();
    disarmStreamTimer(entry);
    entry.responseStarted = entry.responseStarted || responseStarted;
    if (streamedBytes > 0)
        entry.streamedBytes = streamedBytes;
    const auto reqForSpan = entry.req;
    const uint16_t spanStatus =
        resp ? static_cast<uint16_t>(resp->statusCode()) : 0;
    bool overCap = false;
    if (result == ReqResult::Ok && resp)
        overCap = !prepareClientResponse(resp, entry.streamedBytes);
    if (result == ReqResult::Ok && resp && !overCap)
    {
        recordRequestSuccess();
        if (connPtr && !resp->peerCertificate())
            resp->setPeerCertificate(connPtr->peerCertificate());
        outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
        handleCookies(resp);
        auto callback = std::move(entry.callback);
        finishClientSpanForRequest(reqForSpan, spanStatus);
        if (callback)
            callback(ReqResult::Ok, resp);
    }
    else
    {
        const auto callback = entry.callback;
        const auto failResult =
            overCap ? ReqResult::BadResponse : result;
        if (!scheduleRetryOrFail(std::move(entry), failResult))
        {
            finishClientSpanForRequest(reqForSpan, spanStatus);
            outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
            if (callback)
                callback(failResult, nullptr);
        }
    }
    if (conn->tracked && conn->http2Inflight.empty() &&
        (!conn->http2Session ||
         conn->http2Session->activeStreams() == 0))
    {
        if (conn->closing)
        {
            dropConnection(conn);
            teardownHttp2Connection(conn);
        }
        else
        {
            releaseConnection(conn);
        }
    }
    if (!requestsBuffer_.empty())
        dispatchRequests();
}

void HttpClientImpl::drainHttp2Entries(
    const ConnectionPtr &conn,
    const trantor::TcpConnectionPtr &connPtr,
    std::vector<Http2ClientSession::DrainedStream> &&drained,
    std::unordered_map<int32_t, InflightRequest> &&entries,
    ReqResult fallback)
{
    loop_->assertInLoopThread();
    for (auto &d : drained)
    {
        auto it = entries.find(d.streamId);
        if (it == entries.end())
            continue;
        auto entry = std::move(it->second);
        entries.erase(it);
        completeHttp2Request(conn,
                             connPtr,
                             std::move(entry),
                             d.result,
                             d.response,
                             d.responseStarted,
                             d.streamedBytes);
    }
    for (auto &kv : entries)
    {
        completeHttp2Request(conn,
                             connPtr,
                             std::move(kv.second),
                             fallback,
                             nullptr,
                             false,
                             0);
    }
}

void HttpClientImpl::setHttp2Enabled(bool enabled)
{
    http2Enabled_.store(enabled, std::memory_order_relaxed);
}

void HttpClientImpl::setConnectionSharing(bool enabled)
{
    auto apply = [weakPtr = weak_from_this(), enabled]() {
        if (auto self = weakPtr.lock())
            self->connectionSharing_.store(enabled,
                                           std::memory_order_relaxed);
    };
    if (!loop_ || loop_->isInLoopThread())
        apply();
    else
        loop_->queueInLoop(std::move(apply));
}

void HttpClientImpl::setHttp3Enabled(bool enabled)
{
    auto apply = [weakPtr = weak_from_this(), enabled]() {
        if (auto self = weakPtr.lock())
            self->http3Enabled_.store(enabled, std::memory_order_relaxed);
    };
    if (!loop_ || loop_->isInLoopThread())
        apply();
    else
        loop_->queueInLoop(std::move(apply));
}

void HttpClientImpl::setDnsCacheTtl(std::chrono::seconds ttl)
{
    setDnsCacheTimeout(ttl.count() < 0
                           ? size_t{0}
                           : static_cast<size_t>(ttl.count()));
}

void HttpClientImpl::setCircuitBreakerConfig(
    const CircuitBreakerConfig &config)
{
    auto apply = [weakPtr = weak_from_this(), config]() {
        if (auto self = weakPtr.lock())
        {
            self->breakerEnabled_.store(config.enabled,
                                        std::memory_order_relaxed);
            self->breakerFailureThreshold_.store(config.failureThreshold,
                                                  std::memory_order_relaxed);
            self->breakerCooldownSeconds_.store(
                config.cooldown.count() < 0
                    ? size_t{0}
                    : static_cast<size_t>(config.cooldown.count()),
                std::memory_order_relaxed);
            self->breakerState_ = CircuitBreakerState{};
        }
    };
    if (!loop_ || loop_->isInLoopThread())
        apply();
    else
        loop_->queueInLoop(std::move(apply));
}

void HttpClientImpl::setStreamDeadlines(const StreamDeadlineConfig &config)
{
    auto apply = [weakPtr = weak_from_this(), config]() {
        if (auto self = weakPtr.lock())
        {
            self->streamMaxDurationSeconds_.store(
                config.maxDuration.count() < 0
                    ? size_t{0}
                    : static_cast<size_t>(config.maxDuration.count()),
                std::memory_order_relaxed);
            self->streamIdleTimeoutSeconds_.store(
                config.idleTimeout.count() < 0
                    ? size_t{0}
                    : static_cast<size_t>(config.idleTimeout.count()),
                std::memory_order_relaxed);
        }
    };
    if (!loop_ || loop_->isInLoopThread())
        apply();
    else
        loop_->queueInLoop(std::move(apply));
}

bool HttpClientImpl::hasSsrfPolicy() const
{
    return ssrfPolicySnapshot(ssrfPolicyMutex_, ssrfPolicy_) != nullptr;
}

bool HttpClientImpl::sharingEligible() const
{
    if (!connectionSharing_.load(std::memory_order_relaxed))
        return false;
    if (hasSsrfPolicy())
        return false;
    if (sockOptCallback_)
        return false;
    return true;
}

std::unordered_map<std::string, std::deque<HttpClientImpl::SharedPoolEntry>> &
HttpClientImpl::sharedPoolForLoop(trantor::EventLoop *loop)
{
    static thread_local std::unordered_map<
        trantor::EventLoop *,
        std::unordered_map<std::string, std::deque<SharedPoolEntry>>>
        pools;
    return pools[loop];
}

bool HttpClientImpl::tryCheckoutSharedConnection(ConnectionPtr &out)
{
    out.reset();
    loop_->assertInLoopThread();
    if (!sharingEligible())
        return false;
    auto &pool = sharedPoolForLoop(loop_);
    auto keyIt = pool.find(connectionKey());
    if (keyIt == pool.end())
        return false;
    auto &entries = keyIt->second;
    const auto now = std::chrono::steady_clock::now();
    for (auto it = entries.begin(); it != entries.end();)
    {
        const auto &conn = it->conn;
        const auto tcpConn = conn && conn->tcpClient
                                 ? conn->tcpClient->connection()
                                 : TcpConnectionPtr{};
        const bool http2Busy =
            conn && conn->http2Session &&
            (conn->http2Session->activeStreams() > 0 ||
             !conn->http2Inflight.empty());
        const bool http2Unavailable =
            conn && conn->http2Session && conn->http2Session->isUnavailable();
        if (!conn || it->expiresAt <= now || !conn->established ||
            conn->closing || !tcpConn || !tcpConn->connected() ||
            http2Unavailable)
        {
            if (conn)
            {
                conn->tracked = false;
                teardownHttp2Connection(conn);
            }
            it = entries.erase(it);
            continue;
        }
        if (http2Busy)
        {
            ++it;
            continue;
        }
        out = conn;
        entries.erase(it);
        if (entries.empty())
            pool.erase(keyIt);
        out->owner = weak_from_this();
        out->tracked = true;
        out->fromPool = true;
        activeConns_.push_back(out);
        return true;
    }
    if (entries.empty())
        pool.erase(keyIt);
    return false;
}

bool HttpClientImpl::releaseConnectionToSharedPool(
    const ConnectionPtr &conn)
{
    loop_->assertInLoopThread();
    const auto maxIdle =
        maxIdleConnections_.load(std::memory_order_relaxed);
    const auto idleTimeout =
        poolIdleTimeoutSeconds_.load(std::memory_order_relaxed);
    if (maxIdle == 0 || idleTimeout == 0)
        return false;
    auto &pool = sharedPoolForLoop(loop_);
    auto &entries = pool[conn->key];
    const auto now = std::chrono::steady_clock::now();
    for (auto it = entries.begin(); it != entries.end();)
    {
        const auto &idle = it->conn;
        const auto tcpConn = idle && idle->tcpClient
                                 ? idle->tcpClient->connection()
                                 : TcpConnectionPtr{};
        if (!idle || it->expiresAt <= now || !tcpConn ||
            !tcpConn->connected())
        {
            if (idle)
            {
                idle->tracked = false;
                teardownHttp2Connection(idle);
            }
            it = entries.erase(it);
        }
        else
        {
            ++it;
        }
    }
    if (entries.size() >= maxIdle)
        return false;
    dropConnection(conn);
    conn->fromPool = false;
    conn->idleSince = now;
    conn->retainedBytes = samplePooledConnectionBytes(conn);
    conn->tracked = true;
    conn->owner = weak_from_this();
    entries.push_back(
        SharedPoolEntry{conn,
                        now + std::chrono::seconds(
                                  static_cast<long long>(idleTimeout))});
    return true;
}

bool HttpClientImpl::breakerAllowsRequest()
{
    loop_->assertInLoopThread();
    if (!breakerEnabled_.load(std::memory_order_relaxed) ||
        breakerFailureThreshold_.load(std::memory_order_relaxed) == 0)
        return true;
    auto &state = breakerState_;
    if (state.phase == CircuitBreakerState::Phase::Open)
    {
        const auto cooldown = std::chrono::seconds(static_cast<long long>(
            breakerCooldownSeconds_.load(std::memory_order_relaxed)));
        if (std::chrono::steady_clock::now() - state.openedAt < cooldown)
            return false;
        state.phase = CircuitBreakerState::Phase::HalfOpen;
        state.probeInFlight = false;
    }
    if (state.phase == CircuitBreakerState::Phase::HalfOpen)
    {
        if (state.probeInFlight)
            return false;
        state.probeInFlight = true;
    }
    return true;
}

void HttpClientImpl::recordRequestSuccess()
{
    loop_->assertInLoopThread();
    auto &state = breakerState_;
    if (state.phase == CircuitBreakerState::Phase::HalfOpen)
    {
        state.phase = CircuitBreakerState::Phase::Closed;
        state.consecutiveFailures = 0;
        state.probeInFlight = false;
    }
    else if (state.phase == CircuitBreakerState::Phase::Closed)
    {
        state.consecutiveFailures = 0;
    }
}

void HttpClientImpl::recordRequestFailure()
{
    loop_->assertInLoopThread();
    if (!breakerEnabled_.load(std::memory_order_relaxed) ||
        breakerFailureThreshold_.load(std::memory_order_relaxed) == 0)
        return;
    auto &state = breakerState_;
    if (state.phase == CircuitBreakerState::Phase::HalfOpen)
    {
        state.phase = CircuitBreakerState::Phase::Open;
        state.openedAt = std::chrono::steady_clock::now();
        state.probeInFlight = false;
        state.consecutiveFailures = 0;
        return;
    }
    if (state.phase == CircuitBreakerState::Phase::Open)
        return;
    ++state.consecutiveFailures;
    if (state.consecutiveFailures >=
        breakerFailureThreshold_.load(std::memory_order_relaxed))
    {
        state.phase = CircuitBreakerState::Phase::Open;
        state.openedAt = std::chrono::steady_clock::now();
        state.consecutiveFailures = 0;
    }
}

void HttpClientImpl::disarmStreamTimer(InflightRequest &entry)
{
    if (entry.streamTimerId != trantor::InvalidTimerId)
    {
        if (loop_)
            loop_->invalidateTimer(entry.streamTimerId);
        entry.streamTimerId = trantor::InvalidTimerId;
    }
    ++entry.streamTimerGeneration;
    if (entry.streamIdleTimerId != trantor::InvalidTimerId)
    {
        if (loop_)
            loop_->invalidateTimer(entry.streamIdleTimerId);
        entry.streamIdleTimerId = trantor::InvalidTimerId;
    }
    ++entry.streamIdleGeneration;
}

void HttpClientImpl::armStreamTotalTimer(const ConnectionPtr &conn,
                                         InflightRequest &entry,
                                         bool isHttp2,
                                         int32_t http2StreamId)
{
    loop_->assertInLoopThread();
    const auto limit =
        streamMaxDurationSeconds_.load(std::memory_order_relaxed);
    if (limit == 0 || entry.streamTotalArmed)
        return;
    entry.streamTotalArmed = true;
    if (entry.streamTag == 0)
        entry.streamTag = ++streamSequence_;
    if (entry.streamTimerId != trantor::InvalidTimerId)
        loop_->invalidateTimer(entry.streamTimerId);
    ++entry.streamTimerGeneration;
    const uint64_t generation = entry.streamTimerGeneration;
    const uint64_t tag = entry.streamTag;
    entry.streamTimerId = loop_->runAfter(
        static_cast<double>(limit),
        [weakPtr = weak_from_this(),
         weakConn = std::weak_ptr<Connection>(conn),
         generation,
         tag,
         isHttp2,
         http2StreamId]() {
            if (auto self = weakPtr.lock())
                self->onStreamDeadlineFired(weakConn.lock(),
                                            generation,
                                            tag,
                                            isHttp2,
                                            http2StreamId,
                                            false);
        });
}

void HttpClientImpl::rearmStreamIdleTimer(const ConnectionPtr &conn,
                                          InflightRequest &entry,
                                          bool isHttp2,
                                          int32_t http2StreamId)
{
    loop_->assertInLoopThread();
    const auto limit =
        streamIdleTimeoutSeconds_.load(std::memory_order_relaxed);
    if (limit == 0)
        return;
    if (entry.streamTag == 0)
        entry.streamTag = ++streamSequence_;
    if (entry.streamIdleTimerId != trantor::InvalidTimerId)
        loop_->invalidateTimer(entry.streamIdleTimerId);
    ++entry.streamIdleGeneration;
    const uint64_t generation = entry.streamIdleGeneration;
    const uint64_t tag = entry.streamTag;
    entry.streamIdleTimerId = loop_->runAfter(
        static_cast<double>(limit),
        [weakPtr = weak_from_this(),
         weakConn = std::weak_ptr<Connection>(conn),
         generation,
         tag,
         isHttp2,
         http2StreamId]() {
            if (auto self = weakPtr.lock())
                self->onStreamDeadlineFired(weakConn.lock(),
                                            generation,
                                            tag,
                                            isHttp2,
                                            http2StreamId,
                                            true);
        });
}

void HttpClientImpl::noteStreamProgress(const ConnectionPtr &conn,
                                        InflightRequest &entry,
                                        bool isHttp2,
                                        int32_t http2StreamId)
{
    loop_->assertInLoopThread();
    armStreamTotalTimer(conn, entry, isHttp2, http2StreamId);
    rearmStreamIdleTimer(conn, entry, isHttp2, http2StreamId);
}

void HttpClientImpl::onStreamDeadlineFired(const ConnectionPtr &conn,
                                           uint64_t generation,
                                           uint64_t tag,
                                           bool isHttp2,
                                           int32_t http2StreamId,
                                           bool idlePhase)
{
    loop_->assertInLoopThread();
    if (!conn || !conn->tracked)
        return;
    auto resolvedOwner = conn->owner.lock();
    if (!resolvedOwner || resolvedOwner.get() != this)
        return;
    if (isHttp2)
    {
        if (!conn->http2Session)
            return;
        auto it = conn->http2Inflight.find(http2StreamId);
        if (it == conn->http2Inflight.end())
            return;
        const uint64_t entryGeneration =
            idlePhase ? it->second.streamIdleGeneration
                      : it->second.streamTimerGeneration;
        if (entryGeneration != generation || it->second.streamTag != tag)
            return;
        conn->http2Session->cancelStream(http2StreamId,
                                         ReqResult::Timeout);
        return;
    }
    if (conn->inflight.empty())
        return;
    auto &front = conn->inflight.front();
    const uint64_t entryGeneration =
        idlePhase ? front.streamIdleGeneration : front.streamTimerGeneration;
    if (entryGeneration != generation || front.streamTag != tag)
        return;
    failConnection(conn, ReqResult::Timeout);
}

void HttpClientImpl::completeHttp3Attempt(const HttpRequestPtr &req,
                                          HttpReqCallback &&callback,
                                          const HttpResponsePtr &resp,
                                          bool threw,
                                          double timeout,
                                          bool idempotent)
{
    loop_->assertInLoopThread();
    if (!threw && resp)
    {
        auto respImpl = std::dynamic_pointer_cast<HttpResponseImpl>(resp);
        const bool overCap =
            respImpl && !prepareClientResponse(respImpl, 0);
        recordRequestSuccess();
        outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
        if (respImpl)
            handleCookies(respImpl);
        finishClientSpanForRequest(
            req, resp ? static_cast<uint16_t>(resp->statusCode()) : 0);
        if (callback)
        {
            callback(overCap ? ReqResult::BadResponse : ReqResult::Ok,
                     overCap ? nullptr : resp);
        }
        if (!requestsBuffer_.empty())
            dispatchRequests();
        return;
    }
    const bool mayFallback = !threw || idempotent;
    if (mayFallback)
    {
        enqueueRequest(req, std::move(callback), timeout);
        dispatchRequests();
        return;
    }
    recordRequestFailure();
    outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
    finishClientSpanForRequest(req, 0);
    if (callback)
        callback(ReqResult::NetworkFailure, nullptr);
}
void HttpClientImpl::trimIdlePool()
{
    loop_->assertInLoopThread();
    const auto maxIdle =
        maxIdleConnections_.load(std::memory_order_relaxed);
    auto maxTotal =
        maxPooledConnections_.load(std::memory_order_relaxed);
    if (maxTotal == 0)
        maxTotal = 1;
    for (auto it = idleConns_.begin(); it != idleConns_.end();)
    {
        size_t predecessors = 0;
        for (auto jt = idleConns_.begin(); jt != it; ++jt)
            if ((*jt)->key == (*it)->key)
                ++predecessors;
        if (predecessors >= maxIdle)
        {
            (*it)->tracked = false;
            teardownHttp2Connection(*it);
            it = idleConns_.erase(it);
        }
        else
            ++it;
    }
    while (idleConns_.size() > maxTotal)
    {
        auto oldest = idleConns_.begin();
        (*oldest)->tracked = false;
        teardownHttp2Connection(*oldest);
        idleConns_.erase(oldest);
    }
    evictIdleByBytes();
    if (idleConns_.empty() && poolTimerId_ != trantor::InvalidTimerId)
    {
        loop_->invalidateTimer(poolTimerId_);
        poolTimerId_ = trantor::InvalidTimerId;
    }
}

size_t HttpClientImpl::samplePooledConnectionBytes(
    const ConnectionPtr &conn)
{
    constexpr size_t kFallbackBaseBytes = 384 * 1024;
    constexpr size_t kBioRetainedEstimateBytes = 64 * 1024;
    constexpr size_t kHttp2Bytes = 512 * 1024;

    size_t bytes = 0;
    bool haveReal = false;
    if (conn && conn->tcpClient)
    {
        if (auto tcpConn = conn->tcpClient->connection())
        {
            bytes += tcpConn->readBufferCapacity();
            bytes += tcpConn->tlsBufferCapacity();
            if (tcpConn->isSSLConnection())
                bytes += kBioRetainedEstimateBytes;
            haveReal = true;
            if (!conn->http2Session)
            {
                if (auto parser =
                        tcpConn->getContext<HttpResponseParser>())
                    bytes += parser->retainedBytesEstimate();
            }
        }
    }
    if (!haveReal)
        bytes = kFallbackBaseBytes;
    if (conn && conn->http2Session)
        bytes += kHttp2Bytes;
    return bytes;
}

size_t HttpClientImpl::idlePooledBytesEstimate() const
{
    size_t total = 0;
    for (const auto &conn : idleConns_)
    {
        total += conn->retainedBytes != 0
                     ? conn->retainedBytes
                     : samplePooledConnectionBytes(conn);
    }
    return total;
}

void HttpClientImpl::evictIdleByBytes()
{
    loop_->assertInLoopThread();
    const auto cap = maxPooledBytes_.load(std::memory_order_relaxed);
    if (cap == 0)
        return;
    size_t total = idlePooledBytesEstimate();
    while (!idleConns_.empty() && total > cap)
    {
        auto oldest = idleConns_.begin();
        const auto &conn = *oldest;
        const size_t bytes = conn->retainedBytes != 0
                                 ? conn->retainedBytes
                                 : samplePooledConnectionBytes(conn);
        total = bytes >= total ? 0 : total - bytes;
        conn->tracked = false;
        teardownHttp2Connection(conn);
        idleConns_.erase(oldest);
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
}

void HttpClientImpl::setMaxRetries(size_t maxRetries)
{
    maxRetries_.store(maxRetries, std::memory_order_relaxed);
}

void HttpClientImpl::setRetryNonIdempotent(bool allow)
{
    retryNonIdempotent_.store(allow, std::memory_order_relaxed);
}

void HttpClientImpl::setConnectTimeout(double seconds)
{
    connectTimeoutSeconds_.store(seconds < 0 ? 0.0 : seconds,
                                 std::memory_order_relaxed);
}

double HttpClientImpl::connectTimeout() const
{
    return connectTimeoutSeconds_.load(std::memory_order_relaxed);
}

void HttpClientImpl::setSsrfPolicy(const security::SsrfPolicy &policy)
{
    std::lock_guard<std::mutex> lock(ssrfPolicyMutex_);
    ssrfPolicy_ = std::make_shared<const security::SsrfPolicy>(policy);
}

void HttpClientImpl::disableSsrfGuard()
{
    std::lock_guard<std::mutex> lock(ssrfPolicyMutex_);
    ssrfPolicy_.reset();
}

void HttpClientImpl::setDnsCacheTimeout(size_t seconds)
{
    dnsCacheTimeout_.store(seconds, std::memory_order_relaxed);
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

void HttpClientImpl::setMaxPooledBytes(size_t maxBytes)
{
    maxPooledBytes_.store(maxBytes, std::memory_order_relaxed);
    auto trim = [weakPtr = weak_from_this()]() {
        if (auto self = weakPtr.lock())
            self->trimIdlePool();
    };
    if (loop_->isInLoopThread())
        trim();
    else
        loop_->queueInLoop(std::move(trim));
}

void HttpClientImpl::setMaxResponseBodySize(size_t maxBytes)
{
    maxResponseBodySize_.store(maxBytes, std::memory_order_relaxed);
}

void HttpClientImpl::applyAddHeader(std::string field,
                                    const std::string &value)
{
    std::transform(field.begin(),
                   field.end(),
                   field.begin(),
                   [](unsigned char c) { return tolower(c); });
    headers_[std::move(field)] = value;
}

void HttpClientImpl::addHeader(std::string field, const std::string &value)
{
    if (!loop_ || loop_->isInLoopThread())
    {
        applyAddHeader(std::move(field), value);
        return;
    }
    loop_->queueInLoop([weakPtr = weak_from_this(),
                        field = std::move(field),
                        value]() mutable {
        if (auto self = weakPtr.lock())
            self->applyAddHeader(std::move(field), value);
    });
}

void HttpClientImpl::addCookie(const std::string &key,
                               const std::string &value)
{
    if (!loop_ || loop_->isInLoopThread())
    {
        storeCookie(Cookie(key, value));
        return;
    }
    loop_->queueInLoop(
        [weakPtr = weak_from_this(), key, value]() mutable {
            if (auto self = weakPtr.lock())
                self->storeCookie(Cookie(key, value));
        });
}

void HttpClientImpl::addCookie(const Cookie &cookie)
{
    if (!loop_ || loop_->isInLoopThread())
    {
        storeCookie(Cookie(cookie));
        return;
    }
    loop_->queueInLoop(
        [weakPtr = weak_from_this(), cookie]() mutable {
            if (auto self = weakPtr.lock())
                self->storeCookie(Cookie(cookie));
        });
}

void HttpClientImpl::enableCookies(bool flag)
{
    if (!loop_ || loop_->isInLoopThread())
    {
        enableCookies_ = flag;
        return;
    }
    loop_->queueInLoop([weakPtr = weak_from_this(), flag]() {
        if (auto self = weakPtr.lock())
            self->enableCookies_ = flag;
    });
}

void HttpClientImpl::setUserAgent(const std::string &userAgent)
{
    if (!loop_ || loop_->isInLoopThread())
    {
        userAgent_ = userAgent;
        return;
    }
    loop_->queueInLoop(
        [weakPtr = weak_from_this(), userAgent]() mutable {
            if (auto self = weakPtr.lock())
                self->userAgent_ = std::move(userAgent);
        });
}

void HttpClientImpl::setSockOptCallback(std::function<void(int)> cb)
{
    if (!loop_ || loop_->isInLoopThread())
    {
        sockOptCallback_ = std::move(cb);
        return;
    }
    loop_->queueInLoop(
        [weakPtr = weak_from_this(), cb = std::move(cb)]() mutable {
            if (auto self = weakPtr.lock())
                self->sockOptCallback_ = std::move(cb);
        });
}

void HttpClientImpl::setPipeliningDepth(size_t depth)
{
    if (!loop_ || loop_->isInLoopThread())
    {
        pipeliningDepth_ = depth;
        return;
    }
    loop_->queueInLoop([weakPtr = weak_from_this(), depth]() {
        if (auto self = weakPtr.lock())
            self->pipeliningDepth_ = depth;
    });
}
