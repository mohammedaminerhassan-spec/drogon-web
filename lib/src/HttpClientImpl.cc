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

using namespace ultrantor;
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
        std::declval<std::vector<ultrantor::IoSlice> &>(),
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
        std::declval<std::vector<ultrantor::IoSlice> &>()))>> : std::true_type
{
};

template <typename ReqImpl, typename ConnPtr>
bool trySendRequestGathered(ReqImpl *reqImpl,
                            const ConnPtr &connPtr,
                            std::string_view proxyTarget,
                            bool tunneled,
                            const std::string *proxyAuthorization,
                            size_t &totalBytes,
                            std::vector<ultrantor::IoSlice> &slices)
{
    totalBytes = 0;
    slices.clear();
    if constexpr (AppendToIovecs4Trait<ReqImpl>::value)
    {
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
        connPtr->sendv(slices.data(), slices.size());
        return true;
    }
    else if constexpr (AppendToIovecs1Trait<ReqImpl>::value)
    {
        if (!proxyTarget.empty() || tunneled || proxyAuthorization != nullptr)
            return false;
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
        connPtr->sendv(slices.data(), slices.size());
        return true;
    }
    else
    {
        (void)reqImpl;
        (void)connPtr;
        (void)proxyTarget;
        (void)tunneled;
        (void)proxyAuthorization;
        (void)slices;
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

std::string HttpClientImpl::sslContextFingerprint() const
{
    std::string fingerprint;
    const auto appendField = [&fingerprint](const std::string &value) {
        fingerprint += std::to_string(value.size());
        fingerprint.push_back(':');
        fingerprint += value;
        fingerprint.push_back('\x1f');
    };
    appendField(domain_);
    appendField(validateCert_ ? "1" : "0");
    appendField(clientCertPath_);
    appendField(clientKeyPath_);
    std::string alpn;
#ifdef USE_HTTP2
    if (http2Enabled_.load(std::memory_order_relaxed))
        alpn = "h2\x1fhttp/1.1";
#endif
    appendField(alpn);
    appendField(std::to_string(sslConfCmds_.size()));
    for (const auto &cmd : sslConfCmds_)
    {
        appendField(cmd.first);
        appendField(cmd.second);
    }
    return fingerprint;
}

ultrantor::SSLContextPtr HttpClientImpl::cachedSslContextFor(
    const ultrantor::TLSPolicyPtr &policy)
{
    loop_->assertInLoopThread();
    auto fingerprint = sslContextFingerprint();
    if (cachedSslContext_ && cachedSslFingerprint_ == fingerprint)
        return cachedSslContext_;
    auto context = newSSLContext(*policy, false);
    cachedSslContext_ = context;
    cachedSslFingerprint_ = std::move(fingerprint);
    return context;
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
    cachedServerIp_ = serverAddr_.toIp();
    auto snapshot = std::make_shared<const std::string>(
        domain_.empty() ? cachedServerIp_ : domain_);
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
        auto policy = makeTlsPolicy();
        conn->tcpClient->enableSSL(policy, cachedSslContextFor(policy));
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
        if (err == ultrantor::SSLError::kSSLHandshakeError)
            thisPtr->failConnection(conn, ReqResult::HandshakeError);
        else if (err == ultrantor::SSLError::kSSLInvalidCertificate)
            thisPtr->failConnection(conn, ReqResult::InvalidCertificate);
        else if (err == ultrantor::SSLError::kSSLProtocolError)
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
        auto policy = makeTlsPolicy();
        auto context = cachedSslContextFor(policy);
        connPtr->startEncryption(
            std::move(policy),
            false,
            std::move(context),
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

HttpClientImpl::HttpClientImpl(ultrantor::EventLoop *loop,
                               const ultrantor::InetAddress &addr,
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

HttpClientImpl::HttpClientImpl(ultrantor::EventLoop *loop,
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

HttpClientImpl::HttpClientImpl(ultrantor::EventLoop *loop,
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
                           const ultrantor::InetAddress &address,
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

struct RedirectUrl
{
    bool valid{false};
    std::string scheme;
    std::string host;
    uint16_t port{0};
    bool portExplicit{false};
    std::string path{"/"};
    std::string query;
    bool hasQuery{false};
    std::string origin;
    std::string normalized;
};

uint16_t redirectDefaultPort(const std::string &scheme)
{
    return scheme == "https" ? 443 : 80;
}

std::string redirectHostDisplay(const std::string &host)
{
    if (host.find(':') != std::string::npos)
        return "[" + host + "]";
    return host;
}

std::string removeDotSegments(const std::string &path)
{
    if (path.empty())
        return "/";
    const auto lastSlash = path.rfind('/');
    const std::string lastSegment =
        lastSlash == std::string::npos ? path : path.substr(lastSlash + 1);
    const bool trailingSlash =
        lastSegment.empty() || lastSegment == "." || lastSegment == "..";
    std::vector<std::string> segments;
    size_t pos = 0;
    while (pos <= path.size())
    {
        const auto slash = path.find('/', pos);
        const std::string segment =
            slash == std::string::npos
                ? path.substr(pos)
                : path.substr(pos, slash - pos);
        if (segment == "..")
        {
            if (!segments.empty())
                segments.pop_back();
        }
        else if (!segment.empty() && segment != ".")
        {
            segments.push_back(segment);
        }
        if (slash == std::string::npos)
            break;
        pos = slash + 1;
    }
    std::string result = "/";
    for (size_t i = 0; i < segments.size(); ++i)
    {
        if (i != 0)
            result += "/";
        result += segments[i];
    }
    if (trailingSlash && result.back() != '/')
        result += "/";
    return result;
}

void finishRedirectUrl(RedirectUrl &url)
{
    url.path = removeDotSegments(url.path);
    const uint16_t defaultPort = redirectDefaultPort(url.scheme);
    const uint16_t effectivePort =
        url.portExplicit ? url.port : defaultPort;
    url.port = effectivePort;
    const std::string displayHost = redirectHostDisplay(url.host);
    url.origin = url.scheme + "://" + displayHost + ":" +
                 std::to_string(effectivePort);
    url.normalized = url.scheme + "://" + displayHost;
    if (url.portExplicit && effectivePort != defaultPort)
        url.normalized += ":" + std::to_string(effectivePort);
    url.normalized += url.path;
    if (url.hasQuery)
    {
        url.normalized += "?";
        url.normalized += url.query;
    }
    url.valid = true;
}

bool parseRedirectAuthority(std::string_view authority, RedirectUrl &url)
{
    const auto atPos = authority.rfind('@');
    if (atPos != std::string_view::npos)
        authority = authority.substr(atPos + 1);
    if (authority.empty())
        return false;
    std::string host;
    std::string portText;
    bool hadColon = false;
    if (authority.front() == '[')
    {
        const auto closePos = authority.find(']');
        if (closePos == std::string_view::npos)
            return false;
        host = std::string(authority.substr(1, closePos - 1));
        const auto rest = authority.substr(closePos + 1);
        if (!rest.empty())
        {
            if (rest.front() != ':')
                return false;
            hadColon = true;
            portText = std::string(rest.substr(1));
        }
    }
    else
    {
        const auto colonPos = authority.find(':');
        if (colonPos == std::string_view::npos)
        {
            host = std::string(authority);
        }
        else
        {
            hadColon = true;
            host = std::string(authority.substr(0, colonPos));
            portText = std::string(authority.substr(colonPos + 1));
        }
    }
    if (host.empty())
        return false;
    for (const char ch : host)
    {
        const auto uch = static_cast<unsigned char>(ch);
        if (uch <= ' ' || uch == 0x7f)
            return false;
    }
    std::transform(host.begin(), host.end(), host.begin(),
                   [](unsigned char c) { return tolower(c); });
    url.host = std::move(host);
    if (hadColon)
    {
        if (portText.empty())
            return false;
        uint16_t parsedPort = 0;
        const auto *begin = portText.data();
        const auto *end = begin + portText.size();
        const auto parsed = std::from_chars(begin, end, parsedPort);
        if (parsed.ec != std::errc() || parsed.ptr != end || parsedPort == 0)
            return false;
        url.port = parsedPort;
        url.portExplicit = true;
    }
    else
    {
        url.port = redirectDefaultPort(url.scheme);
        url.portExplicit = false;
    }
    return true;
}

bool parseAbsoluteRedirectUrl(std::string_view text, RedirectUrl &out)
{
    const auto schemeEnd = text.find("://");
    if (schemeEnd == std::string_view::npos || schemeEnd == 0)
        return false;
    std::string scheme(text.substr(0, schemeEnd));
    if (!std::isalpha(static_cast<unsigned char>(scheme.front())))
        return false;
    for (const char ch : scheme)
    {
        const auto uch = static_cast<unsigned char>(ch);
        if (!std::isalnum(uch) && ch != '+' && ch != '-' && ch != '.')
            return false;
    }
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                   [](unsigned char c) { return tolower(c); });
    if (scheme != "http" && scheme != "https")
        return false;
    const auto rest = text.substr(schemeEnd + 3);
    const auto authorityEnd = rest.find_first_of("/?");
    const auto authority = authorityEnd == std::string_view::npos
                               ? rest
                               : rest.substr(0, authorityEnd);
    const auto tail = authorityEnd == std::string_view::npos
                          ? std::string_view{}
                          : rest.substr(authorityEnd);
    RedirectUrl url;
    url.scheme = scheme;
    if (!parseRedirectAuthority(authority, url))
        return false;
    const auto queryPos = tail.find('?');
    if (queryPos == std::string_view::npos)
    {
        url.path = tail.empty() ? "/" : std::string(tail);
    }
    else
    {
        const auto pathPart = tail.substr(0, queryPos);
        url.path = pathPart.empty() ? "/" : std::string(pathPart);
        url.query = std::string(tail.substr(queryPos + 1));
        url.hasQuery = true;
    }
    finishRedirectUrl(url);
    out = std::move(url);
    return out.valid;
}

RedirectUrl resolveRedirectLocation(const RedirectUrl &current,
                                    std::string_view location)
{
    RedirectUrl out;
    while (!location.empty() &&
           (location.front() == ' ' || location.front() == '\t'))
        location.remove_prefix(1);
    while (!location.empty() &&
           (location.back() == ' ' || location.back() == '\t'))
        location.remove_suffix(1);
    const auto hashPos = location.find('#');
    if (hashPos != std::string_view::npos)
        location = location.substr(0, hashPos);
    if (location.empty())
        return out;
    if (location.find("://") != std::string_view::npos)
    {
        parseAbsoluteRedirectUrl(location, out);
        return out;
    }
    const auto colonPos = location.find(':');
    const auto slashQueryPos = location.find_first_of("/?");
    if (colonPos != std::string_view::npos &&
        (slashQueryPos == std::string_view::npos ||
         colonPos < slashQueryPos))
        return out;
    if (location.size() >= 2 && location[0] == '/' && location[1] == '/')
    {
        parseAbsoluteRedirectUrl(current.scheme + ":" +
                                     std::string(location),
                                 out);
        return out;
    }
    out = current;
    out.valid = false;
    out.origin.clear();
    out.normalized.clear();
    const auto queryPos = location.find('?');
    const auto pathPart = queryPos == std::string_view::npos
                              ? location
                              : location.substr(0, queryPos);
    const bool hasQuery = queryPos != std::string_view::npos;
    if (!pathPart.empty() && pathPart.front() == '/')
    {
        out.path = std::string(pathPart);
    }
    else if (!pathPart.empty())
    {
        const auto lastSlash = current.path.rfind('/');
        const std::string directory =
            lastSlash == std::string::npos
                ? "/"
                : current.path.substr(0, lastSlash + 1);
        out.path = directory + std::string(pathPart);
    }
    if (hasQuery)
    {
        out.query = std::string(location.substr(queryPos + 1));
        out.hasQuery = true;
    }
    else if (!pathPart.empty())
    {
        out.query.clear();
        out.hasQuery = false;
    }
    finishRedirectUrl(out);
    return out;
}

void injectTraceHeaders(const HttpRequestPtr &req)
{
    if (!req ||
        !static_cast<const HttpRequestImpl *>(req.get())
             ->findHeaderView("traceparent")
             .empty())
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
        if (client)
            client->eraseRequestDeadline(*params);
        auto callback = std::exchange(params->callback, {});
        callback(result, response);
    }
};
static bool isValidIpAddr(const ultrantor::InetAddress &addr)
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

void HttpClientImpl::armDeadlineTimer()
{
    loop_->assertInLoopThread();
    if (deadlines_.empty())
        return;
    const auto earliest = deadlines_.begin()->deadline;
    if (requestDeadlineTimerArmed_ &&
        requestDeadlineTimerId_ != ultrantor::InvalidTimerId &&
        requestDeadlineTimerAt_ == earliest)
    {
        return;
    }
    if (requestDeadlineTimerId_ != ultrantor::InvalidTimerId)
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
            self->requestDeadlineTimerId_ = ultrantor::InvalidTimerId;
            self->requestDeadlineTimerArmed_ = false;
            self->drainDeadlines();
        });
}

void HttpClientImpl::eraseRequestDeadline(RequestCallbackParams &params)
{
    loop_->assertInLoopThread();
    if (params.deadlineErased || !params.deadline)
        return;
    params.deadlineErased = true;
    const auto deadline = *params.deadline;
    params.deadline.reset();
    DeadlineEntry probe;
    probe.deadline = deadline;
    probe.sequence = params.deadlineSequence;
    auto it = deadlines_.find(probe);
    if (it == deadlines_.end())
        return;
    const bool wasEarliest = it == deadlines_.begin();
    deadlines_.erase(it);
    if (wasEarliest)
        armDeadlineTimer();
}

void HttpClientImpl::drainDeadlines()
{
    loop_->assertInLoopThread();
    const auto now = std::chrono::steady_clock::now();
    while (!deadlines_.empty() && deadlines_.begin()->deadline <= now)
    {
        const auto entry = *deadlines_.begin();
        deadlines_.erase(deadlines_.begin());
        if (entry.kind == DeadlineKind::RequestTimeout)
        {
            auto params = entry.params.lock();
            if (!params || params->timeoutFlag)
                continue;
            fireRequestDeadline(params);
        }
        else
        {
            onStreamDeadlineFired(entry.conn.lock(),
                                  entry.generation,
                                  entry.tag,
                                  entry.isHttp2,
                                  entry.http2StreamId,
                                  entry.kind == DeadlineKind::StreamIdle);
        }
    }
    armDeadlineTimer();
}

void HttpClientImpl::fireRequestDeadline(
    const std::shared_ptr<RequestCallbackParams> &callbackParamsPtr)
{
    loop_->assertInLoopThread();
    if (callbackParamsPtr->timeoutFlag)
        return;
    callbackParamsPtr->timeoutFlag = true;
    callbackParamsPtr->deadlineErased = true;
    callbackParamsPtr->deadline.reset();
    auto thisPtr = std::move(callbackParamsPtr->clientPtr);
    auto callback = std::exchange(callbackParamsPtr->callback, {});

    if (callbackParamsPtr->http3InFlight)
    {
        // The request lives inside an Http3Client attempt and is invisible
        // to the buffer/connection scans below; this call delivers its
        // terminal callback, so release the in-flight slot here.
        // completeHttp3Attempt skips its own decrement when it observes
        // timeoutFlag already set.
        thisPtr->outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
    }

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
        int32_t matchedH2Stream = 0;
        bool matchedH1 = false;
        for (auto &conn : thisPtr->activeConns_)
        {
            bool found = false;
            if (!conn->inflight.empty())
            {
                // Scan the whole pipelining queue, not just the head: any
                // in-flight request on this connection may be the timed-out
                // one. Copying the queue keeps the scan off the live state.
                std::queue<InflightRequest> queueCopy = conn->inflight;
                while (!queueCopy.empty())
                {
                    const auto *timed = queueCopy.front().callback.target<
                        TimedRequestCallback>();
                    if (timed && timed->params == callbackParamsPtr)
                    {
                        found = true;
                        matchedH1 = true;
                        break;
                    }
                    queueCopy.pop();
                }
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
                        matchedH2Stream = kv.first;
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
            if (matchedH1)
            {
                // HTTP/1.1 pipelining cannot drop a single request without
                // desynchronizing the ordered response queue, so fail the
                // whole connection: the timed-out request gets Timeout, its
                // siblings get a retryable NetworkFailure.
                matchedConn->closing = true;
                thisPtr->failConnection(matchedConn,
                                        ReqResult::NetworkFailure,
                                        callbackParamsPtr.get());
            }
            else if (matchedH2Stream != 0 && matchedConn->http2Session)
            {
                // HTTP/2 streams are independent: cancel only the timed-out
                // stream and leave its siblings running.
                matchedConn->http2Session->cancelStream(
                    matchedH2Stream, ReqResult::Timeout);
            }
            else
            {
                thisPtr->failConnection(matchedConn, ReqResult::Timeout);
            }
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
    sendRequestInLoopImpl(req, std::move(callback), timeout, false);
}

namespace
{
// RFC 6265 5.1.3 domain-match: the host equals the cookie domain, or is a
// subdomain of it at a dot boundary. Leading dots are ignored. The jar is
// per-client (single host), so accepting a superdomain cookie is safe - it
// is only ever sent back to this client's own host.
bool cookieDomainMatch(const std::string &host,
                       const std::string &rawCookieDomain)
{
    std::string cookieDomain;
    cookieDomain.reserve(rawCookieDomain.size());
    bool seenNonDot = false;
    for (char ch : rawCookieDomain)
    {
        if (ch == '.')
        {
            // Skip leading dots; keep interior dots (e.g. "example.com").
            if (seenNonDot)
                cookieDomain.push_back('.');
            continue;
        }
        seenNonDot = true;
        cookieDomain.push_back(
            static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    std::string lowerHost(host);
    std::transform(lowerHost.begin(),
                   lowerHost.end(),
                   lowerHost.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (cookieDomain.empty())
        return false;
    if (lowerHost == cookieDomain)
        return true;
    return lowerHost.size() > cookieDomain.size() &&
           lowerHost[lowerHost.size() - cookieDomain.size() - 1] == '.' &&
           lowerHost.compare(lowerHost.size() - cookieDomain.size(),
                             cookieDomain.size(),
                             cookieDomain) == 0;
}

// RFC 6265 5.1.4 path-match: identical, or cookie-path is a prefix of
// request-path that ends at a segment boundary (so "/doc" does not match
// "/document", but "/doc/" does match "/doc/x").
bool cookiePathMatch(const std::string &requestPath,
                     const std::string &cookiePath)
{
    if (cookiePath.empty())
        return true;
    if (requestPath == cookiePath)
        return true;
    if (requestPath.size() >= cookiePath.size() &&
        requestPath.compare(0, cookiePath.size(), cookiePath) == 0)
    {
        if (cookiePath.back() == '/')
            return true;
        if (requestPath.size() > cookiePath.size() &&
            requestPath[cookiePath.size()] == '/')
            return true;
    }
    return false;
}
}  // namespace

void HttpClientImpl::sendRequestInLoopImpl(const drogon::HttpRequestPtr &req,
                                           drogon::HttpReqCallback &&callback,
                                           double timeout,
                                           bool redirectHop)
{
    loop_->assertInLoopThread();
    if (!redirectHop &&
        followRedirects_.load(std::memory_order_relaxed) &&
        redirectFollowable(req))
    {
        auto state = std::make_shared<RedirectState>();
        state->originClient = shared_from_this();
        state->originalReq = req;
        state->currentReq = req;
        state->userCallback = std::move(callback);
        state->timeout = timeout;
        state->maxHops =
            followRedirectMaxHops_.load(std::memory_order_relaxed);
        state->currentUrl = initialRedirectUrl(req);
        state->visited.insert(state->currentUrl);
        callback = makeRedirectHopCallback(state);
    }
    if (timeout > 0)
    {
        auto callbackParamsPtr = std::make_shared<RequestCallbackParams>(
            std::move(callback), shared_from_this());
        const double cappedTimeout = (std::min)(timeout, 31557600.0);
        DeadlineEntry entry;
        entry.deadline =
            std::chrono::steady_clock::now() +
            std::chrono::microseconds(static_cast<int64_t>(
                cappedTimeout * 1000000.0));
        entry.sequence = ++requestDeadlineSequence_;
        entry.kind = DeadlineKind::RequestTimeout;
        entry.params = callbackParamsPtr;
        callbackParamsPtr->deadline = entry.deadline;
        callbackParamsPtr->deadlineSequence = entry.sequence;
        deadlines_.insert(std::move(entry));
        armDeadlineTimer();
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
    const auto &reqHeaders = req->headers();
    const auto headerMissingOrEmpty =
        [&reqHeaders](std::string_view name) {
            const auto it = reqHeaders.find(name);
            return it == reqHeaders.end() || it->second.empty();
        };
    for (const auto &header : headers_)
    {
        if (proxy_ && header.first == "proxy-authorization")
            continue;
        if (reqHeaders.find(header.first) == reqHeaders.end())
        {
            req->addHeader(header.first, header.second);
        }
    }
    if (!static_cast<drogon::HttpRequestImpl *>(req.get())->passThrough())
    {
        if (headerMissingOrEmpty("connection"))
            req->addHeader("connection", "Keep-Alive");
        if (!userAgent_.empty() && headerMissingOrEmpty("user-agent"))
            req->addHeader("user-agent", userAgent_);
    }
    if (headerMissingOrEmpty("host"))
    {
        if (proxy_)
        {
            req->addHeader("host", proxy_->targetAuthority);
        }
        else if (onDefaultPort())
        {
            req->addHeader("host",
                           domain_.empty() ? cachedServerIp_ : domain_);
        }
        else
        {
            std::string hostHeader =
                domain_.empty() ? cachedServerIp_ : domain_;
            hostHeader.reserve(hostHeader.size() + 6);
            hostHeader.push_back(':');
            char portBuf[8];
            const auto portResult = std::to_chars(portBuf,
                                                  portBuf + sizeof(portBuf),
                                                  port());
            hostHeader.append(portBuf,
                              static_cast<size_t>(portResult.ptr -
                                                  portBuf));
            req->addHeader("host", std::move(hostHeader));
        }
    }

    if (!validCookies_.empty())
    {
        const auto cookieNow = ultrantor::Date::now();
        const std::string &reqPath = req->path();
        for (auto &cookie : validCookies_)
        {
            const std::string &cookiePath = cookie.path();
            if ((cookie.expiresDate().microSecondsSinceEpoch() == 0 ||
                 cookie.expiresDate() > cookieNow) &&
                cookiePathMatch(reqPath, cookiePath))
            {
                req->addCookie(cookie.key(), cookie.value());
            }
        }
    }

#ifdef DROGON_HTTPCLIENT_HAVE_HTTP3_CLIENT
#ifdef __cpp_impl_coroutine
    // SSRF enforcement for the HTTP/3 path lives inside Http3Client: the
    // policy snapshot is passed per request and checked against the
    // resolved address before any QUIC I/O. That lets http3 work with the
    // default tiered policy in place (previously this branch required the
    // policy to be absent, which made http3 unreachable by default).
    if (http3Enabled_.load(std::memory_order_relaxed) && useSSL_ && !proxy_ &&
        !streamCallback_ && req->getHeader("upgrade").empty() &&
        dynamic_cast<HttpFileUploadRequest *>(req.get()) == nullptr &&
        !static_cast<drogon::HttpRequestImpl *>(req.get())->passThrough())
    {
        std::shared_ptr<drogon::http3::Http3Client> client3;
        std::string h3CacheKey;
        const std::string h3Host =
            domain_.empty() ? cachedServerIp_ : domain_;
        const uint16_t h3Port = port();
        try
        {
            h3CacheKey = http3CacheKey(h3Host, h3Port);
            client3 = http3ClientFor(h3Host, h3Port);
        }
        catch (...)
        {
            LOG_TRACE << "HttpClient HTTP/3 setup failed; using "
                         "HTTP/1.1 and HTTP/2 path";
            client3.reset();
        }
        if (client3)
        {
            // Mark the request as HTTP/3-tracked so a fired request timeout
            // releases the in-flight slot here (the h3 attempt delivers the
            // terminal callback later; completeHttp3Attempt then skips its
            // own decrement because timeoutFlag is already set).
            if (const auto *timed =
                    callback.target<TimedRequestCallback>())
                timed->params->http3InFlight = true;
            auto launchHttp3 =
                [](std::shared_ptr<drogon::http3::Http3Client> h3Client,
                   HttpRequestPtr h3Req,
                   std::string h3Host,
                   uint16_t h3Port,
                   double h3Timeout,
                   HttpReqCallback h3Callback,
                   ultrantor::EventLoop *h3Loop,
                   std::weak_ptr<HttpClientImpl> weakSelf,
                   bool h3Idempotent,
                   std::string h3Key,
                   std::shared_ptr<const security::SsrfPolicy>
                       h3SsrfPolicy) mutable -> drogon::AsyncTask {
                HttpResponsePtr h3Resp;
                bool h3Threw = false;
                try
                {
                    h3Resp = co_await h3Client->sendRequest(
                        h3Req,
                        std::move(h3Host),
                        h3Port,
                        h3Timeout,
                        std::move(h3SsrfPolicy));
                }
                catch (...)
                {
                    h3Threw = true;
                }
                h3Loop->runInLoop(
                    [weakSelf, h3Client, h3Key = std::move(h3Key),
                     h3Req = std::move(h3Req),
                     h3Callback = std::move(h3Callback),
                     h3Resp = std::move(h3Resp), h3Threw, h3Timeout,
                     h3Idempotent]() mutable {
                        if (auto self = weakSelf.lock())
                        {
                            if (h3Threw || !h3Resp)
                                self->eraseHttp3Client(h3Key, h3Client.get());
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
                                         h3Host,
                                         h3Port,
                                         timeout,
                                         std::move(callback),
                                         loop_,
                                         weak_from_this(),
                                         isIdempotentMethod(req->method()),
                                         h3CacheKey,
                                         ssrfPolicySnapshot(ssrfPolicyMutex_,
                                                            ssrfPolicy_));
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
        resolverPtr_ = ultrantor::Resolver::newResolver(loop_, dnsTtl);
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
                if (race->staggerTimer != ultrantor::InvalidTimerId)
                {
                    loop_->invalidateTimer(race->staggerTimer);
                    race->staggerTimer = ultrantor::InvalidTimerId;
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
        if (race->staggerTimer != ultrantor::InvalidTimerId)
        {
            loop_->invalidateTimer(race->staggerTimer);
            race->staggerTimer = ultrantor::InvalidTimerId;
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
    if (race->staggerTimer != ultrantor::InvalidTimerId)
    {
        loop_->invalidateTimer(race->staggerTimer);
        race->staggerTimer = ultrantor::InvalidTimerId;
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
        if (race->staggerTimer != ultrantor::InvalidTimerId)
        {
            loop_->invalidateTimer(race->staggerTimer);
            race->staggerTimer = ultrantor::InvalidTimerId;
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
    if (race->staggerTimer != ultrantor::InvalidTimerId)
    {
        loop_->invalidateTimer(race->staggerTimer);
        race->staggerTimer = ultrantor::InvalidTimerId;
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
        const bool preferHttp2 =
            http2Enabled_.load(std::memory_order_relaxed) &&
            dynamic_cast<HttpFileUploadRequest *>(
                requestsBuffer_.front().req.get()) == nullptr;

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
    conn->retainedBytes =
        maxPooledBytes_.load(std::memory_order_relaxed) > 0
            ? samplePooledConnectionBytes(conn)
            : 0;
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
    if (poolTimerId_ != ultrantor::InvalidTimerId || idleConns_.empty())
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
            self->poolTimerId_ = ultrantor::InvalidTimerId;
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
                                    ReqResult result,
                                    const RequestCallbackParams *timeoutMatch)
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
        ReqResult entryResult = result;
        if (timeoutMatch != nullptr)
        {
            // The entry whose deadline expired gets Timeout (not retryable);
            // its healthy pipelined siblings keep the retryable result.
            const auto *timed = callback.target<TimedRequestCallback>();
            if (timed && timed->params.get() == timeoutMatch)
                entryResult = ReqResult::Timeout;
        }
        if (!scheduleRetryOrFail(std::move(entry), entryResult))
        {
            finishClientSpanForRequest(reqForSpan, 0);
            outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
            if (callback)
                callback(entryResult, nullptr);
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
                                        const ultrantor::TcpConnectionPtr &connPtr)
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

void HttpClientImpl::sendReq(const ultrantor::TcpConnectionPtr &connPtr,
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
                               gatheredBytes,
                               sendSlices_))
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
                                    const ultrantor::TcpConnectionPtr &connPtr)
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
                                   const ultrantor::TcpConnectionPtr &connPtr,
                                   ultrantor::MsgBuffer *msg)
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
                                        ultrantor::EventLoop *loop,
                                        bool validateCert)
{
    bool isIpv6 = ip.find(':') == std::string::npos ? false : true;
    return std::make_shared<HttpClientImpl>(
        loop == nullptr ? HttpAppFrameworkImpl::instance().getLoop() : loop,
        ultrantor::InetAddress(ip, port, isIpv6),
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

HttpClientPtr HttpClient::newHttpClientWithProxy(const std::string &hostString,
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
}

void HttpClientImpl::pruneExpiredCookies()
{
    const auto now = ultrantor::Date::now();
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
        if (!cookie.domain().empty() &&
            !cookieDomainMatch(domain_, cookie.domain()))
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
    cachedSslContext_.reset();
    cachedSslFingerprint_.clear();
    keyCacheValid_ = false;
}
void HttpClientImpl::setCertPath(const std::string &cert,
                                 const std::string &key)
{
    if (!loop_ || loop_->isInLoopThread())
    {
        clientCertPath_ = cert;
        clientKeyPath_ = key;
        cachedSslContext_.reset();
        cachedSslFingerprint_.clear();
        keyCacheValid_ = false;
        return;
    }
    loop_->queueInLoop(
        [weakPtr = weak_from_this(), cert, key]() mutable {
            if (auto self = weakPtr.lock())
            {
                self->clientCertPath_ = std::move(cert);
                self->clientKeyPath_ = std::move(key);
                self->cachedSslContext_.reset();
                self->cachedSslFingerprint_.clear();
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
    const ultrantor::TcpConnectionPtr &connPtr)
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
                                      const ultrantor::TcpConnectionPtr &connPtr,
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
                                          const ultrantor::TcpConnectionPtr &connPtr,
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
    const ultrantor::TcpConnectionPtr &connPtr,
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

void HttpClientImpl::setFollowRedirects(bool enabled, size_t maxHops)
{
    followRedirectMaxHops_.store(maxHops, std::memory_order_relaxed);
    followRedirects_.store(enabled, std::memory_order_relaxed);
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
HttpClientImpl::sharedPoolForLoop(ultrantor::EventLoop *loop)
{
    static thread_local std::unordered_map<
        ultrantor::EventLoop *,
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
    const auto now = std::chrono::steady_clock::now();
    // Opportunistic sweep across every key: without it, idle connections
    // pooled under one-off hosts stay pinned (with their sockets) until
    // that same key is touched again. Runs only on release, and only when
    // sharing is enabled (guarded above).
    for (auto poolIt = pool.begin(); poolIt != pool.end();)
    {
        auto &keyEntries = poolIt->second;
        for (auto it = keyEntries.begin(); it != keyEntries.end();)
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
                it = keyEntries.erase(it);
            }
            else
            {
                ++it;
            }
        }
        if (keyEntries.empty())
        {
            poolIt = pool.erase(poolIt);
        }
        else
        {
            ++poolIt;
        }
    }
    auto &entries = pool[conn->key];
    if (entries.size() >= maxIdle)
        return false;
    dropConnection(conn);
    conn->fromPool = false;
    conn->idleSince = now;
    conn->retainedBytes =
        maxPooledBytes_.load(std::memory_order_relaxed) > 0
            ? samplePooledConnectionBytes(conn)
            : 0;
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
    loop_->assertInLoopThread();
    if (entry.streamTotalHeapIt)
    {
        deadlines_.erase(*entry.streamTotalHeapIt);
        entry.streamTotalHeapIt.reset();
    }
    ++entry.streamTimerGeneration;
    if (entry.streamIdleHeapIt)
    {
        deadlines_.erase(*entry.streamIdleHeapIt);
        entry.streamIdleHeapIt.reset();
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
    ++entry.streamTimerGeneration;
    DeadlineEntry deadline;
    deadline.deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(static_cast<long long>(limit));
    deadline.sequence = ++requestDeadlineSequence_;
    deadline.kind = DeadlineKind::StreamTotal;
    deadline.conn = conn;
    deadline.generation = entry.streamTimerGeneration;
    deadline.tag = entry.streamTag;
    deadline.isHttp2 = isHttp2;
    deadline.http2StreamId = http2StreamId;
    entry.streamTotalHeapIt = deadlines_.insert(deadline).first;
    armDeadlineTimer();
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
    const auto now = std::chrono::steady_clock::now();
    if (entry.streamIdleHeapIt)
    {
        auto minInterval = std::chrono::duration_cast<
            std::chrono::milliseconds>(
            std::chrono::seconds(static_cast<long long>(limit)) / 8);
        if (minInterval < std::chrono::milliseconds(250))
            minInterval = std::chrono::milliseconds(250);
        if (now - entry.lastIdleRearm < minInterval)
            return;
        deadlines_.erase(*entry.streamIdleHeapIt);
        entry.streamIdleHeapIt.reset();
    }
    entry.lastIdleRearm = now;
    ++entry.streamIdleGeneration;
    DeadlineEntry deadline;
    deadline.deadline =
        now + std::chrono::seconds(static_cast<long long>(limit));
    deadline.sequence = ++requestDeadlineSequence_;
    deadline.kind = DeadlineKind::StreamIdle;
    deadline.conn = conn;
    deadline.generation = entry.streamIdleGeneration;
    deadline.tag = entry.streamTag;
    deadline.isHttp2 = isHttp2;
    deadline.http2StreamId = http2StreamId;
    entry.streamIdleHeapIt = deadlines_.insert(deadline).first;
    armDeadlineTimer();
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
        if (idlePhase)
            it->second.streamIdleHeapIt.reset();
        else
            it->second.streamTotalHeapIt.reset();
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
    if (idlePhase)
        front.streamIdleHeapIt.reset();
    else
        front.streamTotalHeapIt.reset();
    failConnection(conn, ReqResult::Timeout);
}

#ifdef DROGON_HTTPCLIENTIMPL_HAVE_HTTP3
std::string HttpClientImpl::http3CacheKey(const std::string &host,
                                          uint16_t port) const
{
    std::string key = host;
    key += "|";
    key += std::to_string(port);
    key += "|";
    key += validateCert_ ? "1" : "0";
    key += "|";
    key += clientCertPath_;
    key += "|";
    key += clientKeyPath_;
    key += "|";
    key += std::to_string(sslConfCmds_.size());
    for (const auto &cmd : sslConfCmds_)
    {
        key += "|";
        key += std::to_string(cmd.first.size());
        key += ":";
        key += cmd.first;
        key += "|";
        key += std::to_string(cmd.second.size());
        key += ":";
        key += cmd.second;
    }
    return key;
}

std::shared_ptr<http3::Http3Client> HttpClientImpl::http3ClientFor(
    const std::string &host,
    uint16_t port)
{
    loop_->assertInLoopThread();
    const auto key = http3CacheKey(host, port);
    for (auto it = http3ClientCache_.begin();
         it != http3ClientCache_.end();)
    {
        if (it->second.expired())
            it = http3ClientCache_.erase(it);
        else
            ++it;
    }
    auto it = http3ClientCache_.find(key);
    if (it != http3ClientCache_.end())
    {
        if (auto alive = it->second.lock())
            return alive;
    }
    auto client = drogon::http3::makeHttp3Client(loop_);
    client->setTlsPolicy(makeTlsPolicy());
    http3ClientCache_[key] = client;
    return client;
}

void HttpClientImpl::eraseHttp3Client(const std::string &key,
                                      const http3::Http3Client *client)
{
    loop_->assertInLoopThread();
    auto it = http3ClientCache_.find(key);
    if (it == http3ClientCache_.end())
        return;
    if (auto alive = it->second.lock())
    {
        if (alive.get() == client)
            http3ClientCache_.erase(it);
    }
    else
    {
        http3ClientCache_.erase(it);
    }
}
#endif

void HttpClientImpl::completeHttp3Attempt(const HttpRequestPtr &req,
                                          HttpReqCallback &&callback,
                                          const HttpResponsePtr &resp,
                                          bool threw,
                                          double timeout,
                                          bool idempotent)
{
    loop_->assertInLoopThread();
    // If the request timeout already fired, fireRequestDeadline released the
    // in-flight slot (http3InFlight) and delivered the terminal callback;
    // do not decrement again here.
    bool slotReleasedByTimeout = false;
    if (const auto *timed = callback.target<TimedRequestCallback>())
        slotReleasedByTimeout =
            timed->params && timed->params->timeoutFlag;
    if (!threw && resp)
    {
        auto respImpl = std::dynamic_pointer_cast<HttpResponseImpl>(resp);
        const bool overCap =
            respImpl && !prepareClientResponse(respImpl, 0);
        recordRequestSuccess();
        if (!slotReleasedByTimeout)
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
        if (slotReleasedByTimeout)
        {
            // The request re-enters the counted in-flight state; its
            // eventual terminal path (handleResponse/failConnection) will
            // perform the decrement.
            outstandingRequests_.fetch_add(1, std::memory_order_relaxed);
        }
        enqueueRequest(req, std::move(callback), timeout);
        dispatchRequests();
        return;
    }
    recordRequestFailure();
    if (!slotReleasedByTimeout)
        outstandingRequests_.fetch_sub(1, std::memory_order_relaxed);
    finishClientSpanForRequest(req, 0);
    if (callback)
        callback(ReqResult::NetworkFailure, nullptr);
}
bool HttpClientImpl::redirectFollowable(const HttpRequestPtr &req) const
{
    if (streamCallback_)
        return false;
    auto *impl = static_cast<HttpRequestImpl *>(req.get());
    if (!impl || impl->passThrough() || impl->isStreamMode())
        return false;
    if (dynamic_cast<HttpFileUploadRequest *>(req.get()) != nullptr)
        return false;
    return true;
}

std::string HttpClientImpl::initialRedirectUrl(
    const HttpRequestPtr &req) const
{
    RedirectUrl url;
    url.scheme = useSSL_ ? "https" : "http";
    url.host = domain_.empty() ? cachedServerIp_ : domain_;
    std::transform(url.host.begin(),
                   url.host.end(),
                   url.host.begin(),
                   [](unsigned char c) { return tolower(c); });
    url.port = port();
    url.portExplicit = url.port != redirectDefaultPort(url.scheme);
    std::string path = req->path();
    std::string embeddedQuery;
    bool embeddedHasQuery = false;
    const auto queryPos = path.find('?');
    if (queryPos != std::string::npos)
    {
        embeddedHasQuery = true;
        embeddedQuery = path.substr(queryPos + 1);
        path = path.substr(0, queryPos);
    }
    url.path = path.empty() ? "/" : std::move(path);
    const std::string &query = req->query();
    if (embeddedHasQuery && !query.empty())
    {
        url.query = embeddedQuery + "&" + query;
        url.hasQuery = true;
    }
    else if (embeddedHasQuery)
    {
        url.query = std::move(embeddedQuery);
        url.hasQuery = true;
    }
    else if (!query.empty())
    {
        url.query = query;
        url.hasQuery = true;
    }
    finishRedirectUrl(url);
    return url.normalized;
}

HttpReqCallback HttpClientImpl::makeRedirectHopCallback(
    const std::shared_ptr<RedirectState> &state)
{
    return [weakSelf = weak_from_this(),
            state](ReqResult result, const HttpResponsePtr &resp) {
        if (auto self = weakSelf.lock())
        {
            self->handleRedirectCompletion(state, result, resp);
            return;
        }
        if (!state->finished)
        {
            state->finished = true;
            if (state->userCallback)
                state->userCallback(result, resp);
        }
    };
}

HttpRequestPtr HttpClientImpl::buildRedirectRequest(
    const HttpRequestPtr &currentReq,
    HttpMethod newMethod,
    bool preserveBody,
    bool crossOrigin,
    const std::string &path,
    const std::string &query,
    bool hasQuery)
{
    auto next = HttpRequest::newHttpRequest();
    next->setMethod(newMethod);
    auto *nextImpl = static_cast<HttpRequestImpl *>(next.get());
    nextImpl->setPath(path);
    if (hasQuery)
        nextImpl->setQuery(query);
    for (const auto &header : currentReq->headers())
    {
        const std::string &name = header.first;
        if (name == "host" || name == "content-length")
            continue;
        if (!preserveBody && name == "content-type")
            continue;
        if (crossOrigin && (name == "authorization" || name == "cookie"))
            continue;
        next->addHeader(name, header.second);
    }
    if (!crossOrigin)
    {
        for (const auto &cookie : currentReq->cookies())
            next->addCookie(cookie.first, cookie.second);
    }
    if (preserveBody)
    {
        next->setBody(std::string(currentReq->body()));
        if (currentReq->getHeader("content-type").empty())
        {
            const auto contentType = currentReq->contentType();
            if (contentType != CT_NONE && contentType != CT_CUSTOM)
                next->setContentTypeCode(contentType);
        }
        if (currentReq->contentType() == CT_APPLICATION_X_FORM)
        {
            for (const auto &param : currentReq->parameters())
                next->setParameter(param.first, param.second);
        }
    }
    if (currentReq->version() != Version::kUnknown)
        nextImpl->setVersion(currentReq->version());
    return next;
}

void HttpClientImpl::copySettingsToRedirectClient(
    HttpClientImpl &other,
    bool stripSensitiveHeaders) const
{
    other.connectTimeoutSeconds_.store(
        connectTimeoutSeconds_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.dnsCacheTimeout_.store(
        dnsCacheTimeout_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.maxRetries_.store(maxRetries_.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
    other.retryNonIdempotent_.store(
        retryNonIdempotent_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.maxResponseBodySize_.store(
        maxResponseBodySize_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.maxInFlightRequests_.store(
        maxInFlightRequests_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.maxIdleConnections_.store(
        maxIdleConnections_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.maxPooledConnections_.store(
        maxPooledConnections_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.poolIdleTimeoutSeconds_.store(
        poolIdleTimeoutSeconds_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.maxPooledBytes_.store(
        maxPooledBytes_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.http2Enabled_.store(http2Enabled_.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
    other.http3Enabled_.store(http3Enabled_.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
    other.connectionSharing_.store(
        connectionSharing_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.breakerEnabled_.store(
        breakerEnabled_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.breakerFailureThreshold_.store(
        breakerFailureThreshold_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.breakerCooldownSeconds_.store(
        breakerCooldownSeconds_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.streamMaxDurationSeconds_.store(
        streamMaxDurationSeconds_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.streamIdleTimeoutSeconds_.store(
        streamIdleTimeoutSeconds_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.followRedirects_.store(false, std::memory_order_relaxed);
    other.followRedirectMaxHops_.store(
        followRedirectMaxHops_.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
    other.userAgent_ = userAgent_;
    other.sockOptCallback_ = sockOptCallback_;
    other.enableCookies_ = enableCookies_;
    for (const auto &header : headers_)
    {
        if (stripSensitiveHeaders &&
            (header.first == "authorization" || header.first == "cookie"))
            continue;
        other.headers_[header.first] = header.second;
    }
    const auto snapshot = ssrfPolicySnapshot(ssrfPolicyMutex_, ssrfPolicy_);
    if (snapshot)
        other.setSsrfPolicy(*snapshot);
    else
        other.disableSsrfGuard();
}

void HttpClientImpl::handleRedirectCompletion(
    const std::shared_ptr<RedirectState> &state,
    ReqResult result,
    const HttpResponsePtr &resp)
{
    loop_->assertInLoopThread();
    if (state->finished)
        return;
    const auto finish = [&state](ReqResult finalResult,
                                       const HttpResponsePtr &finalResp) {
        state->finished = true;
        finishClientSpanForRequest(
            state->originalReq,
            finalResp ? static_cast<uint16_t>(finalResp->statusCode()) : 0);
        if (state->userCallback)
            state->userCallback(finalResult, finalResp);
    };
    if (result != ReqResult::Ok || !resp)
    {
        finish(result, nullptr);
        return;
    }
    const int code = static_cast<int>(resp->statusCode());
    if (code != 301 && code != 302 && code != 303 && code != 307 &&
        code != 308)
    {
        finish(ReqResult::Ok, resp);
        return;
    }
    const std::string &location = resp->getHeader("location");
    if (location.empty())
    {
        finish(ReqResult::Ok, resp);
        return;
    }
    RedirectUrl current;
    if (!parseAbsoluteRedirectUrl(state->currentUrl, current))
    {
        finish(ReqResult::Ok, resp);
        return;
    }
    const auto target = resolveRedirectLocation(current, location);
    if (!target.valid)
    {
        finish(ReqResult::Ok, resp);
        return;
    }
    const bool crossOrigin = target.origin != current.origin;
    if (crossOrigin && proxy_)
    {
        finish(ReqResult::Ok, resp);
        return;
    }
    if (state->hopsUsed >= state->maxHops)
    {
        LOG_WARN << "HttpClient redirect chain exceeded maxHops="
                 << state->maxHops << " at " << target.normalized;
        finish(ReqResult::NetworkFailure, nullptr);
        return;
    }
    if (state->visited.count(target.normalized) != 0)
    {
        LOG_WARN << "HttpClient redirect loop detected at "
                 << target.normalized;
        finish(ReqResult::NetworkFailure, nullptr);
        return;
    }
    const HttpMethod currentMethod = state->currentReq->method();
    HttpMethod newMethod = currentMethod;
    bool preserveBody = true;
    if (code == 303)
    {
        if (currentMethod != Head)
        {
            newMethod = Get;
            preserveBody = false;
        }
    }
    else if (code == 301 || code == 302)
    {
        if (currentMethod == Post)
        {
            newMethod = Get;
            preserveBody = false;
        }
    }
    auto nextReq = buildRedirectRequest(state->currentReq,
                                        newMethod,
                                        preserveBody,
                                        crossOrigin,
                                        target.path,
                                        target.query,
                                        target.hasQuery);
    state->visited.insert(target.normalized);
    ++state->hopsUsed;
    state->currentUrl = target.normalized;
    state->currentReq = nextReq;
    auto hopCallback = makeRedirectHopCallback(state);
    if (!crossOrigin)
    {
        state->hopClient.reset();
        sendRequestInLoopImpl(nextReq, std::move(hopCallback), state->timeout,
                              true);
        return;
    }
    std::string originUrl =
        target.scheme + "://" + redirectHostDisplay(target.host);
    if (target.portExplicit)
        originUrl += ":" + std::to_string(target.port);
    const std::string cacheKey = originUrl + '\x1f' + clientCertPath_ +
                                 '\x1f' + clientKeyPath_;
    std::shared_ptr<HttpClientImpl> hopClient;
    if (auto it = redirectClientCache_.find(cacheKey);
        it != redirectClientCache_.end())
        hopClient = it->second.lock();
    if (!hopClient)
    {
        hopClient =
            std::make_shared<HttpClientImpl>(loop_, originUrl, validateCert_);
        copySettingsToRedirectClient(*hopClient, true);
        constexpr size_t kMaxRedirectClients = 16;
        if (redirectClientCache_.size() >= kMaxRedirectClients)
        {
            for (auto it = redirectClientCache_.begin();
                 it != redirectClientCache_.end() &&
                 redirectClientCache_.size() >= kMaxRedirectClients;)
            {
                if (it->second.expired())
                    it = redirectClientCache_.erase(it);
                else
                    ++it;
            }
            while (redirectClientCache_.size() >= kMaxRedirectClients)
                redirectClientCache_.erase(
                    redirectClientCache_.begin());
        }
        redirectClientCache_[cacheKey] = hopClient;
    }
    state->hopClient = hopClient;
    hopClient->sendRequest(nextReq, std::move(hopCallback), state->timeout);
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
    if (idleConns_.empty() && poolTimerId_ != ultrantor::InvalidTimerId)
    {
        loop_->invalidateTimer(poolTimerId_);
        poolTimerId_ = ultrantor::InvalidTimerId;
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
    size_t total = sendScratch_.capacityBytes() +
                   sendSlices_.capacity() * sizeof(ultrantor::IoSlice);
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
        if (loop_)
        {
            loop_->queueInLoop([weakPtr = weak_from_this()]() {
                if (auto self = weakPtr.lock())
                    self->dispatchRequests();
            });
        }
        return;
    }
    loop_->queueInLoop([weakPtr = weak_from_this(), depth]() {
        if (auto self = weakPtr.lock())
        {
            self->pipeliningDepth_ = depth;
            self->dispatchRequests();
        }
    });
}
