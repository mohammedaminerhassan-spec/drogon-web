#include "Http3Client.h"
#ifdef USE_HTTP3
#include "../HttpAppFrameworkImpl.h"
#include "../HttpRequestImpl.h"
#include "../HttpResponseImpl.h"
#include "../HttpUtils.h"
#include <drogon/HttpResponse.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/net/Channel.h>
#include <ultrantor/net/Resolver.h>
#include <ultrantor/utils/Logger.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <coroutine>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <gnutls/gnutls.h>
#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_gnutls.h>

namespace drogon
{
namespace http3
{
namespace
{

constexpr std::size_t kScidLen = 8;
constexpr std::size_t kDcidLen = 8;
constexpr std::size_t kRecvBufSize = 64 * 1024;
constexpr std::size_t kPacketBufSize = 2048;
constexpr std::size_t kMaxTxUdpPayloadSize = 1452;
constexpr uint64_t kInitialMaxStreamData = 1ull << 20;
constexpr uint64_t kInitialMaxData = 16ull << 20;
constexpr std::size_t kMaxPendingBytesPerConn = 1u << 20;
constexpr int kMaxPacketsPerPump = 256;
constexpr std::size_t kIoChunkSize = 64 * 1024;
constexpr double kDefaultTimeoutSec = 10.0;
// Concurrent client streams per connection. Matches the transport
// parameter and nghttp3 limits set at connection creation below.
constexpr std::size_t kMaxClientStreams = 16;
// Idle pooled connections kept per Http3Client::Impl and how long an
// idle connection survives before it is torn down.
constexpr std::size_t kMaxIdleConns = 16;
constexpr double kIdleTimeoutSec = 30.0;

uint64_t nowNs()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}
bool fillRandom(unsigned char *dest, std::size_t len)
{
    std::size_t done = 0;
#if defined(__linux__)
    while (done < len)
    {
        const ssize_t n = ::getrandom(dest + done, len - done, 0);
        if (n > 0)
        {
            done += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        break;
    }
    if (done >= len)
        return true;
    const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    while (done < len)
    {
        const ssize_t n = ::read(fd, dest + done, len - done);
        if (n > 0)
        {
            done += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        ::close(fd);
        return false;
    }
    ::close(fd);
    return true;
#else
    (void)dest;
    (void)len;
    return false;
#endif
}
bool hasControlChar(std::string_view value)
{
    for (const unsigned char c : value)
    {
        if (c < 0x20 || c == 0x7F)
            return true;
    }
    return false;
}

}

struct Http3ClientConn;
struct Http3StreamState;

struct Http3RequestState
{
    std::shared_ptr<Http3Client::Impl> core;
    std::shared_ptr<Http3ClientConn> conn;
    HttpRequestPtr req;
    std::string host;
    uint16_t port{0};
    double timeoutSec{0.0};
    std::coroutine_handle<> handle{};
    HttpResponsePtr result;
    bool done{false};
    ultrantor::TimerId timeoutTimer{ultrantor::InvalidTimerId};
    bool timerArmed{false};
    uint64_t generation{0};
};

struct Http3StreamState
{
    int64_t streamId{0};
    Http3ClientConn *conn{nullptr};
    std::shared_ptr<Http3RequestState> requestState;
    HttpResponseImplPtr resp;
    std::string bodyAccum;
    std::size_t bodyBytes{0};
    bool headersDone{false};
    bool statusSeen{false};
    bool trailers{false};
    bool completed{false};
    std::size_t headerCount{0};
    std::size_t headerBytes{0};
    std::string headerScratch;
    std::string_view reqBody;
    std::size_t reqBodyOffset{0};
    // One contiguous block holding every header name and value,
    // mirroring the HTTP/2 client arena: nghttp3_nv entries point
    // into it and are fixed up only after the block is complete.
    std::string nvArena;
    std::vector<nghttp3_nv> nvs;
};

struct Http3ClientConn : public std::enable_shared_from_this<Http3ClientConn>
{
    struct PendingDatagram
    {
        std::string bytes;
        uint32_t ecn{0};
    };

    ~Http3ClientConn();

    ngtcp2_conn *quicConn{nullptr};
    nghttp3_conn *http3Conn{nullptr};
    std::shared_ptr<Http3Client::Impl> core;
    ultrantor::EventLoop *loop{nullptr};
    ultrantor::TLSPolicyPtr tlsPolicy;
    std::string hostForVerify;
    uint64_t connId{0};

    int fd{-1};
    std::unique_ptr<ultrantor::Channel> channel;
    gnutls_session_t tlsSession{nullptr};
    gnutls_certificate_credentials_t tlsCred{nullptr};
    ngtcp2_crypto_conn_ref cryptoRef{};
    ngtcp2_path_storage pathStorage{};
    unsigned char peerRaw[sizeof(struct sockaddr_storage)]{};
    unsigned int peerRawLen{0};
    unsigned char localRaw[sizeof(struct sockaddr_storage)]{};
    unsigned int localRawLen{0};
    ultrantor::InetAddress peerAddr;

    // Requests accepted by this connection but not yet submitted on
    // a stream (still handshaking, or waiting for a free stream
    // slot). One bidi stream is opened per submitted request.
    std::deque<std::shared_ptr<Http3RequestState>> pendingRequests;
    std::string poolKey;
    bool drainDeferred{false};
    ultrantor::TimerId idleTimerId{ultrantor::InvalidTimerId};
    bool idleArmed{false};
    uint64_t idleGeneration{0};
    std::array<unsigned char, kPacketBufSize> packetBuf{};
    std::array<unsigned char, kRecvBufSize> recvBuf{};
    std::deque<PendingDatagram> pendingOut;
    std::size_t pendingBytes{0};

    bool handshakeDone{false};
    bool http3Bound{false};
    bool pumping{false};
    bool writePending{false};
    bool inRead{false};
    bool destroyed{false};
    bool finished{false};
    bool fatalPending{false};
    bool wantPumpOnDrain{false};
    bool peerGoaway{false};
    int64_t peerGoawayId{0};

    uint64_t expiryGeneration{0};
    uint64_t scheduledExpiryNs{0};
    ultrantor::TimerId expiryTimer{ultrantor::InvalidTimerId};
    bool expiryArmed{false};

    std::unordered_map<int64_t, std::shared_ptr<Http3StreamState>> streams;
};

struct Http3Client::Impl
{
    ultrantor::EventLoop *loop{nullptr};
    ultrantor::TLSPolicyPtr tlsPolicy;
    std::shared_ptr<ultrantor::Resolver> resolver;
    std::unordered_map<uint64_t, std::shared_ptr<Http3ClientConn>> conns;
    // Reusable connections by origin key (host-for-verify, port and
    // TLS policy fingerprint; see poolKeyFor). Holds connecting and
    // idle connections; multiplexed busy connections stay registered
    // here too and accept further streams until GOAWAY or teardown.
    // A key is never reused across a different TLS policy or SNI.
    std::unordered_map<std::string, std::shared_ptr<Http3ClientConn>>
        reusableConns;
    uint64_t nextConnId{1};
    bool destroyed{false};
    std::size_t maxResponseBodySize{0};
};

Http3ClientConn::~Http3ClientConn() = default;

namespace
{

std::shared_ptr<Http3StreamState> findStream(Http3ClientConn *conn,
                                             int64_t streamId)
{
    if (!conn)
        return nullptr;
    auto it = conn->streams.find(streamId);
    return it == conn->streams.end() ? nullptr : it->second;
}

void completeRequest(const std::shared_ptr<Http3RequestState> &state,
                     HttpResponsePtr resp);
void failRequest(const std::shared_ptr<Http3RequestState> &state,
                 const char *reason);
void destroyClientConnection(const std::shared_ptr<Http3ClientConn> &conn);
void requestClientFlush(Http3ClientConn &conn);
void scheduleClientExpiry(Http3ClientConn &conn);
void failPendingRequests(Http3ClientConn &conn, const char *reason);
void failAllRequests(Http3ClientConn &conn, const char *reason);
void disarmIdleTimer(Http3ClientConn &conn);
void drainPendingRequests(Http3ClientConn &conn, bool force);
void maybeReturnToIdle(const std::shared_ptr<Http3ClientConn> &conn);
void onRequestFinished(const std::shared_ptr<Http3ClientConn> &conn);
bool submitRequestOnConn(Http3ClientConn &conn,
                         const std::shared_ptr<Http3RequestState> &state);
void armRequestTimeout(const std::shared_ptr<Http3RequestState> &state);

void disarmRequestTimeout(Http3RequestState &state)
{
    if (!state.timerArmed)
        return;
    if (state.core && state.core->loop)
        state.core->loop->invalidateTimer(state.timeoutTimer);
    state.timerArmed = false;
    state.timeoutTimer = ultrantor::InvalidTimerId;
}

void completeRequest(const std::shared_ptr<Http3RequestState> &state,
                     HttpResponsePtr resp)
{
    if (!state || state->done)
        return;
    state->done = true;
    disarmRequestTimeout(*state);
    auto *loop = state->core ? state->core->loop : nullptr;
    auto finish = [state, resp = std::move(resp)]() mutable {
        state->result = std::move(resp);
        auto conn = state->conn;
        if (state->handle)
        {
            auto handle = state->handle;
            state->handle = nullptr;
            handle.resume();
        }
        if (conn)
            onRequestFinished(conn);
    };
    if (loop)
    {
        loop->runAfter(0.0, std::move(finish));
    }
    else
    {
        finish();
    }
}

void failRequest(const std::shared_ptr<Http3RequestState> &state,
                 const char *reason)
{
    if (!state || state->done)
        return;
    LOG_ERROR << "Http3Client request to " << state->host << ':'
              << state->port << " failed: " << reason;
    completeRequest(state, nullptr);
}

void destroyClientConnection(const std::shared_ptr<Http3ClientConn> &conn)
{
    if (!conn || conn->destroyed)
        return;
    conn->destroyed = true;
    conn->finished = true;
    disarmIdleTimer(*conn);
    if (conn->core && conn->loop && conn->expiryArmed)
    {
        conn->loop->invalidateTimer(conn->expiryTimer);
        conn->expiryArmed = false;
        conn->expiryTimer = ultrantor::InvalidTimerId;
    }
    ++conn->expiryGeneration;
    if (conn->core)
    {
        auto it = conn->core->conns.find(conn->connId);
        if (it != conn->core->conns.end() && it->second == conn)
            conn->core->conns.erase(it);
        if (!conn->poolKey.empty())
        {
            auto rit = conn->core->reusableConns.find(conn->poolKey);
            if (rit != conn->core->reusableConns.end() &&
                rit->second == conn)
                conn->core->reusableConns.erase(rit);
        }
    }
    // Safety net: anything still queued or in flight on this
    // connection fails here. Completions are deferred by
    // failRequest, so this cannot reenter teardown.
    failAllRequests(*conn, "connection destroyed");
    if (conn->channel)
    {
        conn->channel->disableAll();
        conn->channel->remove();
        conn->channel.reset();
    }
#if defined(__linux__)
    if (conn->fd >= 0)
    {
        ::close(conn->fd);
        conn->fd = -1;
    }
#endif
    conn->pendingOut.clear();
    conn->pendingBytes = 0;
    nghttp3_conn *h3 = conn->http3Conn;
    conn->http3Conn = nullptr;
    if (h3 != nullptr)
        nghttp3_conn_del(h3);
    conn->streams.clear();
    ngtcp2_conn *quic = conn->quicConn;
    conn->quicConn = nullptr;
    if (quic != nullptr)
        ngtcp2_conn_del(quic);
    if (conn->tlsSession != nullptr)
    {
        gnutls_deinit(conn->tlsSession);
        conn->tlsSession = nullptr;
    }
    if (conn->tlsCred != nullptr)
    {
        gnutls_certificate_free_credentials(conn->tlsCred);
        conn->tlsCred = nullptr;
    }
}

void disarmIdleTimer(Http3ClientConn &conn)
{
    ++conn.idleGeneration;
    if (conn.idleArmed)
    {
        if (conn.loop)
            conn.loop->invalidateTimer(conn.idleTimerId);
        conn.idleArmed = false;
        conn.idleTimerId = ultrantor::InvalidTimerId;
    }
}

void armIdleTimer(const std::shared_ptr<Http3ClientConn> &conn)
{
    if (!conn || !conn->loop || conn->destroyed || conn->finished)
        return;
    disarmIdleTimer(*conn);
    const uint64_t generation = ++conn->idleGeneration;
    conn->idleTimerId = conn->loop->runAfter(
        kIdleTimeoutSec,
        [weakSelf = conn->weak_from_this(), generation]() {
            auto locked = weakSelf.lock();
            if (!locked || locked->destroyed || locked->finished ||
                locked->idleGeneration != generation)
                return;
            locked->idleArmed = false;
            locked->idleTimerId = ultrantor::InvalidTimerId;
            if (locked->streams.empty() && locked->pendingRequests.empty())
                destroyClientConnection(locked);
        });
    conn->idleArmed = true;
}

void failPendingRequests(Http3ClientConn &conn, const char *reason)
{
    auto pending = conn.pendingRequests;
    conn.pendingRequests.clear();
    for (auto &state : pending)
    {
        state->conn.reset();
        failRequest(state, reason);
    }
}

void failAllRequests(Http3ClientConn &conn, const char *reason)
{
    failPendingRequests(conn, reason);
    std::vector<std::shared_ptr<Http3RequestState>> states;
    states.reserve(conn.streams.size());
    for (auto &kv : conn.streams)
    {
        if (kv.second && kv.second->requestState)
            states.push_back(kv.second->requestState);
    }
    for (auto &state : states)
    {
        state->conn.reset();
        failRequest(state, reason);
    }
}

void maybeReturnToIdle(const std::shared_ptr<Http3ClientConn> &conn)
{
    if (!conn || conn->destroyed || conn->finished)
        return;
    if (!conn->pendingRequests.empty() || !conn->streams.empty())
        return;
    if (conn->peerGoaway)
    {
        destroyClientConnection(conn);
        return;
    }
    std::size_t idleCount = 0;
    if (conn->core)
    {
        for (auto &kv : conn->core->reusableConns)
        {
            const auto &other = kv.second;
            if (other && !other->destroyed && !other->finished &&
                other->streams.empty() && other->pendingRequests.empty())
                ++idleCount;
        }
    }
    if (idleCount >= kMaxIdleConns)
    {
        destroyClientConnection(conn);
        return;
    }
    armIdleTimer(conn);
}

void drainPendingRequests(Http3ClientConn &conn, bool force)
{
    if (conn.destroyed || conn.finished || !conn.http3Bound)
        return;
    if (conn.pendingRequests.empty())
    {
        conn.drainDeferred = false;
        return;
    }
    if (!force && (conn.pumping || conn.inRead))
    {
        // Submitting from inside the pump/read machinery could
        // disturb the in-flight writev/read iteration. Retry at the
        // next safe point (flush tail or request completion).
        conn.drainDeferred = true;
        return;
    }
    conn.drainDeferred = false;
    disarmIdleTimer(conn);
    bool submittedAny = false;
    while (!conn.pendingRequests.empty() &&
           conn.streams.size() < kMaxClientStreams)
    {
        auto state = conn.pendingRequests.front();
        conn.pendingRequests.pop_front();
        if (state->done)
            continue;
        if (submitRequestOnConn(conn, state))
            submittedAny = true;
    }
    if (!conn.pendingRequests.empty())
        conn.drainDeferred = true;
    // Pump what was just submitted. Skipped when nothing was
    // submitted (e.g. still at the stream cap), which also keeps
    // the flush-tail drain from recursing.
    if (submittedAny)
        requestClientFlush(conn);
}

void onRequestFinished(const std::shared_ptr<Http3ClientConn> &conn)
{
    if (!conn || conn->destroyed || conn->finished)
        return;
    drainPendingRequests(*conn, false);
    maybeReturnToIdle(conn);
}

std::size_t responseBodyCap(const Http3Client::Impl *core)
{
    if (core && core->maxResponseBodySize != 0)
        return core->maxResponseBodySize;
    return HttpAppFrameworkImpl::instance().getClientMaxBodySize();
}

ssize_t trySendDatagram(int fd,
                        const unsigned char *addr,
                        unsigned int addrLen,
                        const ngtcp2_pkt_info *pi,
                        const unsigned char *data,
                        std::size_t len)
{
#if defined(__linux__)
    if (fd < 0 || addr == nullptr || data == nullptr || addrLen == 0 ||
        addrLen > sizeof(struct sockaddr_storage))
    {
        errno = EINVAL;
        return -1;
    }
    struct sockaddr_storage ss{};
    std::memcpy(&ss, addr, addrLen);
    struct msghdr msg{};
    struct iovec iov{};
    iov.iov_base = const_cast<unsigned char *>(data);
    iov.iov_len = len;
    msg.msg_name = &ss;
    msg.msg_namelen = static_cast<socklen_t>(addrLen);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    alignas(cmsghdr) unsigned char ctrlBuf[256]{};
    if (pi != nullptr && pi->ecn != NGTCP2_ECN_NOT_ECT)
    {
        const std::size_t need = CMSG_SPACE(sizeof(int));
        if (need <= sizeof(ctrlBuf))
        {
            msg.msg_control = ctrlBuf;
            msg.msg_controllen = need;
            struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
            if (cmsg != nullptr)
            {
                const int ecn = static_cast<int>(pi->ecn & NGTCP2_ECN_MASK);
                if (ss.ss_family == AF_INET)
                {
                    cmsg->cmsg_level = IPPROTO_IP;
                    cmsg->cmsg_type = IP_TOS;
                }
                else if (ss.ss_family == AF_INET6)
                {
                    cmsg->cmsg_level = IPPROTO_IPV6;
                    cmsg->cmsg_type = IPV6_TCLASS;
                }
                else
                {
                    msg.msg_control = nullptr;
                    msg.msg_controllen = 0;
                }
                if (msg.msg_control != nullptr)
                {
                    cmsg->cmsg_len = need;
                    std::memcpy(CMSG_DATA(cmsg), &ecn, sizeof(int));
                }
            }
        }
    }
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    ssize_t n;
    do
    {
        n = ::sendmsg(fd, &msg, flags);
    } while (n < 0 && errno == EINTR);
    return n;
#else
    (void)fd;
    (void)addr;
    (void)addrLen;
    (void)pi;
    (void)data;
    (void)len;
    errno = ENOSYS;
    return -1;
#endif
}

int sendOrQueueClientDatagram(Http3ClientConn &conn,
                              const unsigned char *data,
                              std::size_t datalen,
                              uint32_t ecn)
{
#if defined(__linux__)
    if (data == nullptr || datalen == 0 || conn.peerRawLen == 0)
        return -1;
    ngtcp2_pkt_info pi{};
    pi.ecn = ecn & NGTCP2_ECN_MASK;
    const ssize_t n = trySendDatagram(conn.fd, conn.peerRaw, conn.peerRawLen,
                                      &pi, data, datalen);
    if (n == static_cast<ssize_t>(datalen))
        return 0;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
    {
        conn.pendingOut.push_back(Http3ClientConn::PendingDatagram{
            std::string(reinterpret_cast<const char *>(data), datalen),
            ecn & NGTCP2_ECN_MASK});
        conn.pendingBytes += datalen;
        if (conn.channel)
            conn.channel->enableWriting();
        return 0;
    }
    if (n >= 0)
    {
        LOG_TRACE << "Http3Client partial UDP send dropped: " << n << '/'
                  << datalen;
        return -1;
    }
    LOG_TRACE << "Http3Client sendmsg failed: " << std::strerror(errno);
    return -1;
#else
    (void)conn;
    (void)data;
    (void)datalen;
    (void)ecn;
    return -1;
#endif
}

void sendPendingClientDatagrams(Http3ClientConn &conn)
{
#if defined(__linux__)
    while (!conn.pendingOut.empty())
    {
        auto &front = conn.pendingOut.front();
        ngtcp2_pkt_info pi{};
        pi.ecn = front.ecn;
        const ssize_t n = trySendDatagram(
            conn.fd, conn.peerRaw, conn.peerRawLen, &pi,
            reinterpret_cast<const unsigned char *>(front.bytes.data()),
            front.bytes.size());
        if (n == static_cast<ssize_t>(front.bytes.size()))
        {
            conn.pendingBytes -= front.bytes.size();
            conn.pendingOut.pop_front();
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        LOG_TRACE << "Http3Client dropping queued datagram after send "
                     "error: "
                  << std::strerror(errno);
        conn.pendingBytes -= front.bytes.size();
        conn.pendingOut.pop_front();
    }
    if (conn.pendingOut.empty() && conn.channel)
        conn.channel->disableWriting();
    if (conn.pendingOut.empty() && conn.wantPumpOnDrain && !conn.destroyed &&
        !conn.finished)
    {
        conn.wantPumpOnDrain = false;
        requestClientFlush(conn);
    }
#endif
}

bool pumpClientConnection(Http3ClientConn &conn)
{
    if (conn.destroyed || conn.finished || conn.quicConn == nullptr)
        return false;
    if (conn.pumping || conn.inRead)
    {
        conn.writePending = true;
        return false;
    }
    conn.pumping = true;
    conn.writePending = false;
    bool progress = false;
    bool fatal = false;
    bool triedIdle = false;
    int iter = 0;
    for (; iter < kMaxPacketsPerPump && !fatal; ++iter)
    {
        if (conn.destroyed || conn.finished || conn.quicConn == nullptr)
            break;
        if (conn.pendingBytes >= kMaxPendingBytesPerConn)
        {
            conn.wantPumpOnDrain = true;
            break;
        }
        int64_t streamId = -1;
        int fin = 0;
        nghttp3_vec vecs[16]{};
        nghttp3_ssize nvec = 0;
        if (conn.http3Conn != nullptr)
        {
            nvec = nghttp3_conn_writev_stream(conn.http3Conn, &streamId, &fin,
                                              vecs, 16);
            if (nvec < 0)
            {
                LOG_ERROR << "Http3Client nghttp3_conn_writev_stream failed: "
                          << nvec;
                fatal = true;
                break;
            }
        }
        const bool hasH3Data = streamId != -1;
        if (!hasH3Data && triedIdle)
            break;
        ngtcp2_path_storage outPs{};
        ngtcp2_path_storage_init(
            &outPs,
            reinterpret_cast<const struct sockaddr *>(conn.localRaw),
            static_cast<ngtcp2_socklen>(conn.localRawLen),
            reinterpret_cast<const struct sockaddr *>(conn.peerRaw),
            static_cast<ngtcp2_socklen>(conn.peerRawLen), nullptr);
        ngtcp2_pkt_info pi{};
        const uint64_t ts = nowNs();
        ngtcp2_ssize pdatalen = -1;
        ngtcp2_ssize nwritten = 0;
        if (hasH3Data)
        {
            ngtcp2_vec tv[16]{};
            const std::size_t tvCnt =
                nvec > 0 ? static_cast<std::size_t>(nvec) : 0;
            for (std::size_t i = 0; i < tvCnt; ++i)
            {
                tv[i].base = vecs[i].base;
                tv[i].len = vecs[i].len;
            }
            const uint32_t wflags =
                fin ? NGTCP2_WRITE_STREAM_FLAG_FIN
                    : NGTCP2_WRITE_STREAM_FLAG_NONE;
            nwritten = ngtcp2_conn_writev_stream(
                conn.quicConn, &outPs.path, &pi, conn.packetBuf.data(),
                conn.packetBuf.size(), &pdatalen, wflags, streamId,
                tvCnt != 0 ? tv : nullptr, tvCnt, ts);
        }
        else
        {
            triedIdle = true;
            nwritten = ngtcp2_conn_writev_stream(
                conn.quicConn, &outPs.path, &pi, conn.packetBuf.data(),
                conn.packetBuf.size(), &pdatalen,
                NGTCP2_WRITE_STREAM_FLAG_NONE, -1, nullptr, 0, ts);
        }
        if (nwritten == NGTCP2_ERR_STREAM_DATA_BLOCKED ||
            nwritten == NGTCP2_ERR_STREAM_NOT_FOUND ||
            nwritten == NGTCP2_ERR_STREAM_SHUT_WR)
        {
            if (hasH3Data && conn.http3Conn != nullptr)
                nghttp3_conn_block_stream(conn.http3Conn, streamId);
            if (hasH3Data && !triedIdle)
                continue;
            break;
        }
        if (nwritten < 0)
        {
            LOG_TRACE << "Http3Client ngtcp2_conn_writev_stream failed: "
                      << nwritten;
            fatal = true;
            break;
        }
        if (nwritten == 0)
        {
            if (hasH3Data && conn.http3Conn != nullptr)
            {
                nghttp3_conn_block_stream(conn.http3Conn, streamId);
                if (!triedIdle)
                    continue;
            }
            break;
        }
        progress = true;
        ngtcp2_conn_update_pkt_tx_time(conn.quicConn, ts);
        if (hasH3Data && conn.http3Conn != nullptr)
        {
            const std::size_t accepted =
                pdatalen > 0 ? static_cast<std::size_t>(pdatalen) : 0;
            const int arc = nghttp3_conn_add_write_offset(
                conn.http3Conn, streamId, accepted);
            if (arc < 0 && arc != NGHTTP3_ERR_STREAM_NOT_FOUND)
            {
                LOG_TRACE << "Http3Client nghttp3_conn_add_write_offset "
                             "failed: "
                          << arc;
            }
        }
        (void)sendOrQueueClientDatagram(conn, conn.packetBuf.data(),
                                        static_cast<std::size_t>(nwritten),
                                        pi.ecn);
        if (!hasH3Data)
            continue;
    }
    conn.pumping = false;
    if (fatal)
    {
        conn.fatalPending = true;
    }
    else
    {
        scheduleClientExpiry(conn);
        if (progress && iter >= kMaxPacketsPerPump && conn.loop != nullptr)
        {
            auto weakSelf = conn.weak_from_this();
            (void)conn.loop->runAfter(0.0, [weakSelf]() {
                if (auto locked = weakSelf.lock())
                {
                    if (!locked->destroyed && !locked->finished)
                        requestClientFlush(*locked);
                }
            });
        }
    }
    return progress;
}

void requestClientFlush(Http3ClientConn &conn)
{
    if (conn.destroyed || conn.finished || conn.quicConn == nullptr)
        return;
    if (conn.loop != nullptr)
        conn.loop->assertInLoopThread();
    if (conn.pumping || conn.inRead)
    {
        conn.writePending = true;
        return;
    }
    (void)pumpClientConnection(conn);
    if (conn.writePending && !conn.destroyed && !conn.finished &&
        !conn.pumping && !conn.inRead)
    {
        conn.writePending = false;
        (void)pumpClientConnection(conn);
    }
    if (conn.fatalPending)
    {
        conn.fatalPending = false;
        failAllRequests(conn, "QUIC pump failure");
        if (auto self = conn.weak_from_this().lock())
            destroyClientConnection(self);
        return;
    }
    if (!conn.destroyed && !conn.finished && conn.drainDeferred &&
        !conn.pumping && !conn.inRead)
    {
        conn.drainDeferred = false;
        drainPendingRequests(conn, false);
    }
}

void scheduleClientExpiry(Http3ClientConn &conn)
{
    if (conn.destroyed || conn.finished || conn.quicConn == nullptr ||
        conn.loop == nullptr)
        return;
    const ngtcp2_tstamp expiry = ngtcp2_conn_get_expiry(conn.quicConn);
    if (expiry == (std::numeric_limits<ngtcp2_tstamp>::max)())
    {
        if (conn.expiryArmed)
        {
            conn.loop->invalidateTimer(conn.expiryTimer);
            conn.expiryArmed = false;
            conn.expiryTimer = ultrantor::InvalidTimerId;
            conn.scheduledExpiryNs = 0;
        }
        return;
    }
    if (conn.expiryArmed && conn.scheduledExpiryNs == expiry)
        return;
    if (conn.expiryArmed)
    {
        conn.loop->invalidateTimer(conn.expiryTimer);
        conn.expiryArmed = false;
        conn.expiryTimer = ultrantor::InvalidTimerId;
    }
    const uint64_t now = nowNs();
    double delaySec = 0.001;
    if (expiry > now)
        delaySec = static_cast<double>(expiry - now) / 1000000000.0;
    const uint64_t generation = ++conn.expiryGeneration;
    auto weakSelf = conn.weak_from_this();
    conn.expiryTimer = conn.loop->runAfter(
        delaySec, [weakSelf, generation]() {
            if (auto locked = weakSelf.lock())
            {
                if (locked->destroyed || locked->finished ||
                    locked->quicConn == nullptr ||
                    locked->expiryGeneration != generation)
                    return;
                locked->expiryArmed = false;
                locked->expiryTimer = ultrantor::InvalidTimerId;
                const int rc =
                    ngtcp2_conn_handle_expiry(locked->quicConn, nowNs());
                if (rc == NGTCP2_ERR_IDLE_CLOSE ||
                    rc == NGTCP2_ERR_HANDSHAKE_TIMEOUT ||
                    (rc < 0 && ngtcp2_err_is_fatal(rc) != 0))
                {
                    LOG_TRACE << "Http3Client expiry teardown: " << rc;
                    failAllRequests(*locked, "connection expiry");
                    destroyClientConnection(locked);
                    return;
                }
                if (rc < 0)
                {
                    LOG_TRACE << "Http3Client ngtcp2_conn_handle_expiry "
                                 "returned: "
                              << rc;
                }
                requestClientFlush(*locked);
            }
        });
    conn.scheduledExpiryNs = expiry;
    conn.expiryArmed = true;
}

bool writeClientConnectionClose(Http3ClientConn &conn, int libErr)
{
    if (conn.destroyed || conn.quicConn == nullptr)
        return false;
    ngtcp2_connection_close_error ccerr{};
    ngtcp2_connection_close_error_default(&ccerr);
    if (libErr == NGTCP2_ERR_CRYPTO)
    {
        const uint8_t alert = ngtcp2_conn_get_tls_alert(conn.quicConn);
        if (alert != 0)
        {
            ngtcp2_connection_close_error_set_transport_error_tls_alert(
                &ccerr, alert, nullptr, 0);
        }
        else
        {
            ngtcp2_connection_close_error_set_transport_error_liberr(
                &ccerr, libErr, nullptr, 0);
        }
    }
    else
    {
        ngtcp2_connection_close_error_set_transport_error_liberr(
            &ccerr, libErr, nullptr, 0);
    }
    ngtcp2_path_storage ps{};
    ngtcp2_path_storage_init(
        &ps,
        reinterpret_cast<const struct sockaddr *>(conn.localRaw),
        static_cast<ngtcp2_socklen>(conn.localRawLen),
        reinterpret_cast<const struct sockaddr *>(conn.peerRaw),
        static_cast<ngtcp2_socklen>(conn.peerRawLen), nullptr);
    ngtcp2_pkt_info pi{};
    const ngtcp2_ssize nwritten = ngtcp2_conn_write_connection_close(
        conn.quicConn, &ps.path, &pi, conn.packetBuf.data(),
        conn.packetBuf.size(), &ccerr, nowNs());
    if (nwritten <= 0)
        return false;
    (void)sendOrQueueClientDatagram(conn, conn.packetBuf.data(),
                                    static_cast<std::size_t>(nwritten),
                                    pi.ecn);
    return true;
}

nghttp3_ssize clientReadRequestData(nghttp3_conn *conn,
                                    int64_t streamId,
                                    nghttp3_vec *vec,
                                    std::size_t veccnt,
                                    uint32_t *pflags,
                                    void *connUserData,
                                    void *streamUserData)
{
    (void)conn;
    (void)streamId;
    (void)connUserData;
    *pflags = NGHTTP3_DATA_FLAG_NONE;
    if (vec == nullptr || veccnt == 0)
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    auto *state = static_cast<Http3StreamState *>(streamUserData);
    if (state == nullptr || state->reqBody.empty() ||
        state->reqBodyOffset >= state->reqBody.size())
    {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        return 0;
    }
    const std::size_t avail = state->reqBody.size() - state->reqBodyOffset;
    const std::size_t n = (std::min)(avail, kIoChunkSize);
    vec[0].base = reinterpret_cast<uint8_t *>(
        const_cast<char *>(state->reqBody.data() + state->reqBodyOffset));
    vec[0].len = n;
    state->reqBodyOffset += n;
    if (state->reqBodyOffset >= state->reqBody.size())
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
    return 1;
}

// Builds the header block for one request and submits it on a new
// bidi stream of an already-bound connection. The request timeout
// is armed here, at submit time, never at connect time. Returns
// false when this request failed (already reported via failRequest);
// per-request failures do not poison the pooled connection.
bool submitRequestOnConn(Http3ClientConn &conn,
                         const std::shared_ptr<Http3RequestState> &requestState)
{
    if (!requestState || requestState->done)
        return false;
    disarmIdleTimer(conn);
    const HttpRequestPtr &req = requestState->req;
    if (!req)
    {
        failRequest(requestState, "missing request at submit");
        return false;
    }
    const char *methodToken = req->methodString();
    if (std::string_view(methodToken) == "UNKNOWN")
    {
        failRequest(requestState, "unknown request method");
        return false;
    }
    auto stream = std::make_shared<Http3StreamState>();
    stream->conn = &conn;
    stream->requestState = requestState;
    stream->resp = std::make_shared<HttpResponseImpl>();
    const char *bodyData = req->bodyData();
    const std::size_t bodyLen = req->bodyLength();
    if (bodyData != nullptr && bodyLen > 0)
        stream->reqBody = std::string_view(bodyData, bodyLen);

    auto &arena = stream->nvArena;
    struct FieldRef
    {
        std::size_t nameOff{0};
        std::size_t nameLen{0};
        std::size_t valueOff{0};
        std::size_t valueLen{0};
    };
    std::vector<FieldRef> fields;
    fields.reserve(req->headers().size() + 8);
    const auto appendField = [&arena, &fields](std::string_view name,
                                               std::string_view value) {
        FieldRef ref{};
        ref.nameOff = arena.size();
        arena.append(name);
        ref.nameLen = name.size();
        ref.valueOff = arena.size();
        arena.append(value);
        ref.valueLen = value.size();
        fields.push_back(ref);
    };
    appendField(":method", methodToken);
    appendField(":scheme", "https");
    {
        std::string pathValue = req->path().empty() ? "/" : req->path();
        if (!req->query().empty())
        {
            pathValue.push_back('?');
            pathValue.append(req->query());
        }
        appendField(":path", pathValue);
    }
    {
        std::string authority = req->getHeader("host");
        if (authority.empty())
        {
            authority = requestState->host;
            if (requestState->port != 443)
            {
                authority.push_back(':');
                authority.append(std::to_string(requestState->port));
            }
        }
        appendField(":authority", authority);
    }
    static constexpr std::string_view kSkip[] = {
        "host",          "connection", "keep-alive", "transfer-encoding",
        "upgrade",       "proxy-connection", "proxy-authorization", "te",
        "trailer",       "content-length",
    };
    for (const auto &kv : req->headers())
    {
        const std::string &name = kv.first;
        if (!name.empty() && name[0] == ':')
            continue;
        bool skip = false;
        for (auto s : kSkip)
        {
            if (name == s)
            {
                skip = true;
                break;
            }
        }
        if (skip)
            continue;
        if (!nghttp3_check_header_name(
                reinterpret_cast<const uint8_t *>(name.data()), name.size()) ||
            !nghttp3_check_header_value(
                reinterpret_cast<const uint8_t *>(kv.second.data()),
                kv.second.size()))
        {
            LOG_TRACE << "Http3Client skipping invalid request header "
                      << name;
            continue;
        }
        appendField(name, kv.second);
    }
    if (!req->cookies().empty())
    {
        std::string cookieValue;
        for (const auto &kv : req->cookies())
        {
            if (!cookieValue.empty())
                cookieValue.append("; ");
            cookieValue.append(kv.first);
            cookieValue.push_back('=');
            cookieValue.append(kv.second);
        }
        appendField("cookie", cookieValue);
    }
    stream->nvs.reserve(fields.size());
    for (const auto &field : fields)
    {
        nghttp3_nv nv{};
        nv.name =
            reinterpret_cast<uint8_t *>(arena.data() + field.nameOff);
        nv.value =
            reinterpret_cast<uint8_t *>(arena.data() + field.valueOff);
        nv.namelen = field.nameLen;
        nv.valuelen = field.valueLen;
        nv.flags = NGHTTP3_NV_FLAG_NONE;
        stream->nvs.push_back(nv);
    }

    int64_t streamId = -1;
    int rc = ngtcp2_conn_open_bidi_stream(conn.quicConn, &streamId, nullptr);
    if (rc != 0)
    {
        LOG_ERROR << "Http3Client open bidi stream failed: " << rc;
        failRequest(requestState, "open bidi stream failed");
        return false;
    }
    stream->streamId = streamId;
    conn.streams.emplace(streamId, stream);
    nghttp3_data_reader dr{};
    const nghttp3_data_reader *drPtr = nullptr;
    if (!stream->reqBody.empty())
    {
        dr.read_data = &clientReadRequestData;
        drPtr = &dr;
    }
    rc = nghttp3_conn_submit_request(conn.http3Conn, streamId,
                                     stream->nvs.data(), stream->nvs.size(),
                                     drPtr, stream.get());
    if (rc != 0)
    {
        LOG_ERROR << "Http3Client nghttp3_conn_submit_request failed: "
                  << rc;
        conn.streams.erase(streamId);
        failRequest(requestState, "submit request failed");
        return false;
    }
    armRequestTimeout(requestState);
    return true;
}

int clientHandshakeCompleted(ngtcp2_conn *conn, void *userData)
{
    auto *qc = static_cast<Http3ClientConn *>(userData);
    if (!qc || qc->destroyed || qc->finished || !qc->quicConn ||
        !qc->http3Conn || qc->http3Bound)
    {
        return 0;
    }
    qc->handshakeDone = true;
    int64_t controlId = 0;
    int64_t qencId = 0;
    int64_t qdecId = 0;
    int rc = ngtcp2_conn_open_uni_stream(qc->quicConn, &controlId, nullptr);
    if (rc != 0)
    {
        LOG_ERROR << "Http3Client open control stream failed: " << rc;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    rc = nghttp3_conn_bind_control_stream(qc->http3Conn, controlId);
    if (rc != 0)
    {
        LOG_ERROR << "Http3Client bind control stream failed: " << rc;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    rc = ngtcp2_conn_open_uni_stream(qc->quicConn, &qencId, nullptr);
    if (rc != 0)
    {
        LOG_ERROR << "Http3Client open QPACK encoder stream failed: " << rc;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    rc = ngtcp2_conn_open_uni_stream(qc->quicConn, &qdecId, nullptr);
    if (rc != 0)
    {
        LOG_ERROR << "Http3Client open QPACK decoder stream failed: " << rc;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    rc = nghttp3_conn_bind_qpack_streams(qc->http3Conn, qencId, qdecId);
    if (rc != 0)
    {
        LOG_ERROR << "Http3Client bind QPACK streams failed: " << rc;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    qc->http3Bound = true;

    // Submit every queued request now that the connection is bound.
    // Forced: this runs inside the handshake callback, the same
    // context the previous single-request submission ran in.
    drainPendingRequests(*qc, true);
    requestClientFlush(*qc);
    return 0;
}

int clientRecvStreamData(ngtcp2_conn *conn,
                         uint32_t flags,
                         int64_t streamId,
                         uint64_t offset,
                         const uint8_t *data,
                         std::size_t datalen,
                         void *userData,
                         void *streamUserData)
{
    (void)offset;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(userData);
    if (!qc || qc->destroyed || qc->finished || !qc->http3Conn)
        return NGTCP2_ERR_CALLBACK_FAILURE;
    if ((flags & NGTCP2_STREAM_DATA_FLAG_EARLY) != 0)
    {
        nghttp3_conn_shutdown_stream_read(qc->http3Conn, streamId);
        return 0;
    }
    const int fin = (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0 ? 1 : 0;
    const nghttp3_ssize nread =
        nghttp3_conn_read_stream(qc->http3Conn, streamId, data, datalen, fin);
    if (nread < 0)
    {
        LOG_TRACE << "Http3Client nghttp3_conn_read_stream failed on stream "
                  << streamId << ": " << nread;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    if (nread > 0)
    {
        ngtcp2_conn_extend_max_stream_offset(
            conn, streamId, static_cast<uint64_t>(nread));
        ngtcp2_conn_extend_max_offset(conn, static_cast<uint64_t>(nread));
    }
    return 0;
}

int clientAckedStreamDataOffset(ngtcp2_conn *conn,
                                int64_t streamId,
                                uint64_t offset,
                                uint64_t datalen,
                                void *userData,
                                void *streamUserData)
{
    (void)conn;
    (void)offset;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(userData);
    if (!qc || qc->destroyed || qc->finished || !qc->http3Conn)
        return 0;
    const int rc =
        nghttp3_conn_add_ack_offset(qc->http3Conn, streamId, datalen);
    if (rc != 0 && rc != NGHTTP3_ERR_STREAM_NOT_FOUND)
    {
        LOG_TRACE << "Http3Client nghttp3_conn_add_ack_offset failed on "
                     "stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

int clientQuicStreamClose(ngtcp2_conn *conn,
                          uint32_t flags,
                          int64_t streamId,
                          uint64_t appErrorCode,
                          void *userData,
                          void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(userData);
    if (!qc || qc->destroyed || qc->finished || !qc->http3Conn)
        return 0;
    const uint64_t code =
        (flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET) != 0
            ? appErrorCode
            : 0;
    const int rc = nghttp3_conn_close_stream(qc->http3Conn, streamId, code);
    if (rc != 0 && rc != NGHTTP3_ERR_STREAM_NOT_FOUND &&
        rc != NGHTTP3_ERR_H3_CLOSED_CRITICAL_STREAM)
    {
        LOG_TRACE << "Http3Client nghttp3_conn_close_stream failed on stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

int clientQuicStreamReset(ngtcp2_conn *conn,
                          int64_t streamId,
                          uint64_t finalSize,
                          uint64_t appErrorCode,
                          void *userData,
                          void *streamUserData)
{
    (void)conn;
    (void)finalSize;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(userData);
    if (!qc || qc->destroyed || qc->finished || !qc->http3Conn)
        return 0;
    const int rc =
        nghttp3_conn_close_stream(qc->http3Conn, streamId, appErrorCode);
    if (rc != 0 && rc != NGHTTP3_ERR_STREAM_NOT_FOUND &&
        rc != NGHTTP3_ERR_H3_CLOSED_CRITICAL_STREAM)
    {
        LOG_TRACE << "Http3Client nghttp3_conn_close_stream(reset) failed "
                     "on stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

void clientRand(uint8_t *dest, std::size_t destlen,
                const ngtcp2_rand_ctx *randCtx)
{
    (void)randCtx;
    if (!fillRandom(dest, destlen))
    {
        static thread_local uint64_t state = 0;
        if (state == 0)
            state = nowNs() ^ 0x9e3779b97f4a7c15ull;
        for (std::size_t i = 0; i < destlen; ++i)
        {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            dest[i] = static_cast<uint8_t>(state >> 56);
        }
    }
}

int clientGetNewConnectionId(ngtcp2_conn *conn,
                             ngtcp2_cid *cid,
                             uint8_t *token,
                             std::size_t cidlen,
                             void *userData)
{
    (void)conn;
    (void)userData;
    if (cid == nullptr || token == nullptr || cidlen == 0 ||
        cidlen > NGTCP2_MAX_CIDLEN)
    {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    if (!fillRandom(cid->data, cidlen) ||
        !fillRandom(token, NGTCP2_STATELESS_RESET_TOKENLEN))
    {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    cid->datalen = cidlen;
    return 0;
}

int clientRemoveConnectionId(ngtcp2_conn *conn,
                             const ngtcp2_cid *cid,
                             void *userData)
{
    (void)conn;
    (void)cid;
    (void)userData;
    return 0;
}

int clientPathValidation(ngtcp2_conn *conn,
                         uint32_t flags,
                         const ngtcp2_path *path,
                         ngtcp2_path_validation_result res,
                         void *userData)
{
    (void)conn;
    (void)flags;
    (void)path;
    (void)userData;
    LOG_TRACE << "Http3Client path validation result "
              << static_cast<int>(res);
    return 0;
}

int clientExtendMaxStreamData(ngtcp2_conn *conn,
                              int64_t streamId,
                              uint64_t maxData,
                              void *userData,
                              void *streamUserData)
{
    (void)conn;
    (void)maxData;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(userData);
    if (!qc || qc->destroyed || qc->finished || !qc->http3Conn)
        return 0;
    const int rc = nghttp3_conn_unblock_stream(qc->http3Conn, streamId);
    if (rc != 0 && rc != NGHTTP3_ERR_STREAM_NOT_FOUND)
    {
        LOG_TRACE << "Http3Client nghttp3_conn_unblock_stream failed on "
                     "stream "
                  << streamId << ": " << rc;
    }
    requestClientFlush(*qc);
    return 0;
}

int clientExtendMaxStreams(ngtcp2_conn *conn, uint64_t maxStreams,
                           void *userData)
{
    (void)conn;
    (void)maxStreams;
    (void)userData;
    return 0;
}

int clientStreamStopSending(ngtcp2_conn *conn,
                            int64_t streamId,
                            uint64_t appErrorCode,
                            void *userData,
                            void *streamUserData)
{
    (void)conn;
    (void)streamId;
    (void)appErrorCode;
    (void)streamUserData;
    (void)userData;
    return 0;
}

int clientRecvStatelessReset(ngtcp2_conn *conn,
                             const ngtcp2_pkt_stateless_reset *sr,
                             void *userData)
{
    (void)conn;
    (void)sr;
    (void)userData;
    return NGTCP2_ERR_CALLBACK_FAILURE;
}

ngtcp2_conn *getClientConnFromCryptoRef(ngtcp2_crypto_conn_ref *ref)
{
    if (ref == nullptr || ref->user_data == nullptr)
        return nullptr;
    auto *qc = static_cast<Http3ClientConn *>(ref->user_data);
    return qc ? qc->quicConn : nullptr;
}

int verifyClientCert(gnutls_session_t session)
{
    void *ptr = gnutls_session_get_ptr(session);
    auto *ref = static_cast<ngtcp2_crypto_conn_ref *>(ptr);
    auto *qc = ref ? static_cast<Http3ClientConn *>(ref->user_data) : nullptr;
    if (qc == nullptr)
        return GNUTLS_CERT_INVALID;
    if (!qc->tlsPolicy || !qc->tlsPolicy->getValidate())
        return 0;
    unsigned int status = 0;
    const int rc = gnutls_certificate_verify_peers3(
        session, qc->hostForVerify.c_str(), &status);
    if (rc < 0 || status != 0)
    {
        LOG_ERROR << "Http3Client certificate verification failed for "
                  << qc->hostForVerify << " (status " << status << ')';
        return GNUTLS_CERT_INVALID;
    }
    return 0;
}

int clientAckedStreamData(nghttp3_conn *conn,
                          int64_t streamId,
                          uint64_t datalen,
                          void *connUserData,
                          void *streamUserData)
{
    (void)conn;
    (void)streamId;
    (void)datalen;
    (void)connUserData;
    (void)streamUserData;
    return 0;
}

int clientStreamClose(nghttp3_conn *conn,
                      int64_t streamId,
                      uint64_t appErrorCode,
                      void *connUserData,
                      void *streamUserData)
{
    (void)conn;
    (void)appErrorCode;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc)
        return 0;
    auto state = findStream(qc, streamId);
    qc->streams.erase(streamId);
    if (state && !state->completed && state->requestState &&
        !state->requestState->done)
    {
        failRequest(state->requestState,
                    "stream closed before response completed");
    }
    if (!qc->destroyed && !qc->finished)
    {
        // A stream slot freed up. Defer the actual submit to the
        // flush tail / completion path instead of submitting from
        // inside nghttp3 stream processing.
        qc->drainDeferred = true;
        if (auto self = qc->weak_from_this().lock())
            maybeReturnToIdle(self);
    }
    return 0;
}

int clientRecvData(nghttp3_conn *conn,
                   int64_t streamId,
                   const uint8_t *data,
                   std::size_t datalen,
                   void *connUserData,
                   void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc || qc->destroyed || qc->finished || !qc->quicConn)
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    if (datalen > 0)
    {
        ngtcp2_conn_extend_max_stream_offset(qc->quicConn, streamId, datalen);
        ngtcp2_conn_extend_max_offset(qc->quicConn, datalen);
    }
    auto state = findStream(qc, streamId);
    if (!state || state->completed || !state->resp || !state->requestState)
        return 0;
    if (state->requestState->req &&
        state->requestState->req->method() == Head)
    {
        return 0;
    }
    const std::size_t cap = responseBodyCap(qc->core.get());
    if (cap != 0 &&
        (state->bodyBytes > cap || datalen > cap - state->bodyBytes))
    {
        state->completed = true;
        failRequest(state->requestState, "response body too large");
        return 0;
    }
    state->bodyBytes += datalen;
    if (datalen > 0)
        state->bodyAccum.append(reinterpret_cast<const char *>(data), datalen);
    return 0;
}

int clientDeferredConsume(nghttp3_conn *conn,
                          int64_t streamId,
                          std::size_t consumed,
                          void *connUserData,
                          void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc || qc->destroyed || qc->finished || !qc->quicConn)
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    if (consumed > 0)
    {
        ngtcp2_conn_extend_max_stream_offset(qc->quicConn, streamId, consumed);
        ngtcp2_conn_extend_max_offset(qc->quicConn, consumed);
    }
    return 0;
}

int clientBeginHeaders(nghttp3_conn *conn,
                       int64_t streamId,
                       void *connUserData,
                       void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc || qc->destroyed || qc->finished)
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    if (findStream(qc, streamId))
        return 0;
    auto state = std::make_shared<Http3StreamState>();
    state->streamId = streamId;
    state->conn = qc;
    qc->streams.emplace(streamId, state);
    const int rc =
        nghttp3_conn_set_stream_user_data(conn, streamId, state.get());
    if (rc != 0)
    {
        qc->streams.erase(streamId);
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    return 0;
}

int clientRecvHeaderImpl(Http3ClientConn *qc,
                         int64_t streamId,
                         nghttp3_rcbuf *name,
                         nghttp3_rcbuf *value,
                         bool isTrailer)
{
    auto state = findStream(qc, streamId);
    if (!state || state->completed)
        return 0;
    auto &framework = HttpAppFrameworkImpl::instance();
    std::size_t maxCount = framework.getClientMaxHeaderCount();
    if (maxCount == 0)
        maxCount = 100;
    std::size_t maxBytes = framework.getClientMaxHeaderSectionSize();
    if (maxBytes == 0)
        maxBytes = 64 * 1024;
    ++state->headerCount;
    const nghttp3_vec nameVec = nghttp3_rcbuf_get_buf(name);
    const nghttp3_vec valueVec = nghttp3_rcbuf_get_buf(value);
    if (nameVec.base == nullptr || valueVec.base == nullptr)
    {
        state->completed = true;
        failRequest(state->requestState, "malformed response header");
        return 0;
    }
    state->headerBytes += nameVec.len + valueVec.len + 4;
    if (state->headerCount > maxCount || state->headerBytes > maxBytes)
    {
        state->completed = true;
        failRequest(state->requestState, "response header section too large");
        return 0;
    }
    if (isTrailer)
        return 0;
    const std::string_view nameSv(
        reinterpret_cast<const char *>(nameVec.base), nameVec.len);
    const std::string_view valueSv(
        reinterpret_cast<const char *>(valueVec.base), valueVec.len);
    bool badValue = false;
    for (const unsigned char c : valueSv)
    {
        if ((c < 0x20 && c != '\t') || c == 0x7F)
        {
            badValue = true;
            break;
        }
    }
    if (badValue || hasControlChar(nameSv))
    {
        state->completed = true;
        failRequest(state->requestState, "control character in header");
        return 0;
    }
    if (!state->resp)
        return 0;
    if (!nameSv.empty() && nameSv[0] == ':')
    {
        if (nameSv == ":status")
        {
            if (valueSv.size() != 3 ||
                !std::all_of(valueSv.begin(),
                             valueSv.end(),
                             [](char c) { return c >= '0' && c <= '9'; }))
            {
                state->completed = true;
                failRequest(state->requestState, "invalid :status value");
                return 0;
            }
            const int code = (valueSv[0] - '0') * 100 +
                             (valueSv[1] - '0') * 10 + (valueSv[2] - '0');
            state->resp->setStatusCode(static_cast<HttpStatusCode>(code));
            state->statusSeen = true;
        }
        return 0;
    }
    if (nameSv == "connection" || nameSv == "keep-alive" ||
        nameSv == "transfer-encoding" || nameSv == "upgrade" ||
        nameSv == "proxy-connection" || nameSv == "te")
    {
        return 0;
    }
    auto &line = state->headerScratch;
    line.clear();
    line.reserve(nameSv.size() + 2 + valueSv.size());
    line.append(nameSv.data(), nameSv.size());
    line.append(": ");
    line.append(valueSv.data(), valueSv.size());
    if (!state->resp->addHeader(std::string_view(line)))
    {
        state->completed = true;
        failRequest(state->requestState, "invalid response header");
    }
    return 0;
}

int clientRecvHeader(nghttp3_conn *conn,
                     int64_t streamId,
                     int32_t token,
                     nghttp3_rcbuf *name,
                     nghttp3_rcbuf *value,
                     uint8_t flags,
                     void *connUserData,
                     void *streamUserData)
{
    (void)conn;
    (void)token;
    (void)flags;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc || qc->destroyed || qc->finished)
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    return clientRecvHeaderImpl(qc, streamId, name, value, false);
}

int clientEndHeaders(nghttp3_conn *conn,
                     int64_t streamId,
                     int fin,
                     void *connUserData,
                     void *streamUserData)
{
    (void)conn;
    (void)fin;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc || qc->destroyed || qc->finished)
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    if (auto state = findStream(qc, streamId))
        state->headersDone = true;
    return 0;
}

int clientBeginTrailers(nghttp3_conn *conn,
                        int64_t streamId,
                        void *connUserData,
                        void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc)
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    if (auto state = findStream(qc, streamId))
        state->trailers = true;
    return 0;
}

int clientRecvTrailer(nghttp3_conn *conn,
                      int64_t streamId,
                      int32_t token,
                      nghttp3_rcbuf *name,
                      nghttp3_rcbuf *value,
                      uint8_t flags,
                      void *connUserData,
                      void *streamUserData)
{
    (void)conn;
    (void)token;
    (void)flags;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc || qc->destroyed || qc->finished)
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    return clientRecvHeaderImpl(qc, streamId, name, value, true);
}

int clientEndTrailers(nghttp3_conn *conn,
                      int64_t streamId,
                      int fin,
                      void *connUserData,
                      void *streamUserData)
{
    (void)conn;
    (void)fin;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc || qc->destroyed || qc->finished)
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    return 0;
}

int clientStopSending(nghttp3_conn *conn,
                      int64_t streamId,
                      uint64_t appErrorCode,
                      void *connUserData,
                      void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc || qc->destroyed || qc->finished || !qc->quicConn)
        return 0;
    const int rc =
        ngtcp2_conn_shutdown_stream(qc->quicConn, streamId, appErrorCode);
    if (rc != 0)
    {
        LOG_TRACE << "Http3Client ngtcp2_conn_shutdown_stream failed on "
                     "stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

int clientEndStream(nghttp3_conn *conn,
                    int64_t streamId,
                    void *connUserData,
                    void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc || qc->destroyed || qc->finished)
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    auto state = findStream(qc, streamId);
    if (!state || state->completed)
        return 0;
    state->completed = true;
    if (!state->resp || !state->requestState || !state->headersDone ||
        !state->statusSeen)
    {
        failRequest(state ? state->requestState : nullptr,
                    "response ended before headers completed");
        return 0;
    }
    const auto &contentLength =
        state->resp->getHeaderBy("content-length");
    if (!contentLength.empty())
    {
        std::size_t declared = 0;
        if (!parseContentLength(contentLength, declared) ||
            declared != state->bodyBytes)
        {
            failRequest(state->requestState, "content-length mismatch");
            return 0;
        }
    }
    state->resp->setBody(std::move(state->bodyAccum));
    HttpResponsePtr resp = state->resp;
    completeRequest(state->requestState, resp);
    return 0;
}

int clientResetStream(nghttp3_conn *conn,
                      int64_t streamId,
                      uint64_t appErrorCode,
                      void *connUserData,
                      void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc || qc->destroyed || qc->finished || !qc->quicConn)
        return 0;
    const int rc = ngtcp2_conn_shutdown_stream_write(qc->quicConn, streamId,
                                                     appErrorCode);
    if (rc != 0 && rc != NGTCP2_ERR_STREAM_NOT_FOUND &&
        rc != NGTCP2_ERR_INVALID_ARGUMENT)
    {
        LOG_TRACE << "Http3Client ngtcp2_conn_shutdown_stream_write failed "
                     "on stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

int clientShutdown(nghttp3_conn *conn, int64_t id, void *connUserData)
{
    (void)conn;
    auto *qc = static_cast<Http3ClientConn *>(connUserData);
    if (!qc)
        return 0;
    qc->peerGoaway = true;
    qc->peerGoawayId = id;
    LOG_TRACE << "Http3Client peer GOAWAY id=" << id;
    if (qc->destroyed || qc->finished)
        return 0;
    auto self = qc->weak_from_this().lock();
    if (self && self->core && !self->poolKey.empty())
    {
        auto it = self->core->reusableConns.find(self->poolKey);
        if (it != self->core->reusableConns.end() && it->second == self)
            self->core->reusableConns.erase(it);
    }
    // Queued (never submitted) requests can never be served now.
    failPendingRequests(*qc, "peer GOAWAY");
    if (id != NGHTTP3_SHUTDOWN_NOTICE_PUSH_ID)
    {
        // Streams above the last processed id are refused by the
        // peer; streams at or below it may still complete.
        std::vector<std::shared_ptr<Http3RequestState>> refused;
        for (auto &kv : qc->streams)
        {
            if (kv.first > id && kv.second && kv.second->requestState &&
                !kv.second->requestState->done)
                refused.push_back(kv.second->requestState);
        }
        for (auto &state : refused)
        {
            state->conn.reset();
            failRequest(state, "peer GOAWAY");
        }
    }
    if (self && qc->streams.empty() && qc->pendingRequests.empty())
        destroyClientConnection(self);
    return 0;
}

void onClientUdpWritable(const std::weak_ptr<Http3ClientConn> &weakConn)
{
    if (auto conn = weakConn.lock())
    {
        if (!conn->destroyed && !conn->finished)
            sendPendingClientDatagrams(*conn);
    }
}

void handleClientDatagram(const std::shared_ptr<Http3ClientConn> &conn,
                          const unsigned char *data,
                          std::size_t datalen,
                          uint32_t ecn)
{
    if (conn->destroyed || conn->finished || conn->quicConn == nullptr)
        return;
    ngtcp2_path_storage ps{};
    ngtcp2_path_storage_init(
        &ps,
        reinterpret_cast<const struct sockaddr *>(conn->localRaw),
        static_cast<ngtcp2_socklen>(conn->localRawLen),
        reinterpret_cast<const struct sockaddr *>(conn->peerRaw),
        static_cast<ngtcp2_socklen>(conn->peerRawLen), nullptr);
    ngtcp2_pkt_info pi{};
    pi.ecn = ecn & NGTCP2_ECN_MASK;
    conn->inRead = true;
    const int readRc = ngtcp2_conn_read_pkt(conn->quicConn, &ps.path, &pi,
                                            data, datalen, nowNs());
    conn->inRead = false;
    if (readRc == 0)
    {
        requestClientFlush(*conn);
        return;
    }
    if (readRc == NGTCP2_ERR_DRAINING || readRc == NGTCP2_ERR_CLOSING)
    {
        scheduleClientExpiry(*conn);
        return;
    }
    if (readRc == NGTCP2_ERR_DROP_CONN || readRc == NGTCP2_ERR_RETRY)
    {
        failAllRequests(*conn, "connection dropped");
        destroyClientConnection(conn);
        return;
    }
    LOG_TRACE << "Http3Client ngtcp2_conn_read_pkt failed: " << readRc;
    (void)writeClientConnectionClose(*conn, readRc);
    failAllRequests(*conn, "packet processing failed");
    destroyClientConnection(conn);
}

void onClientUdpReadable(const std::weak_ptr<Http3ClientConn> &weakConn)
{
#if defined(__linux__)
    auto conn = weakConn.lock();
    if (!conn || conn->destroyed || conn->finished || conn->fd < 0)
        return;
    for (;;)
    {
        struct iovec iov{};
        iov.iov_base = conn->recvBuf.data();
        iov.iov_len = conn->recvBuf.size();
        alignas(cmsghdr) unsigned char ctrlBuf[512]{};
        struct msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = ctrlBuf;
        msg.msg_controllen = sizeof(ctrlBuf);
        const ssize_t n = ::recvmsg(conn->fd, &msg, 0);
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            LOG_ERROR << "Http3Client recvmsg failed: "
                      << std::strerror(errno);
            break;
        }
        if (n == 0)
            continue;
        if (msg.msg_flags & MSG_TRUNC)
        {
            LOG_TRACE << "Http3Client dropping truncated datagram";
            continue;
        }
        uint32_t ecn = NGTCP2_ECN_NOT_ECT;
        for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
             cmsg = CMSG_NXTHDR(&msg, cmsg))
        {
            if (cmsg->cmsg_level == IPPROTO_IP &&
                cmsg->cmsg_type == IP_TOS &&
                cmsg->cmsg_len >= CMSG_LEN(sizeof(unsigned char)))
            {
                ecn = *reinterpret_cast<unsigned char *>(CMSG_DATA(cmsg));
            }
            else if (cmsg->cmsg_level == IPPROTO_IPV6 &&
                     cmsg->cmsg_type == IPV6_TCLASS &&
                     cmsg->cmsg_len >= CMSG_LEN(sizeof(int)))
            {
                int v = 0;
                std::memcpy(&v, CMSG_DATA(cmsg), sizeof(int));
                ecn = static_cast<uint32_t>(v);
            }
        }
        handleClientDatagram(conn, conn->recvBuf.data(),
                             static_cast<std::size_t>(n), ecn);
        if (conn->destroyed || conn->finished)
        {
            break;
        }
    }
#else
    (void)weakConn;
#endif
}

void armRequestTimeout(const std::shared_ptr<Http3RequestState> &state)
{
    if (!state || !state->core || !state->core->loop || state->done)
        return;
    const double timeout =
        state->timeoutSec > 0.0 ? state->timeoutSec : kDefaultTimeoutSec;
    const uint64_t generation = ++state->generation;
    state->timeoutTimer = state->core->loop->runAfter(
        timeout, [state, generation]() {
            if (state->done || state->generation != generation)
                return;
            state->timerArmed = false;
            state->timeoutTimer = ultrantor::InvalidTimerId;
            failRequest(state, "request timeout");
        });
    state->timerArmed = true;
}

void startClientConnection(const std::shared_ptr<Http3RequestState> &state,
                           const ultrantor::InetAddress &addr,
                           const std::string &poolKey)
{
#if !defined(__linux__)
    (void)state;
    (void)addr;
    failRequest(state, "HTTP/3 client requires Linux");
    return;
#else
    auto core = state->core;
    if (!core || core->destroyed || !core->loop)
    {
        failRequest(state, "client is shutting down");
        return;
    }
    const int family = addr.isIpV6() ? AF_INET6 : AF_INET;
    const int fd = ::socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                            IPPROTO_UDP);
    if (fd < 0)
    {
        LOG_ERROR << "Http3Client socket(UDP) failed: "
                  << std::strerror(errno);
        failRequest(state, "UDP socket creation failed");
        return;
    }
    const socklen_t anyLen = family == AF_INET6
                                 ? static_cast<socklen_t>(sizeof(sockaddr_in6))
                                 : static_cast<socklen_t>(sizeof(sockaddr_in));
    {
        sockaddr_storage any{};
        any.ss_family = static_cast<sa_family_t>(family);
        if (::bind(fd, reinterpret_cast<struct sockaddr *>(&any), anyLen) < 0)
        {
            LOG_ERROR << "Http3Client bind(UDP) failed: "
                      << std::strerror(errno);
            ::close(fd);
            failRequest(state, "UDP bind failed");
            return;
        }
    }
    auto conn = std::make_shared<Http3ClientConn>();
    conn->core = core;
    conn->loop = core->loop;
    conn->fd = fd;
    conn->connId = core->nextConnId++;
    conn->peerAddr = addr;
    conn->poolKey = poolKey;
    conn->pendingRequests.push_back(state);
    state->conn = conn;
    core->conns.emplace(conn->connId, conn);
    core->reusableConns[poolKey] = conn;
    {
        sockaddr_storage local{};
        socklen_t localLen = sizeof(local);
        if (::getsockname(fd, reinterpret_cast<struct sockaddr *>(&local),
                          &localLen) < 0 ||
            localLen == 0 || localLen > sizeof(conn->localRaw))
        {
            failPendingRequests(*conn, "UDP local address lookup failed");
            return;
        }
        std::memcpy(conn->localRaw, &local, localLen);
        conn->localRawLen = static_cast<unsigned int>(localLen);
    }
    {
        const socklen_t peerLen = family == AF_INET6
                                      ? static_cast<socklen_t>(
                                            sizeof(sockaddr_in6))
                                      : static_cast<socklen_t>(
                                            sizeof(sockaddr_in));
        std::memcpy(conn->peerRaw, addr.getSockAddr(), peerLen);
        conn->peerRawLen = static_cast<unsigned int>(peerLen);
    }
    conn->channel = std::make_unique<ultrantor::Channel>(core->loop, fd);
    std::weak_ptr<Http3ClientConn> weakSelf = conn;
    conn->channel->setReadCallback(
        [weakSelf]() { onClientUdpReadable(weakSelf); });
    conn->channel->setWriteCallback(
        [weakSelf]() { onClientUdpWritable(weakSelf); });
    conn->channel->enableReading();

    ultrantor::TLSPolicyPtr policy = core->tlsPolicy;
    if (!policy)
        policy = ultrantor::TLSPolicy::defaultClientPolicy(state->host);
    conn->tlsPolicy = policy;
    conn->hostForVerify =
        policy->getHostname().empty() ? state->host : policy->getHostname();
    conn->cryptoRef.get_conn = &getClientConnFromCryptoRef;
    conn->cryptoRef.user_data = conn.get();

    static std::once_flag gnutlsOnce;
    std::call_once(gnutlsOnce, []() {
        const int rc = gnutls_global_init();
        if (rc < 0)
            LOG_ERROR << "Http3Client gnutls_global_init failed: " << rc;
    });
    gnutls_certificate_credentials_t cred = nullptr;
    int rc = gnutls_certificate_allocate_credentials(&cred);
    if (rc == 0 && policy->getUseSystemCertStore())
    {
        const int trustRc = gnutls_certificate_set_x509_system_trust(cred);
        if (trustRc < 0)
        {
            LOG_ERROR << "Http3Client loading system trust store failed: "
                      << trustRc;
            rc = trustRc;
        }
    }
    if (rc == 0 && !policy->getCaPath().empty())
    {
        rc = gnutls_certificate_set_x509_trust_file(
            cred, policy->getCaPath().c_str(), GNUTLS_X509_FMT_PEM);
    }
    if (rc == 0 && !policy->getCertPath().empty() &&
        !policy->getKeyPath().empty())
    {
        rc = gnutls_certificate_set_x509_key_file(
            cred, policy->getCertPath().c_str(),
            policy->getKeyPath().c_str(), GNUTLS_X509_FMT_PEM);
    }
    if (rc == 0)
    {
        gnutls_certificate_set_verify_function(cred, &verifyClientCert);
        conn->tlsCred = cred;
    }
    else
    {
        LOG_ERROR << "Http3Client TLS credentials setup failed: " << rc;
        if (cred != nullptr)
            gnutls_certificate_free_credentials(cred);
        failPendingRequests(*conn, "TLS credentials setup failed");
        return;
    }

    gnutls_session_t tls = nullptr;
    rc = gnutls_init(&tls, GNUTLS_CLIENT);
    if (rc < 0 || tls == nullptr)
    {
        LOG_ERROR << "Http3Client gnutls_init failed: " << rc;
        failPendingRequests(*conn, "TLS session init failed");
        return;
    }
    conn->tlsSession = tls;
    gnutls_session_set_ptr(tls, &conn->cryptoRef);
    rc = gnutls_priority_set_direct(
        tls,
        "NORMAL:-VERS-ALL:+VERS-TLS1.3:-ARCFOUR-128:-CBC:-MAC-ALL:"
        "+AEAD:-SIGN-ALL:+SIGN-RSA-PSS-SHA256:+SIGN-RSA-PSS-SHA384:"
        "+SIGN-RSA-PSS-SHA512:+SIGN-ECDSA-SHA256:+SIGN-ECDSA-SHA384:"
        "+SIGN-ECDSA-SHA512:+SIGN-RSA-SHA256:+SIGN-RSA-SHA384:"
        "+SIGN-RSA-SHA512:+SIGN-Ed25519:+SIGN-Ed448:+ECDHE-RSA:"
        "+ECDHE-ECDSA:+DHE-RSA:-DHE-DSS:+CURVE-ALL:+GROUP-ALL",
        nullptr);
    if (rc < 0)
        rc = gnutls_set_default_priority(tls);
    if (rc < 0)
    {
        LOG_ERROR << "Http3Client setting TLS priority failed: " << rc;
        failPendingRequests(*conn, "TLS priority setup failed");
        return;
    }
    {
        gnutls_datum_t alpn{};
        alpn.data = reinterpret_cast<unsigned char *>(
            const_cast<char *>(NGHTTP3_ALPN_H3));
        alpn.size = 3;
        rc = gnutls_alpn_set_protocols(tls, &alpn, 1, GNUTLS_ALPN_MANDATORY);
        if (rc < 0)
        {
            LOG_ERROR << "Http3Client setting ALPN failed: " << rc;
            failPendingRequests(*conn, "TLS ALPN setup failed");
            return;
        }
    }
    rc = gnutls_server_name_set(tls, GNUTLS_NAME_DNS,
                                conn->hostForVerify.c_str(),
                                conn->hostForVerify.size());
    if (rc < 0)
    {
        LOG_ERROR << "Http3Client setting SNI failed: " << rc;
        failPendingRequests(*conn, "TLS SNI setup failed");
        return;
    }
    rc = gnutls_credentials_set(tls, GNUTLS_CRD_CERTIFICATE, cred);
    if (rc < 0)
    {
        LOG_ERROR << "Http3Client setting credentials failed: " << rc;
        failPendingRequests(*conn, "TLS credentials attach failed");
        return;
    }
    rc = ngtcp2_crypto_gnutls_configure_client_session(tls);
    if (rc != 0)
    {
        LOG_ERROR << "Http3Client configuring GnuTLS QUIC session failed: "
                  << rc;
        failPendingRequests(*conn, "TLS QUIC session setup failed");
        return;
    }

    ngtcp2_path_storage_init(
        &conn->pathStorage,
        reinterpret_cast<const struct sockaddr *>(conn->localRaw),
        static_cast<ngtcp2_socklen>(conn->localRawLen),
        reinterpret_cast<const struct sockaddr *>(conn->peerRaw),
        static_cast<ngtcp2_socklen>(conn->peerRawLen), nullptr);

    ngtcp2_callbacks callbacks{};
    callbacks.client_initial = &ngtcp2_crypto_client_initial_cb;
    callbacks.recv_client_initial = nullptr;
    callbacks.recv_crypto_data = &ngtcp2_crypto_recv_crypto_data_cb;
    callbacks.handshake_completed = &clientHandshakeCompleted;
    callbacks.recv_version_negotiation = nullptr;
    callbacks.encrypt = &ngtcp2_crypto_encrypt_cb;
    callbacks.decrypt = &ngtcp2_crypto_decrypt_cb;
    callbacks.hp_mask = &ngtcp2_crypto_hp_mask_cb;
    callbacks.recv_stream_data = &clientRecvStreamData;
    callbacks.acked_stream_data_offset = &clientAckedStreamDataOffset;
    callbacks.stream_open = nullptr;
    callbacks.stream_close = &clientQuicStreamClose;
    callbacks.recv_stateless_reset = &clientRecvStatelessReset;
    callbacks.recv_retry = nullptr;
    callbacks.extend_max_local_streams_bidi = nullptr;
    callbacks.extend_max_local_streams_uni = nullptr;
    callbacks.rand = &clientRand;
    callbacks.get_new_connection_id = &clientGetNewConnectionId;
    callbacks.remove_connection_id = &clientRemoveConnectionId;
    callbacks.update_key = &ngtcp2_crypto_update_key_cb;
    callbacks.path_validation = &clientPathValidation;
    callbacks.select_preferred_addr = nullptr;
    callbacks.stream_reset = &clientQuicStreamReset;
    callbacks.extend_max_remote_streams_bidi = &clientExtendMaxStreams;
    callbacks.extend_max_remote_streams_uni = &clientExtendMaxStreams;
    callbacks.extend_max_stream_data = &clientExtendMaxStreamData;
    callbacks.dcid_status = nullptr;
    callbacks.handshake_confirmed = nullptr;
    callbacks.recv_new_token = nullptr;
    callbacks.delete_crypto_aead_ctx = &ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    callbacks.delete_crypto_cipher_ctx =
        &ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    callbacks.recv_datagram = nullptr;
    callbacks.ack_datagram = nullptr;
    callbacks.lost_datagram = nullptr;
    callbacks.get_path_challenge_data =
        &ngtcp2_crypto_get_path_challenge_data_cb;
    callbacks.stream_stop_sending = &clientStreamStopSending;
    callbacks.version_negotiation = &ngtcp2_crypto_version_negotiation_cb;
    callbacks.recv_rx_key = nullptr;
    callbacks.recv_tx_key = nullptr;
    callbacks.early_data_rejected = nullptr;

    ngtcp2_settings settings{};
    ngtcp2_settings_default(&settings);
    settings.initial_ts = nowNs();
    settings.max_tx_udp_payload_size = kMaxTxUdpPayloadSize;
    settings.handshake_timeout = NGTCP2_DEFAULT_HANDSHAKE_TIMEOUT;
    settings.no_pmtud = 0;

    ngtcp2_transport_params params{};
    ngtcp2_transport_params_default(&params);
    params.initial_max_stream_data_bidi_local = kInitialMaxStreamData;
    params.initial_max_stream_data_bidi_remote = kInitialMaxStreamData;
    params.initial_max_stream_data_uni = kInitialMaxStreamData;
    params.initial_max_data = kInitialMaxData;
    params.initial_max_streams_bidi = 16;
    params.initial_max_streams_uni = 4;
    {
        const double timeout = state->timeoutSec > 0.0 ? state->timeoutSec
                                                       : kDefaultTimeoutSec;
        const uint64_t seconds =
            static_cast<uint64_t>(std::ceil(timeout));
        params.max_idle_timeout =
            static_cast<ngtcp2_duration>(seconds) *
            static_cast<ngtcp2_duration>(NGTCP2_SECONDS);
    }
    params.max_datagram_frame_size = 0;
    params.disable_active_migration = 1;
    params.active_connection_id_limit = 4;

    ngtcp2_cid dcid{};
    ngtcp2_cid scid{};
    if (!fillRandom(dcid.data, kDcidLen) || !fillRandom(scid.data, kScidLen))
    {
        failPendingRequests(*conn,
                            "entropy failure generating connection ids");
        return;
    }
    dcid.datalen = kDcidLen;
    scid.datalen = kScidLen;
    rc = ngtcp2_conn_client_new(&conn->quicConn, &dcid, &scid,
                                &conn->pathStorage.path,
                                NGTCP2_PROTO_VER_V1, &callbacks, &settings,
                                &params, nullptr, conn.get());
    if (rc != 0 || conn->quicConn == nullptr)
    {
        LOG_ERROR << "Http3Client ngtcp2_conn_client_new failed: " << rc;
        conn->quicConn = nullptr;
        failPendingRequests(*conn, "QUIC connection creation failed");
        return;
    }
    ngtcp2_conn_set_tls_native_handle(conn->quicConn, tls);

    nghttp3_callbacks h3callbacks{};
    h3callbacks.acked_stream_data = &clientAckedStreamData;
    h3callbacks.stream_close = &clientStreamClose;
    h3callbacks.recv_data = &clientRecvData;
    h3callbacks.deferred_consume = &clientDeferredConsume;
    h3callbacks.begin_headers = &clientBeginHeaders;
    h3callbacks.recv_header = &clientRecvHeader;
    h3callbacks.end_headers = &clientEndHeaders;
    h3callbacks.begin_trailers = &clientBeginTrailers;
    h3callbacks.recv_trailer = &clientRecvTrailer;
    h3callbacks.end_trailers = &clientEndTrailers;
    h3callbacks.stop_sending = &clientStopSending;
    h3callbacks.end_stream = &clientEndStream;
    h3callbacks.reset_stream = &clientResetStream;
    h3callbacks.shutdown = &clientShutdown;

    nghttp3_settings h3settings{};
    nghttp3_settings_default(&h3settings);
    {
        std::size_t maxField =
            HttpAppFrameworkImpl::instance().getClientMaxHeaderSectionSize();
        if (maxField == 0)
            maxField = 64 * 1024;
        h3settings.max_field_section_size = static_cast<uint64_t>(maxField);
    }
    h3settings.qpack_max_dtable_capacity = 4096;
    h3settings.qpack_encoder_max_dtable_capacity = 4096;
    h3settings.qpack_blocked_streams = 16;
    h3settings.enable_connect_protocol = 0;

    rc = nghttp3_conn_client_new(&conn->http3Conn, &h3callbacks, &h3settings,
                                 nullptr, conn.get());
    if (rc != 0 || conn->http3Conn == nullptr)
    {
        LOG_ERROR << "Http3Client nghttp3_conn_client_new failed: " << rc;
        conn->http3Conn = nullptr;
        failPendingRequests(*conn, "HTTP/3 connection creation failed");
        return;
    }
    nghttp3_conn_set_max_client_streams_bidi(conn->http3Conn, 16);
    nghttp3_conn_set_max_concurrent_streams(conn->http3Conn, 16);

    // No request timeout here: timeouts arm at submit time in
    // submitRequestOnConn. requestClientFlush kicks the handshake.
    requestClientFlush(*conn);
#endif
}

// Origin key for the reusable-connection map: host-for-verify
// (the SNI identity the certificate was verified against), port,
// and the full TLS policy fingerprint. Connections are never
// reused across a different key, hence never across SNI or policy
// changes. The peer IP is deliberately not part of the key: a
// pooled connection stays pinned to the address it connected to,
// matching standard connection-pool semantics.
std::string poolKeyFor(const ultrantor::TLSPolicyPtr &policy,
                       const Http3RequestState &state)
{
    std::string key = policy->getHostname().empty() ? state.host
                                                     : policy->getHostname();
    key.push_back('\x1f');
    key += std::to_string(state.port);
    key.push_back('\x1f');
    key.push_back(policy->getValidate() ? 'v' : 'n');
    key.push_back('\x1f');
    key += policy->getCaPath();
    key.push_back('\x1f');
    key += policy->getCertPath();
    key.push_back('\x1f');
    key += policy->getKeyPath();
    key.push_back('\x1f');
    key.push_back(policy->getUseSystemCertStore() ? 's' : 'n');
    for (const auto &cmd : policy->getConfCmds())
    {
        key.push_back('\x1f');
        key += cmd.first;
        key.push_back('=');
        key += cmd.second;
    }
    return key;
}

// Loop-thread entry point after DNS resolution: reuse a pooled
// connection for the origin when one is usable, otherwise create
// a new one. Requests landing on a connecting or stream-saturated
// connection queue in pendingRequests and are submitted by
// drainPendingRequests at handshake completion / stream close.
void dispatchRequestOnLoop(const std::shared_ptr<Http3RequestState> &state,
                           const ultrantor::InetAddress &addr)
{
    auto core = state->core;
    if (!core || core->destroyed || !core->loop)
    {
        failRequest(state, "client is shutting down");
        return;
    }
    ultrantor::TLSPolicyPtr policy = core->tlsPolicy;
    if (!policy)
        policy = ultrantor::TLSPolicy::defaultClientPolicy(state->host);
    const std::string key = poolKeyFor(policy, *state);
    auto it = core->reusableConns.find(key);
    if (it != core->reusableConns.end())
    {
        auto conn = it->second;
        if (conn && !conn->destroyed && !conn->finished &&
            !conn->peerGoaway && conn->quicConn)
        {
            disarmIdleTimer(*conn);
            state->conn = conn;
            if (conn->http3Bound &&
                conn->streams.size() < kMaxClientStreams)
            {
                submitRequestOnConn(*conn, state);
                requestClientFlush(*conn);
            }
            else
            {
                conn->pendingRequests.push_back(state);
                if (conn->http3Bound)
                    conn->drainDeferred = true;
            }
            return;
        }
        core->reusableConns.erase(it);
    }
    startClientConnection(state, addr, key);
}

void startScheduledRequest(const std::shared_ptr<Http3RequestState> &state)
{
    if (!state || state->done)
        return;
    if (!state->req || state->host.empty() || state->port == 0)
    {
        failRequest(state, "invalid request or target");
        return;
    }
    auto core = state->core;
    if (!core || core->destroyed || !core->loop)
    {
        failRequest(state, "client is shutting down");
        return;
    }
    if (!core->resolver)
        core->resolver = ultrantor::Resolver::newResolver(core->loop);
    auto weakCore = std::weak_ptr<Http3Client::Impl>(core);
    core->resolver->resolve(
        state->host, [state, weakCore](const ultrantor::InetAddress &addr) {
            if (state->done)
                return;
            auto lockedCore = weakCore.lock();
            if (!lockedCore || lockedCore->destroyed)
            {
                failRequest(state, "client destroyed during resolve");
                return;
            }
            const std::string ip = addr.toIp();
            if (ip.empty() || ip == "0.0.0.0" || ip == "::")
            {
                failRequest(state, "host resolution failed");
                return;
            }
            auto resolved = addr;
            ultrantor::InetAddress portRef(state->host, state->port,
                                         addr.isIpV6());
            resolved.setPortNetEndian(portRef.portNetEndian());
            if (lockedCore->loop && !lockedCore->loop->isInLoopThread())
            {
                lockedCore->loop->runInLoop(
                    [state, resolved]() {
                        dispatchRequestOnLoop(state, resolved);
                    });
                return;
            }
            dispatchRequestOnLoop(state, resolved);
        });
}

struct Http3ClientAwaiter
{
    std::shared_ptr<Http3RequestState> state;
    bool await_ready() const noexcept
    {
        return state->done;
    }
    void await_suspend(std::coroutine_handle<> handle)
    {
        state->handle = handle;
        startScheduledRequest(state);
    }
    HttpResponsePtr await_resume()
    {
        return state->result;
    }
};

}

Http3Client::Http3Client(ultrantor::EventLoop *loop)
    : impl_(std::make_shared<Impl>())
{
    impl_->loop = loop;
}

Http3Client::~Http3Client()
{
    if (!impl_)
        return;
    auto core = impl_;
    core->destroyed = true;
    std::vector<std::shared_ptr<Http3ClientConn>> conns;
    conns.reserve(core->conns.size());
    for (auto &kv : core->conns)
        conns.push_back(kv.second);
    for (auto &conn : conns)
    {
        if (conn)
            failAllRequests(*conn, "Http3Client destroyed");
    }
    for (auto &conn : conns)
        destroyClientConnection(conn);
    core->conns.clear();
    core->reusableConns.clear();
    impl_.reset();
}

utils::Task<HttpResponsePtr> Http3Client::sendRequest(
    const HttpRequestPtr &req,
    std::string host,
    uint16_t port,
    double timeoutSec)
{
    auto state = std::make_shared<Http3RequestState>();
    state->core = impl_;
    state->req = req;
    state->host = std::move(host);
    state->port = port;
    state->timeoutSec = timeoutSec;
    co_return co_await Http3ClientAwaiter{state};
}

void Http3Client::setTlsPolicy(const ultrantor::TLSPolicyPtr &policy)
{
    if (impl_)
        impl_->tlsPolicy = policy;
}

void Http3Client::setMaxResponseBodySize(std::size_t maxSize)
{
    if (impl_)
        impl_->maxResponseBodySize = maxSize;
}

std::shared_ptr<Http3Client> makeHttp3Client(ultrantor::EventLoop *loop)
{
    return std::make_shared<Http3Client>(loop);
}

}
}

#endif
