#include "Http3Client.h"

// ---------------------------------------------------------------------------
// HTTP/3 client engine. The ngtcp2/nghttp3 plumbing (client connector,
// crypto callbacks, handshake binding, stream callbacks, submit-request
// data reader, SETTINGS, GOAWAY, idle/expiry timers, UDP pump) follows the
// original drogon-side engine; the drogon internals are replaced by the
// ultrantor wire types:
//
//  * request  -> http::HttpClientRequest submitted via
//                nghttp3_conn_submit_request with a data reader over the
//                request body.
//  * response -> http::HttpResponseView assembled per stream (pseudo
//                headers, regular headers, DATA body) and handed to the
//                callback once, at END_STREAM.
//
// Dropped with the drogon layer: the per-request DNS resolution +
// connection pool (the destination is fixed at create() time, mirroring
// http::HttpClient), the coroutine awaiter (callback API instead), the
// SSRF guard hook, TLSPolicy (replaced by setTlsCredentials() files), and
// the framework header/body caps (replaced by HttpParserLimits).
//
// Threading: all ngtcp2/nghttp3 state is loop-thread only. Entry points
// hop to the loop; callbacks fire on the loop thread. Library calls are
// made with a locked Impl/connection shared_ptr held by the caller so a
// callback releasing the client cannot free state under an active
// ngtcp2/nghttp3 call; teardown requested from inside a callback is
// deferred until the outermost library call returns.
// ---------------------------------------------------------------------------

#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/Logger.h>
#include <mutex>

#ifdef USE_HTTP3

#include <ultrantor/net/Channel.h>

#include <gnutls/gnutls.h>
#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_gnutls.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <optional>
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

#endif // USE_HTTP3

namespace ultrantor
{
namespace http3
{

#ifdef USE_HTTP3

namespace
{

// ---- tuning constants -----------------------------------------------------

constexpr std::size_t kScidLen = 8;
constexpr std::size_t kDcidLen = 8;
constexpr std::size_t kRecvBufSize = 64 * 1024;
constexpr std::size_t kPacketBufSize = 2048;
constexpr std::size_t kMaxTxUdpPayloadSize = 1452;
constexpr std::uint64_t kInitialMaxStreamData = 1ull << 20;
constexpr std::uint64_t kInitialMaxData = 16ull << 20;
constexpr std::size_t kMaxPendingBytesPerConn = 1u << 20;
constexpr int kMaxPacketsPerPump = 256;
constexpr std::size_t kIoChunkSize = 64 * 1024;
constexpr std::size_t kMaxClientStreams = 16;
constexpr std::size_t kMaxPendingRequests = 4096;
// Idle-close the connection this long after the last request completes.
constexpr double kIdleTimeoutSec = 30.0;
// Default QUIC max_idle_timeout when no queued request carries a longer
// per-request timeout (see startConnection()).
constexpr std::uint64_t kDefaultQuicIdleTimeoutSec = 30;
// Cap on informational (1xx) header blocks per stream (mirrors the
// HTTP/2 sibling): each block resets the header counters, so without a
// cap a malicious server could keep a request alive indefinitely.
constexpr std::size_t kMaxInterimHeaderBlocks = 8;

std::uint64_t nowNs()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

bool fillRandom(unsigned char *dest, std::size_t len)
{
    std::size_t done = 0;
    while (done < len)
    {
#if defined(__linux__)
        const ssize_t n = ::getrandom(dest + done, len - done, 0);
        if (n > 0)
        {
            done += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == ENOSYS || errno == EINVAL))
        {
            break;
        }
        break;
#else
        break;
#endif
    }
    if (done >= len)
    {
        return true;
    }
#if defined(__linux__)
    const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
    {
        return false;
    }
    while (done < len)
    {
        const ssize_t n = ::read(fd, dest + done, len - done);
        if (n > 0)
        {
            done += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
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

// ---- small parsing / validation helpers (mirroring the siblings) ----------

bool parseDecimal(std::string_view sv, std::size_t &out) noexcept
{
    if (sv.empty())
    {
        return false;
    }
    for (const unsigned char c : sv)
    {
        if (c < '0' || c > '9')
        {
            return false;
        }
    }
    std::uint64_t value = 0;
    const auto res =
        std::from_chars(sv.data(), sv.data() + sv.size(), value, 10);
    if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size())
    {
        return false;
    }
    if (value >
        static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)()))
    {
        return false;
    }
    out = static_cast<std::size_t>(value);
    return true;
}

std::string toLowerAscii(std::string_view sv)
{
    std::string out(sv);
    for (char &c : out)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

// HTTP/3 field values must not carry CR, LF or NUL; strip instead of
// rejecting so a single bad header cannot break the whole request.
std::string sanitizeFieldValue(std::string_view sv)
{
    std::string out;
    out.reserve(sv.size());
    for (const char c : sv)
    {
        if (c != '\r' && c != '\n' && c != '\0')
        {
            out.push_back(c);
        }
    }
    return out;
}

std::string_view trimFieldValue(std::string_view sv) noexcept
{
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t'))
    {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t'))
    {
        sv.remove_suffix(1);
    }
    return sv;
}

bool isValidFieldName(std::string_view name) noexcept
{
    if (name.empty())
    {
        return false;
    }
    for (const unsigned char c : name)
    {
        if (c <= 0x20 || c >= 0x7F || c == ':')
        {
            return false;
        }
    }
    return true;
}

bool isValidToken(std::string_view sv) noexcept
{
    if (sv.empty())
    {
        return false;
    }
    static constexpr std::string_view kSeparators = "()<>@,;:\\\"/[]?={}";
    for (const unsigned char c : sv)
    {
        if (c <= 0x20 || c >= 0x7F ||
            kSeparators.find(static_cast<char>(c)) != std::string_view::npos)
        {
            return false;
        }
    }
    return true;
}

bool containsSpaceOrControl(std::string_view sv) noexcept
{
    for (const unsigned char c : sv)
    {
        if (c <= 0x20 || c == 0x7F)
        {
            return true;
        }
    }
    return false;
}

bool hasControlChar(std::string_view value)
{
    for (const unsigned char c : value)
    {
        if (c < 0x20 || c == 0x7F)
        {
            return true;
        }
    }
    return false;
}

// Connection-specific fields are forbidden in HTTP/3 (RFC 9114 4.2) and
// are dropped from requests. `lowerName` must already be lowercased.
// Mirrors the original engine's skip list (plus "host", which travels as
// :authority instead).
bool isSkippedRequestHeader(std::string_view lowerName) noexcept
{
    return lowerName == "host" || lowerName == "connection" ||
           lowerName == "keep-alive" || lowerName == "transfer-encoding" ||
           lowerName == "upgrade" || lowerName == "proxy-connection" ||
           lowerName == "proxy-authorization" || lowerName == "te" ||
           lowerName == "trailer";
}

// Same treatment for response fields (the original engine dropped these
// instead of surfacing them in the response view).
bool isSkippedResponseHeader(std::string_view lowerName) noexcept
{
    return lowerName == "connection" || lowerName == "keep-alive" ||
           lowerName == "transfer-encoding" || lowerName == "upgrade" ||
           lowerName == "proxy-connection" ||
           lowerName == "proxy-authorization" || lowerName == "te";
}

// Strips a trailing ":port" (and IPv6 brackets) from a host/authority
// string for use as TLS SNI / verification hostname.
std::string hostNameForVerify(std::string_view host)
{
    std::string_view sv = trimFieldValue(host);
    if (!sv.empty() && sv.front() == '[')
    {
        const std::size_t close = sv.find(']');
        if (close != std::string_view::npos && close > 1)
        {
            return std::string(sv.substr(1, close - 1));
        }
        return std::string(sv);
    }
    const std::size_t colon = sv.rfind(':');
    if (colon != std::string_view::npos &&
        sv.find(':') == colon /* exactly one colon */)
    {
        const std::string_view suffix = sv.substr(colon + 1);
        bool allDigits = !suffix.empty();
        for (const unsigned char c : suffix)
        {
            if (c < '0' || c > '9')
            {
                allDigits = false;
                break;
            }
        }
        if (allDigits)
        {
            sv = sv.substr(0, colon);
        }
    }
    return std::string(sv);
}

// Builds nghttp3_nv entries referencing `fields` storage. The caller must
// keep `fields` untouched until the submit call returns (nghttp3 copies
// name/value on submit).
std::vector<nghttp3_nv> makeNvs(
    std::vector<std::pair<std::string, std::string>> &fields)
{
    std::vector<nghttp3_nv> nvs;
    nvs.reserve(fields.size());
    for (auto &field : fields)
    {
        nghttp3_nv nv{};
        nv.name = reinterpret_cast<std::uint8_t *>(field.first.data());
        nv.value = reinterpret_cast<std::uint8_t *>(field.second.data());
        nv.namelen = field.first.size();
        nv.valuelen = field.second.size();
        nv.flags = NGHTTP3_NV_FLAG_NONE;
        nvs.push_back(nv);
    }
    return nvs;
}

ssize_t trySendDatagram(int fd,
                        const unsigned char *addr,
                        unsigned int addrLen,
                        const ngtcp2_pkt_info *pi,
                        const unsigned char *data,
                        std::size_t len)
{
#if defined(__linux__)
    if (fd < 0 || addr == nullptr || data == nullptr ||
        addrLen == 0 || addrLen > sizeof(struct sockaddr_storage))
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

} // namespace

// ---------------------------------------------------------------------------
// One queued/submitted request. Lives in Impl::pending_ (queued) and then
// in its StreamState (in flight); the timeout timer callback references it
// weakly, completion moves the callback out exactly once.
// ---------------------------------------------------------------------------
struct PendingRequest
{
    http::HttpClientRequest req;
    Http3Client::ResponseCallback cb;
    bool headMethod{false};
    bool done{false};
    std::int64_t streamId{-1};
    TimerId timeoutTimer{InvalidTimerId};
    bool timerArmed{false};
    std::uint64_t generation{0};
};

// ---------------------------------------------------------------------------
// Per-stream state. The request pointer is null for stream states created
// by begin_headers for streams we never submitted (server push / unknown
// streams): those are discarded silently. headerStorage is a deque so
// growing it never invalidates earlier name/value strings that the
// HttpResponseView aliases.
// ---------------------------------------------------------------------------
struct StreamState
{
    std::int64_t streamId{0};
    std::shared_ptr<PendingRequest> request;

    // Response assembly.
    bool headersDone{false}; // final (non-1xx) header block seen
    bool statusSeen{false};  // :status seen in the current block
    bool regularHeaderSeen{false};
    bool trailers{false};
    bool completed{false}; // callback fired (or parse error latched)
    std::size_t interimBlockCount{0};
    std::size_t headerCount{0};
    std::size_t headerBytes{0};
    bool hasContentLength{false};
    std::size_t contentLength{0};
    std::size_t bodyBytesStored{0};
    std::string body;
    std::deque<std::pair<std::string, std::string>> headerStorage;
    std::string versionStr{"HTTP/3"};
    http::HttpResponseView response;

    // Request submission (body reader cursor into request->req.body).
    std::size_t reqBodyOffset{0};
};

// ---------------------------------------------------------------------------
// The single QUIC connection: ngtcp2 + nghttp3 state, all loop-affine.
// ---------------------------------------------------------------------------
struct QuicConnection : public std::enable_shared_from_this<QuicConnection>
{
    struct PendingDatagram
    {
        std::string bytes;
        std::uint32_t ecn{0};
    };

    ngtcp2_conn *quicConn{nullptr};
    nghttp3_conn *http3Conn{nullptr};
    Http3Client::Impl *owner{nullptr};
    EventLoop *loop{nullptr};

    int fd{-1};
    std::unique_ptr<Channel> channel;
    gnutls_session_t tlsSession{nullptr};
    gnutls_certificate_credentials_t tlsCred{nullptr};
    ngtcp2_crypto_conn_ref cryptoRef{};
    ngtcp2_path_storage pathStorage{};
    unsigned char peerRaw[sizeof(struct sockaddr_storage)]{};
    unsigned int peerRawLen{0};
    unsigned char localRaw[sizeof(struct sockaddr_storage)]{};
    unsigned int localRawLen{0};
    InetAddress peerAddr;
    std::string hostForVerify;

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
    bool fatalPending{false};
    bool wantPumpOnDrain{false};
    bool drainDeferred{false};
    bool peerGoaway{false};
    std::int64_t peerGoawayId{0};

    std::uint64_t expiryGeneration{0};
    std::uint64_t scheduledExpiryNs{0};
    TimerId expiryTimer{InvalidTimerId};
    bool expiryArmed{false};

    TimerId idleTimer{InvalidTimerId};
    bool idleArmed{false};
    std::uint64_t idleGeneration{0};

    std::unordered_map<std::int64_t, std::shared_ptr<StreamState>> streams;
};

namespace
{

std::shared_ptr<StreamState> findStream(QuicConnection *conn,
                                        std::int64_t streamId)
{
    if (!conn)
    {
        return nullptr;
    }
    auto it = conn->streams.find(streamId);
    return it == conn->streams.end() ? nullptr : it->second;
}

// GnuTLS peer verification hook (signature fixed by GnuTLS). The session
// pointer is the connection's ngtcp2_crypto_conn_ref, whose user_data is
// the QuicConnection. Verification is unconditional: the trust anchor is
// configured on the credentials (CA file or system store).
int verifyClientCert(gnutls_session_t session)
{
    void *ptr = gnutls_session_get_ptr(session);
    auto *ref = static_cast<ngtcp2_crypto_conn_ref *>(ptr);
    auto *qc = ref ? static_cast<QuicConnection *>(ref->user_data) : nullptr;
    if (qc == nullptr)
    {
        return GNUTLS_CERT_INVALID;
    }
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

} // namespace

// ---------------------------------------------------------------------------
// Client implementation. All members are loop-thread only except the
// configuration stored by setParserLimits()/setTlsCredentials(), which the
// loop thread reads at handshake/submit time.
// ---------------------------------------------------------------------------
struct Http3Client::Impl : public std::enable_shared_from_this<Impl>
{
    Impl(EventLoop *loop, const InetAddress &serverAddr, bool useTls)
        : loop_(loop), serverAddr_(serverAddr), useTls_(useTls)
    {
    }
    ~Impl();

    // Configuration.
    EventLoop *loop_{nullptr};
    InetAddress serverAddr_;
    bool useTls_{true};
    http::HttpParserLimits limits_;
    std::string certFile_;
    std::string keyFile_;
    std::string caFile_;

    // Runtime state (loop thread only).
    std::shared_ptr<QuicConnection> conn_;
    std::deque<std::shared_ptr<PendingRequest>> pending_;
    bool connecting_{false};
    bool drainingPending_{false};
    bool shutdownRequested_{false};
    bool teardownPending_{false};

    void connectInLoop();
    void sendRequestInLoop(http::HttpClientRequest req, ResponseCallback cb);
    void beginShutdown();
    void shutdownInLoop();
    void teardownNow(ClientError err);
    bool startConnection();
    void destroyConnection(const std::shared_ptr<QuicConnection> &conn,
                           ClientError err,
                           bool notify);
    void dropCallbacksQuietly(QuicConnection &conn);
    void drainPending();
    bool submitRequestOnConn(
        QuicConnection &conn,
        const std::shared_ptr<PendingRequest> &state);
    void completeRequest(const std::shared_ptr<PendingRequest> &state,
                         ClientError err,
                         StreamState *okStream);
    void failStreamParseError(QuicConnection *qc,
                              const std::shared_ptr<StreamState> &state);
    void finishResponse(QuicConnection *qc,
                        const std::shared_ptr<StreamState> &state);
    void closeStream(QuicConnection *qc, std::int64_t streamId);
    bool removeFromPending(const std::shared_ptr<PendingRequest> &state);
    void failQueued(ClientError err);
    void failAllRequests(QuicConnection &conn, ClientError err);
    std::size_t activeStreamCount(const QuicConnection &conn) const;
    void armRequestTimeout(const std::shared_ptr<PendingRequest> &state);
    void disarmRequestTimeout(PendingRequest &state);
    void onRequestTimeout(const std::shared_ptr<PendingRequest> &state,
                          std::uint64_t generation);
    void maybeArmIdleTimer(const std::shared_ptr<QuicConnection> &conn);
    void armIdleTimer(const std::shared_ptr<QuicConnection> &conn);
    void disarmIdleTimer(QuicConnection &conn);

    void onUdpReadable(const std::shared_ptr<QuicConnection> &conn);
    void onUdpWritable(const std::shared_ptr<QuicConnection> &conn);
    void handleDatagram(const std::shared_ptr<QuicConnection> &conn,
                        const unsigned char *data,
                        std::size_t datalen,
                        std::uint32_t ecn);
    bool pumpConnection(QuicConnection &conn);
    void requestFlush(QuicConnection &conn);
    void sendPendingDatagrams(QuicConnection &conn);
    int sendOrQueueDatagram(QuicConnection &conn,
                            const unsigned char *data,
                            std::size_t datalen,
                            std::uint32_t ecn);
    void scheduleExpiry(QuicConnection &conn);
    void onExpiry(const std::shared_ptr<QuicConnection> &conn,
                  std::uint64_t generation);
    bool writeConnectionClose(QuicConnection &conn, int libErr);
    int recvHeaderImpl(QuicConnection *qc,
                       std::int64_t streamId,
                       nghttp3_rcbuf *name,
                       nghttp3_rcbuf *value,
                       bool isTrailer);

    // nghttp3 stream callbacks.
    static nghttp3_ssize readRequestData(nghttp3_conn *conn,
                                         std::int64_t streamId,
                                         nghttp3_vec *vec,
                                         std::size_t veccnt,
                                         std::uint32_t *pflags,
                                         void *connUserData,
                                         void *streamUserData);
    static int onAckedStreamData(nghttp3_conn *conn,
                                 std::int64_t streamId,
                                 std::uint64_t datalen,
                                 void *connUserData,
                                 void *streamUserData);
    static int onStreamClose(nghttp3_conn *conn,
                             std::int64_t streamId,
                             std::uint64_t appErrorCode,
                             void *connUserData,
                             void *streamUserData);
    static int onRecvData(nghttp3_conn *conn,
                          std::int64_t streamId,
                          const std::uint8_t *data,
                          std::size_t datalen,
                          void *connUserData,
                          void *streamUserData);
    static int onDeferredConsume(nghttp3_conn *conn,
                                 std::int64_t streamId,
                                 std::size_t consumed,
                                 void *connUserData,
                                 void *streamUserData);
    static int onBeginHeaders(nghttp3_conn *conn,
                              std::int64_t streamId,
                              void *connUserData,
                              void *streamUserData);
    static int onRecvHeader(nghttp3_conn *conn,
                            std::int64_t streamId,
                            std::int32_t token,
                            nghttp3_rcbuf *name,
                            nghttp3_rcbuf *value,
                            std::uint8_t flags,
                            void *connUserData,
                            void *streamUserData);
    static int onEndHeaders(nghttp3_conn *conn,
                            std::int64_t streamId,
                            int fin,
                            void *connUserData,
                            void *streamUserData);
    static int onBeginTrailers(nghttp3_conn *conn,
                               std::int64_t streamId,
                               void *connUserData,
                               void *streamUserData);
    static int onRecvTrailer(nghttp3_conn *conn,
                             std::int64_t streamId,
                             std::int32_t token,
                             nghttp3_rcbuf *name,
                             nghttp3_rcbuf *value,
                             std::uint8_t flags,
                             void *connUserData,
                             void *streamUserData);
    static int onEndTrailers(nghttp3_conn *conn,
                             std::int64_t streamId,
                             int fin,
                             void *connUserData,
                             void *streamUserData);
    static int onStopSending(nghttp3_conn *conn,
                             std::int64_t streamId,
                             std::uint64_t appErrorCode,
                             void *connUserData,
                             void *streamUserData);
    static int onEndStream(nghttp3_conn *conn,
                           std::int64_t streamId,
                           void *connUserData,
                           void *streamUserData);
    static int onResetStream(nghttp3_conn *conn,
                             std::int64_t streamId,
                             std::uint64_t appErrorCode,
                             void *connUserData,
                             void *streamUserData);
    static int onShutdown(nghttp3_conn *conn,
                          std::int64_t id,
                          void *connUserData);

    // ngtcp2 callbacks.
    static int onHandshakeCompleted(ngtcp2_conn *conn, void *userData);
    static int onRecvStreamData(ngtcp2_conn *conn,
                                std::uint32_t flags,
                                std::int64_t streamId,
                                std::uint64_t offset,
                                const std::uint8_t *data,
                                std::size_t datalen,
                                void *userData,
                                void *streamUserData);
    static int onAckedStreamDataOffset(ngtcp2_conn *conn,
                                       std::int64_t streamId,
                                       std::uint64_t offset,
                                       std::uint64_t datalen,
                                       void *userData,
                                       void *streamUserData);
    static int onQuicStreamClose(ngtcp2_conn *conn,
                                 std::uint32_t flags,
                                 std::int64_t streamId,
                                 std::uint64_t appErrorCode,
                                 void *userData,
                                 void *streamUserData);
    static int onQuicStreamReset(ngtcp2_conn *conn,
                                 std::int64_t streamId,
                                 std::uint64_t finalSize,
                                 std::uint64_t appErrorCode,
                                 void *userData,
                                 void *streamUserData);
    static void onRand(std::uint8_t *dest,
                       std::size_t destlen,
                       const ngtcp2_rand_ctx *randCtx);
    static int onGetNewConnectionId(ngtcp2_conn *conn,
                                    ngtcp2_cid *cid,
                                    std::uint8_t *token,
                                    std::size_t cidlen,
                                    void *userData);
    static int onRemoveConnectionId(ngtcp2_conn *conn,
                                    const ngtcp2_cid *cid,
                                    void *userData);
    static int onPathValidation(ngtcp2_conn *conn,
                                std::uint32_t flags,
                                const ngtcp2_path *path,
                                ngtcp2_path_validation_result res,
                                void *userData);
    static int onExtendMaxStreamData(ngtcp2_conn *conn,
                                     std::int64_t streamId,
                                     std::uint64_t maxData,
                                     void *userData,
                                     void *streamUserData);
    static int onExtendMaxStreams(ngtcp2_conn *conn,
                                  std::uint64_t maxStreams,
                                  void *userData);
    static int onStreamStopSending(ngtcp2_conn *conn,
                                   std::int64_t streamId,
                                   std::uint64_t appErrorCode,
                                   void *userData,
                                   void *streamUserData);
    static int onRecvStatelessReset(ngtcp2_conn *conn,
                                    const ngtcp2_pkt_stateless_reset *sr,
                                    void *userData);
    static ngtcp2_conn *getConnFromCryptoRef(ngtcp2_crypto_conn_ref *ref);
};

// ---------------------------------------------------------------------------
// Lifecycle: shutdown deferral, connection setup/teardown, queue draining
// ---------------------------------------------------------------------------

Http3Client::Impl::~Impl()
{
    // Safety net: Http3Client::~Http3Client normally tears the connection
    // down via beginShutdown() first. If the last Impl reference is dropped
    // some other way, release the library state without firing callbacks
    // (no user callback may run from a destructor).
    if (conn_)
    {
        auto conn = conn_;
        conn_.reset();
        destroyConnection(conn, ClientError::kDisconnected, false);
    }
    else
    {
        for (auto &state : pending_)
        {
            if (state)
            {
                state->done = true;
                state->cb = nullptr;
                disarmRequestTimeout(*state);
            }
        }
        pending_.clear();
    }
}

void Http3Client::Impl::beginShutdown()
{
    if (shutdownRequested_)
    {
        return;
    }
    shutdownRequested_ = true;
    if (loop_ != nullptr && !loop_->isInLoopThread())
    {
        auto self = shared_from_this();
        loop_->queueInLoop([self]() { self->shutdownInLoop(); });
        return;
    }
    shutdownInLoop();
}

void Http3Client::Impl::shutdownInLoop()
{
    if (loop_ != nullptr)
    {
        loop_->assertInLoopThread();
    }
    if (conn_ && (conn_->inRead || conn_->pumping))
    {
        // Destruction raced an active ngtcp2/nghttp3 call (the client was
        // released from inside a response callback). Defer the teardown;
        // the outermost frame (requestFlush/handleDatagram) finishes it.
        teardownPending_ = true;
        return;
    }
    teardownNow(ClientError::kDisconnected);
}

void Http3Client::Impl::teardownNow(ClientError err)
{
    teardownPending_ = false;
    if (conn_)
    {
        auto conn = conn_;
        destroyConnection(conn, err, true); // also fails pending_
    }
    else
    {
        failQueued(err);
    }
}

void Http3Client::Impl::connectInLoop()
{
    if (loop_ == nullptr)
    {
        failQueued(ClientError::kConnectionFailed);
        return;
    }
    loop_->assertInLoopThread();
    if (shutdownRequested_)
    {
        failQueued(ClientError::kDisconnected);
        return;
    }
    if (conn_ || connecting_)
    {
        return;
    }
    (void)startConnection();
}

void Http3Client::Impl::sendRequestInLoop(http::HttpClientRequest req,
                                          ResponseCallback cb)
{
    if (loop_ == nullptr)
    {
        if (cb)
        {
            cb(ClientError::kConnectionFailed, nullptr);
        }
        return;
    }
    loop_->assertInLoopThread();
    if (shutdownRequested_)
    {
        if (cb)
        {
            cb(ClientError::kDisconnected, nullptr);
        }
        return;
    }
    // Fail fast on a method (:method must be a token) or path carrying
    // spaces/controls the wire format cannot represent.
    const std::string method =
        req.method.empty() ? std::string{"GET"}
                           : sanitizeFieldValue(req.method);
    const std::string path =
        req.path.empty() ? std::string{"/"} : sanitizeFieldValue(req.path);
    if (!isValidToken(method) || containsSpaceOrControl(path))
    {
        if (cb)
        {
            cb(ClientError::kParseError, nullptr);
        }
        return;
    }
    std::size_t outstanding = pending_.size();
    if (conn_)
    {
        outstanding += activeStreamCount(*conn_);
    }
    if (outstanding >= kMaxPendingRequests)
    {
        if (cb)
        {
            cb(ClientError::kConnectionFailed, nullptr);
        }
        return;
    }

    auto state = std::make_shared<PendingRequest>();
    state->headMethod = http::iequalsAscii(method, "HEAD");
    state->req = std::move(req);
    state->cb = std::move(cb);
    pending_.push_back(state);
    // The timeout covers the whole request lifetime (queueing behind the
    // handshake / other streams included), mirroring the original engine.
    armRequestTimeout(state);

    if (!conn_ && !connecting_)
    {
        if (!startConnection())
        {
            return; // startConnection already failed the queue
        }
    }
    else if (conn_)
    {
        if (!conn_->handshakeDone && !state->req.host.empty())
        {
            // The handshake has not reached peer verification yet (it runs
            // on the first server flight we process), so the first queued
            // request may still refine the SNI/verification host.
            std::string refined = hostNameForVerify(state->req.host);
            if (!refined.empty())
            {
                conn_->hostForVerify = std::move(refined);
            }
        }
        if (conn_->http3Bound)
        {
            conn_->drainDeferred = true;
            drainPending();
        }
    }
}

bool Http3Client::Impl::removeFromPending(
    const std::shared_ptr<PendingRequest> &state)
{
    for (auto it = pending_.begin(); it != pending_.end(); ++it)
    {
        if (*it == state)
        {
            pending_.erase(it);
            return true;
        }
    }
    return false;
}

void Http3Client::Impl::failQueued(ClientError err)
{
    if (pending_.empty())
    {
        return;
    }
    auto pending = pending_;
    pending_.clear();
    for (auto &state : pending)
    {
        if (state && !state->done)
        {
            completeRequest(state, err, nullptr);
        }
    }
}

void Http3Client::Impl::failAllRequests(QuicConnection &conn, ClientError err)
{
    failQueued(err);
    std::vector<std::shared_ptr<StreamState>> states;
    states.reserve(conn.streams.size());
    for (auto &kv : conn.streams)
    {
        if (kv.second)
        {
            states.push_back(kv.second);
        }
    }
    for (auto &state : states)
    {
        if (state->request && !state->request->done)
        {
            completeRequest(state->request, err, nullptr);
        }
    }
}

void Http3Client::Impl::dropCallbacksQuietly(QuicConnection &conn)
{
    for (auto &kv : conn.streams)
    {
        if (kv.second && kv.second->request)
        {
            kv.second->request->done = true;
            kv.second->request->cb = nullptr;
            disarmRequestTimeout(*kv.second->request);
        }
    }
    for (auto &state : pending_)
    {
        if (state)
        {
            state->done = true;
            state->cb = nullptr;
            disarmRequestTimeout(*state);
        }
    }
    pending_.clear();
}

void Http3Client::Impl::destroyConnection(
    const std::shared_ptr<QuicConnection> &conn,
    ClientError err,
    bool notify)
{
    if (!conn || conn->destroyed)
    {
        return;
    }
    conn->destroyed = true;

    disarmIdleTimer(*conn);
    if (loop_ != nullptr && loop_->isInLoopThread() && conn->expiryArmed)
    {
        loop_->invalidateTimer(conn->expiryTimer);
        conn->expiryArmed = false;
        conn->expiryTimer = InvalidTimerId;
    }
    ++conn->expiryGeneration;

    if (conn_ == conn)
    {
        conn_.reset();
        connecting_ = false;
    }

    // Fail outstanding requests before releasing library state so no
    // nghttp3/ngtcp2 callback can fire into a half-torn-down connection.
    if (notify)
    {
        failAllRequests(*conn, err);
    }
    else
    {
        dropCallbacksQuietly(*conn);
    }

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
    {
        nghttp3_conn_del(h3);
    }
    conn->streams.clear();

    ngtcp2_conn *quic = conn->quicConn;
    conn->quicConn = nullptr;
    if (quic != nullptr)
    {
        ngtcp2_conn_del(quic);
    }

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

void Http3Client::Impl::drainPending()
{
    auto connPtr = conn_;
    if (!connPtr || connPtr->destroyed || !connPtr->http3Bound)
    {
        return;
    }
    if (drainingPending_)
    {
        // Completion callbacks fired from submitRequestOnConn() re-enter
        // here; the outer drain loop picks the work up itself.
        connPtr->drainDeferred = true;
        return;
    }
    struct DrainGuard
    {
        bool &flag;
        ~DrainGuard()
        {
            flag = false;
        }
    };
    drainingPending_ = true;
    DrainGuard guard{drainingPending_};
    if (connPtr->pumping || connPtr->inRead)
    {
        connPtr->drainDeferred = true;
        return;
    }
    connPtr->drainDeferred = false;

    if (connPtr->peerGoaway)
    {
        // Queued (never submitted) requests were refused by the GOAWAY;
        // streams at/below the GOAWAY id may still complete. Once none
        // are active, tear down so the next request reconnects afresh.
        failQueued(ClientError::kDisconnected);
        if (conn_ == connPtr && activeStreamCount(*connPtr) == 0)
        {
            destroyConnection(connPtr, ClientError::kDisconnected, true);
        }
        return;
    }

    if (pending_.empty())
    {
        maybeArmIdleTimer(connPtr);
        return;
    }
    disarmIdleTimer(*connPtr);
    bool submittedAny = false;
    while (!pending_.empty() &&
           activeStreamCount(*connPtr) < kMaxClientStreams)
    {
        auto state = pending_.front();
        pending_.pop_front();
        if (!state || state->done)
        {
            continue;
        }
        if (submitRequestOnConn(*connPtr, state))
        {
            submittedAny = true;
        }
        if (!conn_ || conn_ != connPtr || connPtr->destroyed)
        {
            return; // a callback tore the connection down mid-drain
        }
    }
    if (submittedAny && conn_ == connPtr && !connPtr->destroyed)
    {
        requestFlush(*connPtr);
    }
    if (!pending_.empty() && conn_ == connPtr && !connPtr->destroyed)
    {
        connPtr->drainDeferred = true;
    }
}

bool Http3Client::Impl::startConnection()
{
#if !defined(__linux__)
    failQueued(ClientError::kConnectionFailed);
    return false;
#else
    if (loop_ == nullptr)
    {
        failQueued(ClientError::kConnectionFailed);
        return false;
    }
    loop_->assertInLoopThread();
    connecting_ = true;

    const int family = serverAddr_.isIpV6() ? AF_INET6 : AF_INET;
    const int fd = ::socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                            IPPROTO_UDP);
    if (fd < 0)
    {
        LOG_ERROR << "Http3Client socket(UDP) failed: "
                  << std::strerror(errno);
        connecting_ = false;
        failQueued(ClientError::kConnectionFailed);
        return false;
    }
    const socklen_t anyLen = family == AF_INET6
                                 ? static_cast<socklen_t>(sizeof(sockaddr_in6))
                                 : static_cast<socklen_t>(sizeof(sockaddr_in));
    {
        struct sockaddr_storage any{};
        any.ss_family = static_cast<sa_family_t>(family);
        if (::bind(fd,
                   reinterpret_cast<struct sockaddr *>(&any),
                   anyLen) < 0)
        {
            LOG_ERROR << "Http3Client bind(UDP) failed: "
                      << std::strerror(errno);
            ::close(fd);
            connecting_ = false;
            failQueued(ClientError::kConnectionFailed);
            return false;
        }
    }

    auto conn = std::make_shared<QuicConnection>();
    conn->owner = this;
    conn->loop = loop_;
    conn->fd = fd;
    conn->peerAddr = serverAddr_;
    conn_ = conn;

    // Every setup failure below must tear the connection down here;
    // leaving it in conn_ would pin the UDP fd, channel, and any partial
    // GnuTLS/QUIC state until the next request.
    auto failStart = [this, conn](ClientError err) {
        destroyConnection(conn, err, true);
        connecting_ = false;
    };

    {
        struct sockaddr_storage local{};
        socklen_t localLen = static_cast<socklen_t>(sizeof(local));
        if (::getsockname(fd,
                          reinterpret_cast<struct sockaddr *>(&local),
                          &localLen) < 0 ||
            localLen == 0 || localLen > sizeof(conn->localRaw))
        {
            LOG_ERROR << "Http3Client getsockname(UDP) failed: "
                      << std::strerror(errno);
            failStart(ClientError::kConnectionFailed);
            return false;
        }
        std::memcpy(conn->localRaw, &local, localLen);
        conn->localRawLen = static_cast<unsigned int>(localLen);
    }
    {
        const socklen_t peerLen =
            family == AF_INET6
                ? static_cast<socklen_t>(sizeof(sockaddr_in6))
                : static_cast<socklen_t>(sizeof(sockaddr_in));
        std::memcpy(conn->peerRaw, serverAddr_.getSockAddr(), peerLen);
        conn->peerRawLen = static_cast<unsigned int>(peerLen);
    }
    // Connect the UDP socket so the kernel discards datagrams arriving
    // from any other source; sendmsg still carries an explicit destination.
    if (::connect(fd,
                  reinterpret_cast<const struct sockaddr *>(conn->peerRaw),
                  static_cast<socklen_t>(conn->peerRawLen)) < 0)
    {
        LOG_TRACE << "Http3Client connect(UDP) failed: "
                  << std::strerror(errno);
    }

    // SNI / verification host: first queued request's host wins, else the
    // peer IP literal (sendRequestInLoop may refine it before the first
    // server flight is processed).
    conn->hostForVerify = serverAddr_.toIp();
    if (!pending_.empty() && pending_.front() &&
        !pending_.front()->req.host.empty())
    {
        std::string refined = hostNameForVerify(pending_.front()->req.host);
        if (!refined.empty())
        {
            conn->hostForVerify = std::move(refined);
        }
    }

    conn->channel = std::make_unique<Channel>(loop_, fd);
    std::weak_ptr<QuicConnection> weakConn = conn;
    std::weak_ptr<Impl> weakImpl = weak_from_this();
    conn->channel->setReadCallback([weakConn, weakImpl]() {
        if (auto impl = weakImpl.lock())
        {
            if (auto locked = weakConn.lock())
            {
                impl->onUdpReadable(locked);
            }
        }
    });
    conn->channel->setWriteCallback([weakConn, weakImpl]() {
        if (auto impl = weakImpl.lock())
        {
            if (auto locked = weakConn.lock())
            {
                impl->onUdpWritable(locked);
            }
        }
    });
    conn->channel->enableReading();

    conn->cryptoRef.get_conn = &Impl::getConnFromCryptoRef;
    conn->cryptoRef.user_data = conn.get();

    static std::once_flag gnutlsOnce;
    std::call_once(gnutlsOnce, []() {
        const int rc = gnutls_global_init();
        if (rc < 0)
        {
            LOG_ERROR << "Http3Client gnutls_global_init failed: " << rc;
        }
    });
    gnutls_certificate_credentials_t cred = nullptr;
    int rc = gnutls_certificate_allocate_credentials(&cred);
    if (rc >= 0 && !caFile_.empty())
    {
        rc = gnutls_certificate_set_x509_trust_file(
            cred, caFile_.c_str(), GNUTLS_X509_FMT_PEM);
        if (rc < 0)
        {
            LOG_ERROR << "Http3Client loading CA file " << caFile_
                      << " failed: " << rc;
        }
    }
    else if (rc >= 0)
    {
        rc = gnutls_certificate_set_x509_system_trust(cred);
        if (rc < 0)
        {
            LOG_ERROR << "Http3Client loading system trust store failed: "
                      << rc;
        }
    }
    if (rc >= 0 && (!certFile_.empty() || !keyFile_.empty()))
    {
        if (certFile_.empty() || keyFile_.empty())
        {
            LOG_ERROR << "Http3Client: certFile and keyFile must be set "
                         "together";
            rc = GNUTLS_E_INVALID_REQUEST;
        }
        else
        {
            rc = gnutls_certificate_set_x509_key_file(
                cred, certFile_.c_str(), keyFile_.c_str(), GNUTLS_X509_FMT_PEM);
        }
    }
    if (rc >= 0)
    {
        gnutls_certificate_set_verify_function(cred, &verifyClientCert);
        conn->tlsCred = cred;
    }
    else
    {
        LOG_ERROR << "Http3Client TLS credentials setup failed: " << rc;
        if (cred != nullptr)
        {
            gnutls_certificate_free_credentials(cred);
        }
        failStart(ClientError::kConnectionFailed);
        return false;
    }

    gnutls_session_t tls = nullptr;
    rc = gnutls_init(&tls, GNUTLS_CLIENT);
    if (rc < 0 || tls == nullptr)
    {
        LOG_ERROR << "Http3Client gnutls_init failed: " << rc;
        failStart(ClientError::kConnectionFailed);
        return false;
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
    {
        rc = gnutls_set_default_priority(tls);
    }
    if (rc < 0)
    {
        LOG_ERROR << "Http3Client setting TLS priority failed: " << rc;
        failStart(ClientError::kConnectionFailed);
        return false;
    }
    {
        gnutls_datum_t alpn{};
        alpn.data = reinterpret_cast<unsigned char *>(
            const_cast<char *>(NGHTTP3_ALPN_H3));
        // sizeof-1: advertise the bare token ("h3"), not its terminator.
        alpn.size =
            static_cast<unsigned int>(sizeof(NGHTTP3_ALPN_H3) - 1);
        rc = gnutls_alpn_set_protocols(tls, &alpn, 1, GNUTLS_ALPN_MANDATORY);
        if (rc < 0)
        {
            LOG_ERROR << "Http3Client setting ALPN failed: " << rc;
            failStart(ClientError::kConnectionFailed);
            return false;
        }
    }
    rc = gnutls_server_name_set(tls, GNUTLS_NAME_DNS,
                                conn->hostForVerify.c_str(),
                                conn->hostForVerify.size());
    if (rc < 0)
    {
        // SNI is advisory (e.g. an IP-literal hostForVerify is not a DNS
        // name); certificate verification still runs against hostForVerify.
        LOG_TRACE << "Http3Client setting SNI failed (" << rc
                  << ") for " << conn->hostForVerify << "; continuing";
    }
    rc = gnutls_credentials_set(tls, GNUTLS_CRD_CERTIFICATE, cred);
    if (rc < 0)
    {
        LOG_ERROR << "Http3Client setting credentials failed: " << rc;
        failStart(ClientError::kConnectionFailed);
        return false;
    }
    rc = ngtcp2_crypto_gnutls_configure_client_session(tls);
    if (rc != 0)
    {
        LOG_ERROR << "Http3Client configuring GnuTLS QUIC session failed: "
                  << rc;
        failStart(ClientError::kConnectionFailed);
        return false;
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
    callbacks.handshake_completed = &Impl::onHandshakeCompleted;
    callbacks.recv_version_negotiation = nullptr;
    callbacks.encrypt = &ngtcp2_crypto_encrypt_cb;
    callbacks.decrypt = &ngtcp2_crypto_decrypt_cb;
    callbacks.hp_mask = &ngtcp2_crypto_hp_mask_cb;
    callbacks.recv_stream_data = &Impl::onRecvStreamData;
    callbacks.acked_stream_data_offset = &Impl::onAckedStreamDataOffset;
    callbacks.stream_open = nullptr;
    callbacks.stream_close = &Impl::onQuicStreamClose;
    callbacks.recv_stateless_reset = &Impl::onRecvStatelessReset;
    callbacks.recv_retry = nullptr;
    callbacks.extend_max_local_streams_bidi = nullptr;
    callbacks.extend_max_local_streams_uni = nullptr;
    callbacks.rand = &Impl::onRand;
    callbacks.get_new_connection_id = &Impl::onGetNewConnectionId;
    callbacks.remove_connection_id = &Impl::onRemoveConnectionId;
    callbacks.update_key = &ngtcp2_crypto_update_key_cb;
    callbacks.path_validation = &Impl::onPathValidation;
    callbacks.select_preferred_addr = nullptr;
    callbacks.stream_reset = &Impl::onQuicStreamReset;
    callbacks.extend_max_remote_streams_bidi = &Impl::onExtendMaxStreams;
    callbacks.extend_max_remote_streams_uni = &Impl::onExtendMaxStreams;
    callbacks.extend_max_stream_data = &Impl::onExtendMaxStreamData;
    callbacks.dcid_status = nullptr;
    callbacks.handshake_confirmed = nullptr;
    callbacks.recv_new_token = nullptr;
    callbacks.delete_crypto_aead_ctx =
        &ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    callbacks.delete_crypto_cipher_ctx =
        &ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    callbacks.recv_datagram = nullptr;
    callbacks.ack_datagram = nullptr;
    callbacks.lost_datagram = nullptr;
    callbacks.get_path_challenge_data =
        &ngtcp2_crypto_get_path_challenge_data_cb;
    callbacks.stream_stop_sending = &Impl::onStreamStopSending;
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
    params.initial_max_streams_bidi =
        static_cast<std::uint64_t>(kMaxClientStreams);
    params.initial_max_streams_uni = 4;
    {
        // The negotiated idle timeout is the min of both peers'; keep ours
        // at/above the longest queued request timeout so a slow-but-live
        // exchange is not idle-closed before its deadline fires.
        std::uint64_t idleSec = kDefaultQuicIdleTimeoutSec;
        for (const auto &pending : pending_)
        {
            if (pending && pending->req.timeoutSeconds > 0.0)
            {
                const double capped =
                    (std::min)(pending->req.timeoutSeconds, 86400.0);
                const auto secs =
                    static_cast<std::uint64_t>(std::ceil(capped));
                if (secs > idleSec)
                {
                    idleSec = secs;
                }
            }
        }
        params.max_idle_timeout =
            static_cast<ngtcp2_duration>(idleSec) *
            static_cast<ngtcp2_duration>(NGTCP2_SECONDS);
    }
    params.max_datagram_frame_size = 0;
    params.disable_active_migration = 1;
    params.active_connection_id_limit = 4;

    ngtcp2_cid dcid{};
    ngtcp2_cid scid{};
    if (!fillRandom(dcid.data, kDcidLen) || !fillRandom(scid.data, kScidLen))
    {
        failStart(ClientError::kConnectionFailed);
        return false;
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
        failStart(ClientError::kConnectionFailed);
        return false;
    }
    ngtcp2_conn_set_tls_native_handle(conn->quicConn, tls);

    nghttp3_callbacks h3callbacks{};
    h3callbacks.acked_stream_data = &Impl::onAckedStreamData;
    h3callbacks.stream_close = &Impl::onStreamClose;
    h3callbacks.recv_data = &Impl::onRecvData;
    h3callbacks.deferred_consume = &Impl::onDeferredConsume;
    h3callbacks.begin_headers = &Impl::onBeginHeaders;
    h3callbacks.recv_header = &Impl::onRecvHeader;
    h3callbacks.end_headers = &Impl::onEndHeaders;
    h3callbacks.begin_trailers = &Impl::onBeginTrailers;
    h3callbacks.recv_trailer = &Impl::onRecvTrailer;
    h3callbacks.end_trailers = &Impl::onEndTrailers;
    h3callbacks.stop_sending = &Impl::onStopSending;
    h3callbacks.end_stream = &Impl::onEndStream;
    h3callbacks.reset_stream = &Impl::onResetStream;
    h3callbacks.shutdown = &Impl::onShutdown;

    nghttp3_settings h3settings{};
    nghttp3_settings_default(&h3settings);
    h3settings.max_field_section_size =
        static_cast<std::uint64_t>(limits_.maxHeaderBytes);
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
        failStart(ClientError::kConnectionFailed);
        return false;
    }
    nghttp3_conn_set_max_client_streams_bidi(
        conn->http3Conn, static_cast<std::size_t>(kMaxClientStreams));
    nghttp3_conn_set_max_concurrent_streams(
        conn->http3Conn, static_cast<std::size_t>(kMaxClientStreams));

    requestFlush(*conn);
    return true;
#endif
}

// ---------------------------------------------------------------------------
// Request submission and completion
// ---------------------------------------------------------------------------

std::size_t Http3Client::Impl::activeStreamCount(
    const QuicConnection &conn) const
{
    std::size_t count = 0;
    for (const auto &kv : conn.streams)
    {
        const auto &state = kv.second;
        if (state && state->request && !state->request->done &&
            !state->completed)
        {
            ++count;
        }
    }
    return count;
}

void Http3Client::Impl::armRequestTimeout(
    const std::shared_ptr<PendingRequest> &state)
{
    if (!state || state->done || loop_ == nullptr)
    {
        return;
    }
    const double timeout = state->req.timeoutSeconds;
    if (!(timeout > 0.0))
    {
        return; // <= 0 (or NaN) disables the per-request timer
    }
    const std::uint64_t generation = ++state->generation;
    std::weak_ptr<Impl> weakImpl = weak_from_this();
    std::weak_ptr<PendingRequest> weakState = state;
    state->timeoutTimer = loop_->runAfter(timeout, [weakImpl, weakState,
                                                    generation]() {
        if (auto impl = weakImpl.lock())
        {
            if (auto locked = weakState.lock())
            {
                impl->onRequestTimeout(locked, generation);
            }
        }
    });
    state->timerArmed = true;
}

void Http3Client::Impl::disarmRequestTimeout(PendingRequest &state)
{
    if (!state.timerArmed)
    {
        return;
    }
    if (loop_ != nullptr && loop_->isInLoopThread())
    {
        loop_->invalidateTimer(state.timeoutTimer);
    }
    state.timerArmed = false;
    state.timeoutTimer = InvalidTimerId;
}

void Http3Client::Impl::onRequestTimeout(
    const std::shared_ptr<PendingRequest> &state,
    std::uint64_t generation)
{
    if (!state || state->done || state->generation != generation)
    {
        return;
    }
    state->timerArmed = false;
    state->timeoutTimer = InvalidTimerId;
    const bool wasQueued = removeFromPending(state);
    auto connPtr = conn_;
    if (!wasQueued && connPtr && state->streamId >= 0)
    {
        if (auto stream = findStream(connPtr.get(), state->streamId))
        {
            stream->completed = true;
        }
        closeStream(connPtr.get(), state->streamId);
    }
    completeRequest(state, ClientError::kTimeout, nullptr);
    if (connPtr && conn_ == connPtr && !connPtr->destroyed &&
        !connPtr->pumping && !connPtr->inRead)
    {
        requestFlush(*connPtr);
    }
}

void Http3Client::Impl::completeRequest(
    const std::shared_ptr<PendingRequest> &state,
    ClientError err,
    StreamState *okStream)
{
    if (!state || state->done)
    {
        return;
    }
    state->done = true;
    disarmRequestTimeout(*state);
    (void)removeFromPending(state);
    auto cb = std::move(state->cb);
    state->cb = nullptr;
    auto connPtr = conn_;
    if (cb)
    {
        if (err == ClientError::kOk && okStream != nullptr)
        {
            // The view aliases okStream storage, kept alive by the
            // caller's shared_ptr for the duration of this call.
            cb(ClientError::kOk, &okStream->response);
        }
        else
        {
            cb(err == ClientError::kOk ? ClientError::kConnectionFailed
                                        : err,
               nullptr);
        }
    }
    // The callback may have released the client (teardown deferred while
    // inside ngtcp2 processing) or even replaced the connection.
    if (!connPtr || conn_ != connPtr || connPtr->destroyed)
    {
        return;
    }
    connPtr->drainDeferred = true;
    maybeArmIdleTimer(connPtr);
    if (!connPtr->destroyed && !connPtr->inRead && !connPtr->pumping)
    {
        drainPending();
    }
}

void Http3Client::Impl::closeStream(QuicConnection *qc, std::int64_t streamId)
{
    if (!qc || qc->destroyed || qc->http3Conn == nullptr)
    {
        return;
    }
    const int rc = nghttp3_conn_close_stream(qc->http3Conn, streamId,
                                             NGHTTP3_H3_INTERNAL_ERROR);
    if (rc != 0 && rc != NGHTTP3_ERR_STREAM_NOT_FOUND)
    {
        LOG_TRACE << "Http3Client nghttp3_conn_close_stream failed on stream "
                  << streamId << ": " << rc;
    }
}

bool Http3Client::Impl::submitRequestOnConn(
    QuicConnection &conn,
    const std::shared_ptr<PendingRequest> &state)
{
    if (!state || state->done || conn.destroyed || conn.quicConn == nullptr ||
        conn.http3Conn == nullptr)
    {
        return false;
    }
    disarmIdleTimer(conn);
    const http::HttpClientRequest &req = state->req;

    const std::string method = req.method.empty()
                                   ? std::string{"GET"}
                                   : sanitizeFieldValue(req.method);
    if (!isValidToken(method))
    {
        completeRequest(state, ClientError::kParseError, nullptr);
        return false;
    }
    const std::string path = req.path.empty() ? std::string{"/"}
                                              : sanitizeFieldValue(req.path);
    if (containsSpaceOrControl(path))
    {
        completeRequest(state, ClientError::kParseError, nullptr);
        return false;
    }

    // :authority resolution: explicit host, then a Host header, then the
    // peer address (mirrors http::HttpClient's default host).
    std::string authority = sanitizeFieldValue(req.host);
    std::string userContentLength;
    bool hasUserContentLength = false;
    if (authority.empty())
    {
        for (const auto &h : req.headers)
        {
            if (http::iequalsAscii(h.first, "host"))
            {
                authority = sanitizeFieldValue(h.second);
                break;
            }
        }
    }
    if (authority.empty())
    {
        authority = sanitizeFieldValue(serverAddr_.toIpPort());
    }

    std::vector<std::pair<std::string, std::string>> fields;
    fields.reserve(req.headers.size() + 8);
    fields.emplace_back(":method", method);
    fields.emplace_back(":scheme", useTls_ ? "https" : "http");
    fields.emplace_back(":authority", authority);
    fields.emplace_back(":path", path);

    for (const auto &h : req.headers)
    {
        if (h.first.empty() || h.first[0] == ':')
        {
            continue;
        }
        std::string name = toLowerAscii(h.first);
        std::string value = sanitizeFieldValue(h.second);
        if (name == "content-length")
        {
            if (!hasUserContentLength)
            {
                hasUserContentLength = true;
                userContentLength = std::string(trimFieldValue(value));
            }
            continue;
        }
        if (isSkippedRequestHeader(name))
        {
            continue; // includes "host", already sent as :authority
        }
        if (!isValidFieldName(name) ||
            !nghttp3_check_header_name(
                reinterpret_cast<const std::uint8_t *>(name.data()),
                name.size()) ||
            !nghttp3_check_header_value(
                reinterpret_cast<const std::uint8_t *>(value.data()),
                value.size()))
        {
            LOG_TRACE << "Http3Client skipping invalid request header "
                      << name;
            continue;
        }
        fields.emplace_back(std::move(name), std::move(value));
    }

    // The in-memory body is authoritative for Content-Length. With an
    // empty body a caller-supplied Content-Length is forwarded verbatim
    // (e.g. describing a would-be HEAD body), as the original engine did.
    if (!req.body.empty())
    {
        fields.emplace_back("content-length",
                            std::to_string(req.body.size()));
    }
    else if (hasUserContentLength)
    {
        std::size_t parsed = 0;
        if (parseDecimal(userContentLength, parsed))
        {
            fields.emplace_back("content-length",
                                std::move(userContentLength));
        }
    }

    auto nvs = makeNvs(fields);

    std::int64_t streamId = -1;
    int rc = ngtcp2_conn_open_bidi_stream(conn.quicConn, &streamId, nullptr);
    if (rc != 0)
    {
        LOG_ERROR << "Http3Client open bidi stream failed: " << rc;
        completeRequest(state, ClientError::kConnectionFailed, nullptr);
        return false;
    }

    auto stream = std::make_shared<StreamState>();
    stream->streamId = streamId;
    stream->request = state;
    stream->response.reset();
    stream->response.keepAlive = true;
    state->streamId = streamId;

    conn.streams.emplace(streamId, stream);
    rc = nghttp3_conn_set_stream_user_data(conn.http3Conn, streamId,
                                           stream.get());
    if (rc != 0)
    {
        conn.streams.erase(streamId);
        state->streamId = -1;
        completeRequest(state, ClientError::kConnectionFailed, nullptr);
        return false;
    }

    nghttp3_data_reader dr{};
    const nghttp3_data_reader *drPtr = nullptr;
    if (!req.body.empty())
    {
        dr.read_data = &Impl::readRequestData;
        drPtr = &dr;
    }
    rc = nghttp3_conn_submit_request(conn.http3Conn, streamId, nvs.data(),
                                     nvs.size(), drPtr, stream.get());
    if (rc != 0)
    {
        LOG_ERROR << "Http3Client nghttp3_conn_submit_request failed: " << rc;
        conn.streams.erase(streamId);
        state->streamId = -1;
        completeRequest(state, ClientError::kConnectionFailed, nullptr);
        return false;
    }
    // The timeout was armed in sendRequestInLoop() for the whole request
    // lifetime (queueing included); completeRequest() disarms it.
    return true;
}

// ---------------------------------------------------------------------------
// Idle connection close (mirrors the original engine's idle pooling, minus
// the pool: a single connection is closed and recreated on demand)
// ---------------------------------------------------------------------------

void Http3Client::Impl::disarmIdleTimer(QuicConnection &conn)
{
    ++conn.idleGeneration;
    if (conn.idleArmed)
    {
        if (conn.loop && conn.loop->isInLoopThread())
        {
            conn.loop->invalidateTimer(conn.idleTimer);
        }
        conn.idleArmed = false;
        conn.idleTimer = InvalidTimerId;
    }
}

void Http3Client::Impl::maybeArmIdleTimer(
    const std::shared_ptr<QuicConnection> &conn)
{
    if (!conn || conn->destroyed || shutdownRequested_)
    {
        return;
    }
    if (!pending_.empty() || activeStreamCount(*conn) > 0)
    {
        disarmIdleTimer(*conn);
        return;
    }
    if (conn->peerGoaway)
    {
        // Destroy at the next safe drain point instead of idling a
        // connection the peer has already told us to abandon.
        conn->drainDeferred = true;
        drainPending();
        return;
    }
    armIdleTimer(conn);
}

void Http3Client::Impl::armIdleTimer(
    const std::shared_ptr<QuicConnection> &conn)
{
    if (!conn || !conn->loop || conn->destroyed)
    {
        return;
    }
    disarmIdleTimer(*conn);
    const std::uint64_t generation = ++conn->idleGeneration;
    std::weak_ptr<Impl> weakImpl = weak_from_this();
    std::weak_ptr<QuicConnection> weakConn = conn;
    conn->idleTimer = conn->loop->runAfter(
        kIdleTimeoutSec, [weakImpl, weakConn, generation]() {
            if (auto impl = weakImpl.lock())
            {
                if (auto locked = weakConn.lock())
                {
                    if (locked->destroyed ||
                        locked->idleGeneration != generation)
                    {
                        return;
                    }
                    locked->idleArmed = false;
                    locked->idleTimer = InvalidTimerId;
                    if (impl->pending_.empty() &&
                        impl->activeStreamCount(*locked) == 0)
                    {
                        impl->destroyConnection(
                            locked, ClientError::kDisconnected, true);
                    }
                }
            }
        });
    conn->idleArmed = true;
}

// ---------------------------------------------------------------------------
// UDP I/O and the ngtcp2 write pump (mirrors Http3Server.cc)
// ---------------------------------------------------------------------------

int Http3Client::Impl::sendOrQueueDatagram(QuicConnection &conn,
                                            const unsigned char *data,
                                            std::size_t datalen,
                                            std::uint32_t ecn)
{
#if defined(__linux__)
    if (data == nullptr || datalen == 0 || conn.peerRawLen == 0)
    {
        return -1;
    }
    ngtcp2_pkt_info pi{};
    pi.ecn = ecn & NGTCP2_ECN_MASK;
    const ssize_t n = trySendDatagram(conn.fd, conn.peerRaw, conn.peerRawLen,
                                      &pi, data, datalen);
    if (n == static_cast<ssize_t>(datalen))
    {
        return 0;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
    {
        if (conn.pendingBytes >= kMaxPendingBytesPerConn)
        {
            return -1;
        }
        conn.pendingOut.push_back(QuicConnection::PendingDatagram{
            std::string(reinterpret_cast<const char *>(data), datalen),
            ecn & NGTCP2_ECN_MASK});
        conn.pendingBytes += datalen;
        if (conn.channel)
        {
            conn.channel->enableWriting();
        }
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

void Http3Client::Impl::sendPendingDatagrams(QuicConnection &conn)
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
        {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            break;
        }
        LOG_TRACE << "Http3Client dropping queued datagram after send error: "
                  << std::strerror(errno);
        conn.pendingBytes -= front.bytes.size();
        conn.pendingOut.pop_front();
    }
    if (conn.pendingOut.empty() && conn.channel)
    {
        conn.channel->disableWriting();
    }
    if (conn.pendingOut.empty() && conn.wantPumpOnDrain && !conn.destroyed)
    {
        conn.wantPumpOnDrain = false;
        requestFlush(conn);
    }
#endif
}

bool Http3Client::Impl::pumpConnection(QuicConnection &conn)
{
    if (conn.destroyed || conn.quicConn == nullptr)
    {
        return false;
    }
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
        if (conn.destroyed || conn.quicConn == nullptr)
        {
            break;
        }
        if (conn.pendingBytes >= kMaxPendingBytesPerConn)
        {
            conn.wantPumpOnDrain = true;
            break;
        }
        std::int64_t streamId = -1;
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
        {
            break;
        }

        ngtcp2_path_storage outPs{};
        ngtcp2_path_storage_init(
            &outPs,
            reinterpret_cast<const struct sockaddr *>(conn.localRaw),
            static_cast<ngtcp2_socklen>(conn.localRawLen),
            reinterpret_cast<const struct sockaddr *>(conn.peerRaw),
            static_cast<ngtcp2_socklen>(conn.peerRawLen), nullptr);
        ngtcp2_pkt_info pi{};

        const std::uint64_t ts = nowNs();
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
            const std::uint32_t wflags =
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
            {
                nghttp3_conn_block_stream(conn.http3Conn, streamId);
            }
            if (hasH3Data && !triedIdle)
            {
                continue;
            }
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
                {
                    continue;
                }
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
        (void)sendOrQueueDatagram(conn, conn.packetBuf.data(),
                                  static_cast<std::size_t>(nwritten), pi.ecn);
        if (!hasH3Data)
        {
            continue;
        }
    }

    conn.pumping = false;
    if (fatal)
    {
        conn.fatalPending = true;
    }
    else
    {
        scheduleExpiry(conn);
        if (progress && iter >= kMaxPacketsPerPump && loop_ != nullptr)
        {
            std::weak_ptr<Impl> weakImpl = weak_from_this();
            auto weakSelf = conn.weak_from_this();
            (void)loop_->runAfter(0.0, [weakImpl, weakSelf]() {
                if (auto impl = weakImpl.lock())
                {
                    if (auto locked = weakSelf.lock())
                    {
                        if (!locked->destroyed)
                        {
                            impl->requestFlush(*locked);
                        }
                    }
                }
            });
        }
    }
    return progress;
}

void Http3Client::Impl::requestFlush(QuicConnection &conn)
{
    if (conn.destroyed || conn.quicConn == nullptr)
    {
        return;
    }
    if (loop_ != nullptr)
    {
        loop_->assertInLoopThread();
    }
    if (conn.pumping || conn.inRead)
    {
        conn.writePending = true;
        return;
    }
    (void)pumpConnection(conn);
    if (conn.writePending && !conn.destroyed && !conn.pumping && !conn.inRead)
    {
        conn.writePending = false;
        (void)pumpConnection(conn);
    }
    if (conn.fatalPending)
    {
        conn.fatalPending = false;
        if (auto self = conn.weak_from_this().lock())
        {
            destroyConnection(self, ClientError::kConnectionFailed, true);
            return;
        }
    }
    if (!conn.destroyed && conn.drainDeferred && !conn.pumping && !conn.inRead)
    {
        conn.drainDeferred = false;
        drainPending();
    }
    if (teardownPending_ && conn_ && !conn_->pumping && !conn_->inRead)
    {
        teardownNow(ClientError::kDisconnected);
    }
}

void Http3Client::Impl::scheduleExpiry(QuicConnection &conn)
{
    if (conn.destroyed || conn.quicConn == nullptr || loop_ == nullptr)
    {
        return;
    }
    const ngtcp2_tstamp expiry = ngtcp2_conn_get_expiry(conn.quicConn);
    if (expiry == (std::numeric_limits<ngtcp2_tstamp>::max)())
    {
        if (conn.expiryArmed)
        {
            loop_->invalidateTimer(conn.expiryTimer);
            conn.expiryArmed = false;
            conn.expiryTimer = InvalidTimerId;
            conn.scheduledExpiryNs = 0;
        }
        return;
    }
    if (conn.expiryArmed && conn.scheduledExpiryNs == expiry)
    {
        return;
    }
    if (conn.expiryArmed)
    {
        loop_->invalidateTimer(conn.expiryTimer);
        conn.expiryArmed = false;
        conn.expiryTimer = InvalidTimerId;
    }
    const std::uint64_t now = nowNs();
    double delaySec = 0.001;
    if (expiry > now)
    {
        delaySec = static_cast<double>(expiry - now) / 1000000000.0;
    }
    const std::uint64_t generation = ++conn.expiryGeneration;
    std::weak_ptr<Impl> weakImpl = weak_from_this();
    auto weakSelf = conn.weak_from_this();
    conn.expiryTimer = loop_->runAfter(
        delaySec, [weakImpl, weakSelf, generation]() {
            if (auto impl = weakImpl.lock())
            {
                if (auto locked = weakSelf.lock())
                {
                    impl->onExpiry(locked, generation);
                }
            }
        });
    conn.scheduledExpiryNs = expiry;
    conn.expiryArmed = true;
}

void Http3Client::Impl::onExpiry(const std::shared_ptr<QuicConnection> &conn,
                                 std::uint64_t generation)
{
    if (!conn || conn->destroyed || conn->quicConn == nullptr ||
        conn->expiryGeneration != generation)
    {
        return;
    }
    conn->expiryArmed = false;
    conn->expiryTimer = InvalidTimerId;
    const int rc = ngtcp2_conn_handle_expiry(conn->quicConn, nowNs());
    if (rc == NGTCP2_ERR_IDLE_CLOSE ||
        rc == NGTCP2_ERR_HANDSHAKE_TIMEOUT ||
        (rc < 0 && ngtcp2_err_is_fatal(rc) != 0))
    {
        LOG_TRACE << "Http3Client connection expiry teardown: " << rc;
        destroyConnection(conn, ClientError::kDisconnected, true);
        return;
    }
    if (rc < 0)
    {
        LOG_TRACE << "Http3Client ngtcp2_conn_handle_expiry returned: " << rc;
    }
    requestFlush(*conn);
}

bool Http3Client::Impl::writeConnectionClose(QuicConnection &conn, int libErr)
{
    if (conn.destroyed || conn.quicConn == nullptr)
    {
        return false;
    }
    ngtcp2_connection_close_error ccerr{};
    ngtcp2_connection_close_error_default(&ccerr);
    if (libErr == NGTCP2_ERR_CRYPTO)
    {
        const std::uint8_t alert = ngtcp2_conn_get_tls_alert(conn.quicConn);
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
    {
        LOG_TRACE << "Http3Client write_connection_close produced nothing: "
                  << nwritten;
        return false;
    }
    (void)sendOrQueueDatagram(conn, conn.packetBuf.data(),
                              static_cast<std::size_t>(nwritten), pi.ecn);
    return true;
}

void Http3Client::Impl::handleDatagram(
    const std::shared_ptr<QuicConnection> &conn,
    const unsigned char *data,
    std::size_t datalen,
    std::uint32_t ecn)
{
    if (!conn || conn->destroyed || conn->quicConn == nullptr)
    {
        return;
    }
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
        requestFlush(*conn);
        return;
    }
    if (readRc == NGTCP2_ERR_DRAINING || readRc == NGTCP2_ERR_CLOSING)
    {
        scheduleExpiry(*conn);
    }
    else if (readRc == NGTCP2_ERR_DROP_CONN || readRc == NGTCP2_ERR_RETRY)
    {
        destroyConnection(conn, ClientError::kDisconnected, true);
        return;
    }
    else
    {
        LOG_TRACE << "Http3Client ngtcp2_conn_read_pkt failed: " << readRc;
        (void)writeConnectionClose(*conn, readRc);
        destroyConnection(conn, ClientError::kDisconnected, true);
        return;
    }
    if (teardownPending_ && conn_ && !conn_->pumping && !conn_->inRead)
    {
        teardownNow(ClientError::kDisconnected);
    }
}

void Http3Client::Impl::onUdpReadable(
    const std::shared_ptr<QuicConnection> &conn)
{
#if defined(__linux__)
    if (!conn || conn->destroyed || conn->fd < 0)
    {
        return;
    }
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
            {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                break;
            }
            LOG_ERROR << "Http3Client recvmsg failed: "
                      << std::strerror(errno);
            break;
        }
        if (n == 0)
        {
            continue;
        }
        if (msg.msg_flags & MSG_TRUNC)
        {
            LOG_TRACE << "Http3Client dropping truncated datagram";
            continue;
        }
        std::uint32_t ecn = NGTCP2_ECN_NOT_ECT;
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
                ecn = static_cast<std::uint32_t>(v);
            }
        }
        handleDatagram(conn, conn->recvBuf.data(),
                       static_cast<std::size_t>(n), ecn);
        if (conn->destroyed)
        {
            break;
        }
    }
#else
    (void)conn;
#endif
}

void Http3Client::Impl::onUdpWritable(
    const std::shared_ptr<QuicConnection> &conn)
{
    if (conn && !conn->destroyed)
    {
        sendPendingDatagrams(*conn);
    }
}

// ---------------------------------------------------------------------------
// Response assembly
// ---------------------------------------------------------------------------

void Http3Client::Impl::failStreamParseError(
    QuicConnection *qc,
    const std::shared_ptr<StreamState> &state)
{
    if (!state || state->completed)
    {
        return;
    }
    state->completed = true;
    if (state->request && !state->request->done)
    {
        closeStream(qc, state->streamId);
        completeRequest(state->request, ClientError::kParseError, nullptr);
    }
}

void Http3Client::Impl::finishResponse(
    QuicConnection *qc,
    const std::shared_ptr<StreamState> &state)
{
    if (!qc || !state || state->completed || !state->request ||
        state->request->done)
    {
        return;
    }
    if (!state->headersDone || !state->statusSeen)
    {
        LOG_TRACE << "Http3Client stream " << state->streamId
                  << ": response ended before final headers completed";
        failStreamParseError(qc, state);
        return;
    }
    const int status = state->response.statusCode;
    if (status < 100 || status > 999 ||
        http::isInterimStatusCode(status))
    {
        failStreamParseError(qc, state);
        return;
    }
    const bool forbidsBody = http::statusCodeForbidsBody(status);
    if (state->hasContentLength && !state->request->headMethod &&
        !forbidsBody && state->contentLength != state->bodyBytesStored)
    {
        LOG_TRACE << "Http3Client stream " << state->streamId
                  << ": content-length mismatch (declared "
                  << state->contentLength << ", received "
                  << state->bodyBytesStored << ')';
        failStreamParseError(qc, state);
        return;
    }
    state->completed = true;
    auto &resp = state->response;
    resp.body = state->body;
    resp.version = state->versionStr;
    resp.keepAlive = !qc->peerGoaway;
    resp.chunked = false;
    resp.closeDelimited = false;
    resp.hasContentLength = state->hasContentLength;
    resp.contentLength = state->hasContentLength
                             ? state->contentLength
                             : state->bodyBytesStored;
    completeRequest(state->request, ClientError::kOk, state.get());
}

int Http3Client::Impl::recvHeaderImpl(QuicConnection *qc,
                                      std::int64_t streamId,
                                      nghttp3_rcbuf *name,
                                      nghttp3_rcbuf *value,
                                      bool isTrailer)
{
    auto state = findStream(qc, streamId);
    if (!state || state->completed || !state->request)
    {
        return 0; // completed, or a discarded push/unknown stream
    }
    ++state->headerCount;
    const nghttp3_vec nameVec = nghttp3_rcbuf_get_buf(name);
    const nghttp3_vec valueVec = nghttp3_rcbuf_get_buf(value);
    if (nameVec.base == nullptr || valueVec.base == nullptr)
    {
        failStreamParseError(qc, state);
        return 0;
    }
    state->headerBytes += nameVec.len + valueVec.len + 4;
    if (state->headerCount > limits_.maxHeadersCount ||
        state->headerBytes > limits_.maxHeaderBytes)
    {
        LOG_TRACE << "Http3Client stream " << streamId
                  << ": response header section too large";
        failStreamParseError(qc, state);
        return 0;
    }
    if (isTrailer)
    {
        return 0;
    }
    const std::string_view nameSv(
        reinterpret_cast<const char *>(nameVec.base), nameVec.len);
    const std::string_view valueSv(
        reinterpret_cast<const char *>(valueVec.base), valueVec.len);
    {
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
            failStreamParseError(qc, state);
            return 0;
        }
    }
    if (nameSv.empty())
    {
        failStreamParseError(qc, state);
        return 0;
    }
    if (nameSv[0] == ':')
    {
        if (state->regularHeaderSeen)
        {
            failStreamParseError(qc, state);
            return 0;
        }
        if (nameSv == ":status")
        {
            if (state->statusSeen || valueSv.size() != 3 ||
                valueSv[0] < '0' || valueSv[0] > '9' ||
                valueSv[1] < '0' || valueSv[1] > '9' ||
                valueSv[2] < '0' || valueSv[2] > '9')
            {
                failStreamParseError(qc, state);
                return 0;
            }
            const int code = (valueSv[0] - '0') * 100 +
                             (valueSv[1] - '0') * 10 + (valueSv[2] - '0');
            state->response.statusCode = code;
            state->statusSeen = true;
        }
        // Unknown pseudo-headers are ignored, as in the original engine.
        return 0;
    }
    state->regularHeaderSeen = true;
    if (isSkippedResponseHeader(toLowerAscii(nameSv)))
    {
        return 0;
    }
    if (http::iequalsAscii(nameSv, "content-length"))
    {
        std::size_t parsed = 0;
        if (!parseDecimal(trimFieldValue(valueSv), parsed))
        {
            failStreamParseError(qc, state);
            return 0;
        }
        if (state->hasContentLength && state->contentLength != parsed)
        {
            failStreamParseError(qc, state);
            return 0;
        }
        state->hasContentLength = true;
        state->contentLength = parsed;
    }
    state->headerStorage.emplace_back(std::string(nameSv),
                                      std::string(valueSv));
    auto &stored = state->headerStorage.back();
    if (!state->response.addHeader(stored.first, stored.second,
                                   limits_.maxHeadersCount))
    {
        failStreamParseError(qc, state);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// nghttp3 callbacks
// ---------------------------------------------------------------------------

nghttp3_ssize Http3Client::Impl::readRequestData(nghttp3_conn *conn,
                                                 std::int64_t streamId,
                                                 nghttp3_vec *vec,
                                                 std::size_t veccnt,
                                                 std::uint32_t *pflags,
                                                 void *connUserData,
                                                 void *streamUserData)
{
    (void)conn;
    (void)streamId;
    (void)connUserData;
    *pflags = NGHTTP3_DATA_FLAG_NONE;
    if (vec == nullptr || veccnt == 0)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    auto *state = static_cast<StreamState *>(streamUserData);
    if (state == nullptr || !state->request)
    {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        return 0;
    }
    const std::string &body = state->request->req.body;
    if (state->reqBodyOffset >= body.size())
    {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        return 0;
    }
    const std::size_t avail = body.size() - state->reqBodyOffset;
    const std::size_t n = (std::min)(avail, kIoChunkSize);
    vec[0].base = reinterpret_cast<std::uint8_t *>(
        const_cast<char *>(body.data() + state->reqBodyOffset));
    vec[0].len = n;
    state->reqBodyOffset += n;
    if (state->reqBodyOffset >= body.size())
    {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
    }
    return 1;
}

int Http3Client::Impl::onAckedStreamData(nghttp3_conn *conn,
                                         std::int64_t streamId,
                                         std::uint64_t datalen,
                                         void *connUserData,
                                         void *streamUserData)
{
    (void)conn;
    (void)streamId;
    (void)datalen;
    (void)connUserData;
    (void)streamUserData;
    // The request body is an owned string whose offset advanced when the
    // bytes were handed to nghttp3; there is nothing to retire on ack.
    return 0;
}

int Http3Client::Impl::onStreamClose(nghttp3_conn *conn,
                                     std::int64_t streamId,
                                     std::uint64_t appErrorCode,
                                     void *connUserData,
                                     void *streamUserData)
{
    (void)conn;
    (void)appErrorCode;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc)
    {
        return 0;
    }
    auto state = findStream(qc, streamId);
    qc->streams.erase(streamId);
    if (qc->owner && state && !state->completed && state->request &&
        !state->request->done)
    {
        state->completed = true;
        qc->owner->completeRequest(state->request,
                                   ClientError::kDisconnected, nullptr);
    }
    if (!qc->destroyed && qc->owner)
    {
        qc->drainDeferred = true;
        qc->owner->maybeArmIdleTimer(qc->weak_from_this().lock());
    }
    return 0;
}

int Http3Client::Impl::onRecvData(nghttp3_conn *conn,
                                  std::int64_t streamId,
                                  const std::uint8_t *data,
                                  std::size_t datalen,
                                  void *connUserData,
                                  void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed || !qc->quicConn || !qc->owner)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    if (datalen > 0)
    {
        ngtcp2_conn_extend_max_stream_offset(qc->quicConn, streamId, datalen);
        ngtcp2_conn_extend_max_offset(qc->quicConn, datalen);
    }
    auto state = findStream(qc, streamId);
    if (!state || state->completed || !state->request ||
        state->request->done)
    {
        return 0;
    }
    if (!state->headersDone)
    {
        qc->owner->failStreamParseError(qc, state);
        return 0;
    }
    // HEAD responses legitimately carry no body; 204/304 forbid one. Any
    // DATA on such streams is discarded (offsets already extended above).
    if (state->request->headMethod ||
        http::statusCodeForbidsBody(state->response.statusCode))
    {
        return 0;
    }
    const std::size_t cap = qc->owner->limits_.maxBodyBytes;
    const std::size_t received = state->bodyBytesStored;
    if (received > cap || datalen > cap - received)
    {
        LOG_TRACE << "Http3Client stream " << streamId
                  << ": response body too large";
        qc->owner->failStreamParseError(qc, state);
        return 0;
    }
    state->bodyBytesStored += datalen;
    if (datalen > 0)
    {
        state->body.append(reinterpret_cast<const char *>(data), datalen);
    }
    return 0;
}

int Http3Client::Impl::onDeferredConsume(nghttp3_conn *conn,
                                         std::int64_t streamId,
                                         std::size_t consumed,
                                         void *connUserData,
                                         void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed || !qc->quicConn)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    if (consumed > 0)
    {
        ngtcp2_conn_extend_max_stream_offset(qc->quicConn, streamId, consumed);
        ngtcp2_conn_extend_max_offset(qc->quicConn, consumed);
    }
    return 0;
}

int Http3Client::Impl::onBeginHeaders(nghttp3_conn *conn,
                                      std::int64_t streamId,
                                      void *connUserData,
                                      void *streamUserData)
{
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    if (findStream(qc, streamId))
    {
        return 0;
    }
    // A stream we never submitted (server push / unknown): track it so
    // nghttp3 has a user-data pointer, then discard everything arriving
    // on it (request == nullptr checks in the other callbacks).
    auto state = std::make_shared<StreamState>();
    state->streamId = streamId;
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

int Http3Client::Impl::onRecvHeader(nghttp3_conn *conn,
                                    std::int64_t streamId,
                                    std::int32_t token,
                                    nghttp3_rcbuf *name,
                                    nghttp3_rcbuf *value,
                                    std::uint8_t flags,
                                    void *connUserData,
                                    void *streamUserData)
{
    (void)conn;
    (void)token;
    (void)flags;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed || !qc->owner)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    return qc->owner->recvHeaderImpl(qc, streamId, name, value, false);
}

int Http3Client::Impl::onEndHeaders(nghttp3_conn *conn,
                                    std::int64_t streamId,
                                    int fin,
                                    void *connUserData,
                                    void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed || !qc->owner)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    auto state = findStream(qc, streamId);
    if (!state || state->completed || !state->request)
    {
        return 0;
    }
    if (state->statusSeen &&
        http::isInterimStatusCode(state->response.statusCode))
    {
        // Informational block (e.g. 103 Early Hints): never delivered.
        // Reset the per-block assembly and keep reading the final block.
        if (fin)
        {
            qc->owner->failStreamParseError(qc, state);
            return 0;
        }
        if (++state->interimBlockCount > kMaxInterimHeaderBlocks)
        {
            qc->owner->failStreamParseError(qc, state);
            return 0;
        }
        state->response.reset();
        state->headerStorage.clear();
        state->statusSeen = false;
        state->regularHeaderSeen = false;
        state->headerCount = 0;
        state->headerBytes = 0;
        state->hasContentLength = false;
        state->contentLength = 0;
        return 0;
    }
    if (!state->statusSeen)
    {
        qc->owner->failStreamParseError(qc, state);
        return 0;
    }
    state->headersDone = true;
    if (fin)
    {
        qc->owner->finishResponse(qc, state);
    }
    return 0;
}

int Http3Client::Impl::onBeginTrailers(nghttp3_conn *conn,
                                       std::int64_t streamId,
                                       void *connUserData,
                                       void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    if (auto state = findStream(qc, streamId))
    {
        state->trailers = true;
    }
    return 0;
}

int Http3Client::Impl::onRecvTrailer(nghttp3_conn *conn,
                                     std::int64_t streamId,
                                     std::int32_t token,
                                     nghttp3_rcbuf *name,
                                     nghttp3_rcbuf *value,
                                     std::uint8_t flags,
                                     void *connUserData,
                                     void *streamUserData)
{
    (void)conn;
    (void)token;
    (void)flags;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed || !qc->owner)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    return qc->owner->recvHeaderImpl(qc, streamId, name, value, true);
}

int Http3Client::Impl::onEndTrailers(nghttp3_conn *conn,
                                     std::int64_t streamId,
                                     int fin,
                                     void *connUserData,
                                     void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed || !qc->owner)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    if (fin)
    {
        if (auto state = findStream(qc, streamId))
        {
            qc->owner->finishResponse(qc, state);
        }
    }
    return 0;
}

int Http3Client::Impl::onStopSending(nghttp3_conn *conn,
                                     std::int64_t streamId,
                                     std::uint64_t appErrorCode,
                                     void *connUserData,
                                     void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed || !qc->quicConn)
    {
        return 0;
    }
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

int Http3Client::Impl::onEndStream(nghttp3_conn *conn,
                                   std::int64_t streamId,
                                   void *connUserData,
                                   void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed || !qc->owner)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    if (auto state = findStream(qc, streamId))
    {
        qc->owner->finishResponse(qc, state);
    }
    return 0;
}

int Http3Client::Impl::onResetStream(nghttp3_conn *conn,
                                     std::int64_t streamId,
                                     std::uint64_t appErrorCode,
                                     void *connUserData,
                                     void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed || !qc->quicConn)
    {
        return 0;
    }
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

int Http3Client::Impl::onShutdown(nghttp3_conn *conn,
                                  std::int64_t id,
                                  void *connUserData)
{
    (void)conn;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed || !qc->owner)
    {
        return 0;
    }
    qc->peerGoaway = true;
    qc->peerGoawayId = id;
    LOG_TRACE << "Http3Client peer GOAWAY id=" << id;
    // Never-submitted requests are refused outright.
    qc->owner->failQueued(ClientError::kDisconnected);
    if (id != NGHTTP3_SHUTDOWN_NOTICE_PUSH_ID)
    {
        // Streams at/above the GOAWAY id were not processed by the peer.
        std::vector<std::shared_ptr<StreamState>> refused;
        for (auto &kv : qc->streams)
        {
            if (kv.first >= id && kv.second && kv.second->request &&
                !kv.second->request->done && !kv.second->completed)
            {
                refused.push_back(kv.second);
            }
        }
        for (auto &state : refused)
        {
            state->completed = true;
            qc->owner->closeStream(qc, state->streamId);
            qc->owner->completeRequest(state->request,
                                       ClientError::kDisconnected, nullptr);
        }
    }
    // Connection teardown (once allowed streams drain) is deferred to the
    // next safe drain point; we are inside nghttp3 read processing here.
    qc->drainDeferred = true;
    return 0;
}

// ---------------------------------------------------------------------------
// ngtcp2 callbacks
// ---------------------------------------------------------------------------

int Http3Client::Impl::onHandshakeCompleted(ngtcp2_conn *conn, void *userData)
{
    (void)conn;
    auto *qc = static_cast<QuicConnection *>(userData);
    if (!qc || qc->destroyed || !qc->quicConn || !qc->http3Conn ||
        qc->http3Bound || !qc->owner)
    {
        return 0;
    }
    qc->handshakeDone = true;
    std::int64_t controlId = 0;
    std::int64_t qencId = 0;
    std::int64_t qdecId = 0;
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
    qc->owner->connecting_ = false;
    // Submitting now would re-enter ngtcp2 from its read path; the queued
    // requests are drained by the flush that follows this read.
    qc->drainDeferred = true;
    return 0;
}

int Http3Client::Impl::onRecvStreamData(ngtcp2_conn *conn,
                                        std::uint32_t flags,
                                        std::int64_t streamId,
                                        std::uint64_t offset,
                                        const std::uint8_t *data,
                                        std::size_t datalen,
                                        void *userData,
                                        void *streamUserData)
{
    (void)offset;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(userData);
    if (!qc || qc->destroyed || !qc->http3Conn)
    {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    if ((flags & NGTCP2_STREAM_DATA_FLAG_EARLY) != 0)
    {
        LOG_TRACE << "Http3Client dropping early stream data on stream "
                  << streamId;
        nghttp3_conn_shutdown_stream_read(qc->http3Conn, streamId);
        return 0;
    }
    const int fin = (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0 ? 1 : 0;
    const nghttp3_ssize nread = nghttp3_conn_read_stream(
        qc->http3Conn, streamId, data, datalen, fin);
    if (nread < 0)
    {
        LOG_TRACE << "Http3Client nghttp3_conn_read_stream failed on stream "
                  << streamId << ": " << nread;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    if (nread > 0)
    {
        ngtcp2_conn_extend_max_stream_offset(
            conn, streamId, static_cast<std::uint64_t>(nread));
        ngtcp2_conn_extend_max_offset(conn,
                                      static_cast<std::uint64_t>(nread));
    }
    return 0;
}

int Http3Client::Impl::onAckedStreamDataOffset(ngtcp2_conn *conn,
                                                std::int64_t streamId,
                                                std::uint64_t offset,
                                                std::uint64_t datalen,
                                                void *userData,
                                                void *streamUserData)
{
    (void)conn;
    (void)offset;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(userData);
    if (!qc || qc->destroyed || !qc->http3Conn)
    {
        return 0;
    }
    const int rc =
        nghttp3_conn_add_ack_offset(qc->http3Conn, streamId, datalen);
    if (rc != 0 && rc != NGHTTP3_ERR_STREAM_NOT_FOUND)
    {
        LOG_TRACE << "Http3Client nghttp3_conn_add_ack_offset failed on stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

int Http3Client::Impl::onQuicStreamClose(ngtcp2_conn *conn,
                                         std::uint32_t flags,
                                         std::int64_t streamId,
                                         std::uint64_t appErrorCode,
                                         void *userData,
                                         void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(userData);
    if (!qc || qc->destroyed || !qc->http3Conn)
    {
        return 0;
    }
    const std::uint64_t code =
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

int Http3Client::Impl::onQuicStreamReset(ngtcp2_conn *conn,
                                         std::int64_t streamId,
                                         std::uint64_t finalSize,
                                         std::uint64_t appErrorCode,
                                         void *userData,
                                         void *streamUserData)
{
    (void)conn;
    (void)finalSize;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(userData);
    if (!qc || qc->destroyed || !qc->http3Conn)
    {
        return 0;
    }
    const int rc =
        nghttp3_conn_close_stream(qc->http3Conn, streamId, appErrorCode);
    if (rc != 0 && rc != NGHTTP3_ERR_STREAM_NOT_FOUND &&
        rc != NGHTTP3_ERR_H3_CLOSED_CRITICAL_STREAM)
    {
        LOG_TRACE << "Http3Client nghttp3_conn_close_stream(reset) failed on "
                     "stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

void Http3Client::Impl::onRand(std::uint8_t *dest,
                               std::size_t destlen,
                               const ngtcp2_rand_ctx *randCtx)
{
    (void)randCtx;
    if (!fillRandom(dest, destlen))
    {
        // Fail closed: the ngtcp2 rand callback cannot report failure (void
        // return) and predictable randomness would weaken QUIC key material.
        // fillRandom only fails when both getrandom(2) and /dev/urandom are
        // unavailable - an unrecoverable system state.
        LOG_FATAL << "Http3Client: entropy source unavailable; aborting";
        abort();
    }
}

int Http3Client::Impl::onGetNewConnectionId(ngtcp2_conn *conn,
                                            ngtcp2_cid *cid,
                                            std::uint8_t *token,
                                            std::size_t cidlen,
                                            void *userData)
{
    (void)conn;
    (void)userData;
    if (cid == nullptr || token == nullptr ||
        cidlen == 0 || cidlen > NGTCP2_MAX_CIDLEN)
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

int Http3Client::Impl::onRemoveConnectionId(ngtcp2_conn *conn,
                                            const ngtcp2_cid *cid,
                                            void *userData)
{
    (void)conn;
    (void)cid;
    (void)userData;
    return 0;
}

int Http3Client::Impl::onPathValidation(ngtcp2_conn *conn,
                                        std::uint32_t flags,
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

int Http3Client::Impl::onExtendMaxStreamData(ngtcp2_conn *conn,
                                             std::int64_t streamId,
                                             std::uint64_t maxData,
                                             void *userData,
                                             void *streamUserData)
{
    (void)conn;
    (void)maxData;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(userData);
    if (!qc || qc->destroyed || !qc->http3Conn)
    {
        return 0;
    }
    const int rc = nghttp3_conn_unblock_stream(qc->http3Conn, streamId);
    if (rc != 0 && rc != NGHTTP3_ERR_STREAM_NOT_FOUND)
    {
        LOG_TRACE << "Http3Client nghttp3_conn_unblock_stream failed on stream "
                  << streamId << ": " << rc;
    }
    if (qc->owner)
    {
        qc->owner->requestFlush(*qc);
    }
    return 0;
}

int Http3Client::Impl::onExtendMaxStreams(ngtcp2_conn *conn,
                                          std::uint64_t maxStreams,
                                          void *userData)
{
    (void)conn;
    (void)maxStreams;
    (void)userData;
    return 0;
}

int Http3Client::Impl::onStreamStopSending(ngtcp2_conn *conn,
                                           std::int64_t streamId,
                                           std::uint64_t appErrorCode,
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

int Http3Client::Impl::onRecvStatelessReset(ngtcp2_conn *conn,
                                            const ngtcp2_pkt_stateless_reset *sr,
                                            void *userData)
{
    (void)conn;
    (void)sr;
    (void)userData;
    return NGTCP2_ERR_CALLBACK_FAILURE;
}

ngtcp2_conn *Http3Client::Impl::getConnFromCryptoRef(
    ngtcp2_crypto_conn_ref *ref)
{
    if (ref == nullptr || ref->user_data == nullptr)
    {
        return nullptr;
    }
    auto *qc = static_cast<QuicConnection *>(ref->user_data);
    return qc ? qc->quicConn : nullptr;
}

#else

// ---------------------------------------------------------------------------
// Fallback when the engine is built without ngtcp2/nghttp3/GnuTLS
// (USE_HTTP3 undefined, e.g. non-Linux builds): connect() warns once and
// sendRequest() fails immediately with kConnectionFailed, mirroring the
// Http3Server fallback style.
// ---------------------------------------------------------------------------
struct Http3Client::Impl
{
    Impl(EventLoop *loop, const InetAddress &serverAddr, bool useTls)
        : loop_(loop), serverAddr_(serverAddr), useTls_(useTls)
    {
    }

    EventLoop *loop_{nullptr};
    InetAddress serverAddr_;
    bool useTls_{true};
    http::HttpParserLimits limits_;
    std::string certFile_;
    std::string keyFile_;
    std::string caFile_;

    void warnOnce()
    {
        static std::once_flag once;
        std::call_once(once, [this]() {
            LOG_WARN << "Http3Client[" << serverAddr_.toIpPort()
                     << "] engine compiled without USE_HTTP3 (ngtcp2/"
                        "nghttp3/GnuTLS); HTTP/3 cannot be used";
        });
    }

    void connectInLoop()
    {
        warnOnce();
    }

    void sendRequestInLoop(http::HttpClientRequest /*req*/, ResponseCallback cb)
    {
        warnOnce();
        if (cb)
        {
            cb(ClientError::kConnectionFailed, nullptr);
        }
    }

    void beginShutdown()
    {
    }
};

#endif // USE_HTTP3

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

Http3Client::Http3Client(std::shared_ptr<Impl> impl)
    : impl_(std::move(impl))
{
}

Http3Client::~Http3Client()
{
    if (impl_)
    {
        impl_->beginShutdown();
        impl_.reset();
    }
}

std::shared_ptr<Http3Client> Http3Client::create(EventLoop *loop,
                                                 const InetAddress &serverAddr,
                                                 bool useTls)
{
    return std::shared_ptr<Http3Client>(
        new Http3Client(std::make_shared<Impl>(loop, serverAddr, useTls)));
}

void Http3Client::connect()
{
    if (!impl_)
    {
        return;
    }
    EventLoop *loop = impl_->loop_;
    if (loop != nullptr && !loop->isInLoopThread())
    {
        auto self = shared_from_this();
        auto impl = impl_;
        loop->queueInLoop([self, impl]() { impl->connectInLoop(); });
        return;
    }
    impl_->connectInLoop();
}

void Http3Client::sendRequest(http::HttpClientRequest req, ResponseCallback cb)
{
    if (!impl_)
    {
        if (cb)
        {
            cb(ClientError::kConnectionFailed, nullptr);
        }
        return;
    }
    EventLoop *loop = impl_->loop_;
    if (loop != nullptr && !loop->isInLoopThread())
    {
        auto self = shared_from_this();
        auto impl = impl_;
        loop->queueInLoop(
            [self, impl, r = std::move(req), c = std::move(cb)]() mutable {
                impl->sendRequestInLoop(std::move(r), std::move(c));
            });
        return;
    }
    impl_->sendRequestInLoop(std::move(req), std::move(cb));
}

void Http3Client::setParserLimits(const http::HttpParserLimits &limits)
{
    if (impl_)
    {
        impl_->limits_ = limits;
    }
}

void Http3Client::setTlsCredentials(std::string certFile,
                                    std::string keyFile,
                                    std::string caFile)
{
    if (impl_)
    {
        impl_->certFile_ = std::move(certFile);
        impl_->keyFile_ = std::move(keyFile);
        impl_->caFile_ = std::move(caFile);
    }
}

} // namespace http3
} // namespace ultrantor
