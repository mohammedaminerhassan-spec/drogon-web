#include "Http3Server.h"

// ---------------------------------------------------------------------------
// HTTP/3 server engine. The ngtcp2/nghttp3 plumbing (crypto callbacks,
// connection setup/close, stream callbacks, settings, GOAWAY, UDP
// demultiplexing by connection ID) follows the original drogon-side
// engine; the drogon internals (HttpRequestImpl, HttpResponseImpl,
// HttpAppFrameworkImpl, HttpServer forwarders, ResponseStream) are
// replaced by the ultrantor wire types:
//
//  * request  -> http::HttpRequestView assembled from the HEADERS block
//                and the DATA frames of one stream.
//  * response -> http::HttpResponseWriter serializes the HTTP/1.1 shape
//                into a per-stream MsgBuffer; the completion hook parses
//                that buffer back into h3 HEADERS + DATA on the loop
//                thread (mirroring ultrantor/http2/Http2Server.cc).
//
// Threading: all ngtcp2/nghttp3 state is loop-thread only. Handler
// completions may fire on any thread and are posted back to the loop.
// ---------------------------------------------------------------------------

#include <ultrantor/utils/Logger.h>
#include <mutex>

#ifdef USE_HTTP3

#include <ultrantor/net/Channel.h>
#include <ultrantor/net/EventLoop.h>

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
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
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
constexpr std::size_t kRecvBufSize = 64 * 1024;
constexpr std::size_t kPacketBufSize = 2048;
constexpr std::size_t kMaxTxUdpPayloadSize = 1452;
constexpr std::uint64_t kInitialMaxStreamData = 1ull << 20;
constexpr std::uint64_t kInitialMaxData = 16ull << 20;
constexpr std::size_t kMaxPendingBytesPerConn = 1u << 20;
constexpr int kMaxPacketsPerPump = 256;
constexpr std::size_t kIoChunkSize = 64 * 1024;
constexpr std::size_t kDefaultMaxConnections = 1024;
constexpr std::uint32_t kMaxConcurrentStreams = 100;
constexpr std::uint64_t kIdleTimeoutSec = 60;
// Retained request-body bytes per connection are capped at this total
// (all streams combined), mirroring the original engine's ceiling.
constexpr std::size_t kAggregateBodyCapBytes = 16u * 1024 * 1024;
constexpr std::string_view kHttp3Version{"HTTP/3"};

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

// ---- small parsing helpers (mirroring the HTTP/2 sibling) -----------------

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

bool parseHex(std::string_view sv, std::size_t &out) noexcept
{
    if (sv.empty())
    {
        return false;
    }
    for (const unsigned char c : sv)
    {
        const bool isHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                           (c >= 'A' && c <= 'F');
        if (!isHex)
        {
            return false;
        }
    }
    std::uint64_t value = 0;
    const auto res =
        std::from_chars(sv.data(), sv.data() + sv.size(), value, 16);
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
// rejecting so a single bad header cannot break the whole response.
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

// Connection-specific fields are forbidden in HTTP/3 (RFC 9114 4.2).
bool isConnectionSpecificHeader(std::string_view lowerName) noexcept
{
    return lowerName == "connection" || lowerName == "keep-alive" ||
           lowerName == "proxy-connection" ||
           lowerName == "proxy-authorization" ||
           lowerName == "transfer-encoding" || lowerName == "upgrade" ||
           lowerName == "te" || lowerName == "host";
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

bool isValidFieldValue(std::string_view value) noexcept
{
    for (const unsigned char c : value)
    {
        if (c == '\r' || c == '\n' || c == '\0')
        {
            return false;
        }
    }
    return true;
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

bool containsTokenCi(std::string_view list, std::string_view token) noexcept
{
    std::size_t pos = 0;
    while (pos <= list.size())
    {
        const std::size_t comma = list.find(',', pos);
        const std::size_t end =
            comma == std::string_view::npos ? list.size() : comma;
        std::string_view item = list.substr(pos, end - pos);
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t'))
        {
            item.remove_prefix(1);
        }
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
        {
            item.remove_suffix(1);
        }
        if (http::iequalsAscii(item, token))
        {
            return true;
        }
        if (comma == std::string_view::npos)
        {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

// "HTTP/1.1 200 OK" -> 200. The reason phrase is optional.
bool parseStatusLine(std::string_view line, int &statusOut) noexcept
{
    if (line.size() < 12 || line.substr(0, 5) != "HTTP/")
    {
        return false;
    }
    const std::size_t sp = line.find(' ');
    if (sp == std::string_view::npos)
    {
        return false;
    }
    const std::size_t sp2 = line.find(' ', sp + 1);
    const std::string_view code = line.substr(
        sp + 1,
        (sp2 == std::string_view::npos ? line.size() : sp2) - sp - 1);
    int value = 0;
    const auto res =
        std::from_chars(code.data(), code.data() + code.size(), value, 10);
    if (res.ec != std::errc{} || res.ptr != code.data() + code.size())
    {
        return false;
    }
    if (value < 100 || value > 999)
    {
        return false;
    }
    statusOut = value;
    return true;
}

// Splits what follows the status line into the header block and the body.
// The writer terminates its header block with an empty line, but raw /
// pass-through responses may append the body directly after the status
// line, so a missing terminator is resolved by treating the first line
// that is not "name: value" as the start of the body.
void splitSerializedResponse(std::string_view afterLine,
                             std::string_view &headerBlock,
                             std::string_view &bodyView)
{
    headerBlock = {};
    bodyView = {};
    if (afterLine.substr(0, 2) == "\r\n")
    {
        bodyView = afterLine.substr(2);
        return;
    }
    const std::size_t term = afterLine.find("\r\n\r\n");
    if (term != std::string_view::npos)
    {
        headerBlock = afterLine.substr(0, term);
        bodyView = afterLine.substr(term + 4);
        return;
    }
    std::size_t pos = 0;
    while (pos < afterLine.size())
    {
        const std::size_t eol = afterLine.find("\r\n", pos);
        const std::size_t end =
            eol == std::string_view::npos ? afterLine.size() : eol;
        const std::string_view line = afterLine.substr(pos, end - pos);
        if (line.find(':') == std::string_view::npos)
        {
            headerBlock = afterLine.substr(0, pos);
            bodyView = afterLine.substr(pos);
            return;
        }
        if (eol == std::string_view::npos)
        {
            break;
        }
        pos = eol + 2;
    }
    headerBlock = afterLine;
}

// Splits a "Name: value\r\n" block into trimmed views (no copy: views point
// into the writer buffer, which outlives the submit call).
void parseHeaderLines(
    std::string_view block,
    std::vector<std::pair<std::string_view, std::string_view>> &out)
{
    std::size_t pos = 0;
    while (pos < block.size())
    {
        const std::size_t eol = block.find("\r\n", pos);
        const std::size_t end =
            eol == std::string_view::npos ? block.size() : eol;
        const std::string_view line = block.substr(pos, end - pos);
        pos = eol == std::string_view::npos ? block.size() : eol + 2;
        if (line.empty())
        {
            continue;
        }
        if (line.front() == ' ' || line.front() == '\t')
        {
            // Obsolete line folding: ignore the continuation.
            continue;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0)
        {
            continue;
        }
        std::string_view value = line.substr(colon + 1);
        while (!value.empty() &&
               (value.front() == ' ' || value.front() == '\t'))
        {
            value.remove_prefix(1);
        }
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
        {
            value.remove_suffix(1);
        }
        out.emplace_back(line.substr(0, colon), value);
    }
}

// Builds nghttp3_nv entries referencing `fields` storage. The caller must
// keep `fields` untouched until the submit call returns.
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

// Decodes an HTTP/1.1 chunked body (the writer's chunked streaming mode)
// into a plain payload for the DATA reader.
bool decodeChunkedBody(std::string_view raw, std::string &out)
{
    std::size_t pos = 0;
    while (true)
    {
        const std::size_t lineEnd = raw.find("\r\n", pos);
        if (lineEnd == std::string_view::npos)
        {
            return false;
        }
        std::string_view sizeLine = raw.substr(pos, lineEnd - pos);
        const std::size_t semi = sizeLine.find(';');
        if (semi != std::string_view::npos)
        {
            sizeLine = sizeLine.substr(0, semi);
        }
        while (!sizeLine.empty() &&
               (sizeLine.back() == ' ' || sizeLine.back() == '\t'))
        {
            sizeLine.remove_suffix(1);
        }
        std::size_t chunkSize = 0;
        if (!parseHex(sizeLine, chunkSize))
        {
            return false;
        }
        pos = lineEnd + 2;
        if (chunkSize == 0)
        {
            // Last chunk; trailers (if any) are ignored.
            return true;
        }
        if (chunkSize > raw.size() - pos)
        {
            return false;
        }
        out.append(raw.data() + pos, chunkSize);
        pos += chunkSize;
        if (raw.size() - pos < 2 || raw.substr(pos, 2) != "\r\n")
        {
            return false;
        }
        pos += 2;
    }
}

http::HttpMethod httpMethodFromString(std::string_view method) noexcept
{
    if (method == "GET")
    {
        return http::HttpMethod::kGet;
    }
    if (method == "POST")
    {
        return http::HttpMethod::kPost;
    }
    if (method == "PUT")
    {
        return http::HttpMethod::kPut;
    }
    if (method == "DELETE")
    {
        return http::HttpMethod::kDelete;
    }
    if (method == "HEAD")
    {
        return http::HttpMethod::kHead;
    }
    if (method == "OPTIONS")
    {
        return http::HttpMethod::kOptions;
    }
    if (method == "PATCH")
    {
        return http::HttpMethod::kPatch;
    }
    if (method == "CONNECT")
    {
        return http::HttpMethod::kConnect;
    }
    if (method == "TRACE")
    {
        return http::HttpMethod::kTrace;
    }
    return http::HttpMethod::kUnknown;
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
// Response holder: everything nghttp3 needs to turn the writer's
// serialized buffer into DATA frames. The header arena + nvs keep the
// :status / field bytes alive until nghttp3 has encoded them; file-mode
// chunks are retained until the corresponding bytes are acked.
// ---------------------------------------------------------------------------
struct ResponseHolder
{
    // Serialized HTTP/1.1-shaped response plus its writer. Both are kept
    // alive here so bodyView below never dangles.
    std::shared_ptr<MsgBuffer> buf;
    std::shared_ptr<http::HttpResponseWriter> writer;

    std::string bodyDecoded;
    std::string_view bodyView;
    std::size_t offset{0};

    // Send-file streams (writer->hasSendFile()): bytes are read into
    // retained chunks because nghttp3 may reference a vec until the
    // matching ack arrives (ackedStreamData retires them).
    std::ifstream file;
    std::uint64_t remaining{0};
    bool fileMode{false};
    std::deque<std::string> retainedChunks;
    std::uint64_t offeredBytes{0};
    std::uint64_t ackedBytes{0};
    std::uint64_t retiredBytes{0};

    std::string headerArena;
    std::vector<nghttp3_nv> nvs;
};

// ---------------------------------------------------------------------------
// Per-stream state
// ---------------------------------------------------------------------------
struct StreamState
{
    std::int64_t streamId{0};

    // Request assembly.
    bool headersDone{false};
    bool trailers{false};
    bool dispatched{false};
    bool responded{false};
    bool isHead{false};
    bool methodSeen{false};
    bool pathSeen{false};
    bool authoritySeen{false};
    bool schemeSeen{false};
    bool regularHeaderSeen{false};
    bool continueSent{false};
    bool badRequest{false};
    bool discardBody{false};
    int errorStatus{400};
    std::size_t headerCount{0};
    std::size_t headerBytes{0};
    std::size_t bodyBytesStored{0};
    bool hasContentLength{false};
    std::size_t contentLength{0};

    // All storage the HttpRequestView views point into. headerStorage is
    // a deque so growing it never invalidates earlier name/value strings.
    std::string method;
    std::string target;
    std::deque<std::pair<std::string, std::string>> headerStorage;
    std::string body;
    http::HttpRequestView request;

    // Response assembly. The writer serializes the HTTP/1.1 shape into
    // responseBuf; the completion hook parses it back into h3 frames.
    std::shared_ptr<MsgBuffer> responseBuf;
    std::shared_ptr<http::HttpResponseWriter> writer;
    std::shared_ptr<ResponseHolder> dataHolder;
};

// ---------------------------------------------------------------------------
// One QUIC connection: ngtcp2 + nghttp3 state, all loop-affine.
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
    Http3Server::Impl *owner{nullptr};
    EventLoop *loop{nullptr};
    InetAddress listenAddr;

    gnutls_session_t tlsSession{nullptr};
    ngtcp2_crypto_conn_ref cryptoRef{};
    ngtcp2_path_storage pathStorage{};
    unsigned char peerRaw[sizeof(struct sockaddr_storage)]{};
    unsigned int peerRawLen{0};
    InetAddress peerAddr;
    bool peerSet{false};

    std::string scidKey;
    std::string clientDcidKey;

    std::array<unsigned char, kPacketBufSize> packetBuf{};
    std::deque<PendingDatagram> pendingOut;
    std::size_t pendingBytes{0};

    std::uint64_t createdNs{0};
    bool handshakeDone{false};
    bool http3Bound{false};
    bool pumping{false};
    bool writePending{false};
    bool inRead{false};
    bool destroyed{false};
    bool fatalPending{false};
    bool wantPumpOnDrain{false};
    bool peerGoaway{false};
    std::int64_t peerGoawayId{0};
    bool closeWhenStreamsDone{false};

    std::uint64_t expiryGeneration{0};
    std::uint64_t scheduledExpiryNs{0};
    TimerId expiryTimer{InvalidTimerId};
    bool expiryArmed{false};

    std::size_t aggregateBodyBytes{0};
    std::size_t aggregateCapBytes{0};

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

void setBadRequest(const std::shared_ptr<StreamState> &state, int status)
{
    if (state && !state->badRequest)
    {
        state->badRequest = true;
        state->errorStatus = status;
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Server implementation. All members are loop-thread only except the
// configuration stored by setHandler()/setParserLimits()/enableTls(),
// which the loop thread reads at dispatch/handshake time.
// ---------------------------------------------------------------------------
struct Http3Server::Impl : public std::enable_shared_from_this<Impl>
{
    Impl(EventLoop *loop, const InetAddress &listenAddr, std::string name)
        : loop_(loop), listenAddr_(listenAddr), name_(std::move(name))
    {
    }

    // Configuration (set before start(); see header notes).
    EventLoop *loop_{nullptr};
    InetAddress listenAddr_;
    std::string name_;
    RequestHandler handler_;
    http::HttpParserLimits limits_;
    std::string certFile_;
    std::string keyFile_;

    // Runtime state (loop thread only).
    int udpFd_{-1};
    std::unique_ptr<Channel> udpChannel_;
    std::unordered_map<std::string, std::shared_ptr<QuicConnection>>
        connsByScid_;
    std::unordered_map<std::string, std::weak_ptr<QuicConnection>>
        connsByClientDcid_;
    std::vector<unsigned char> recvBuf_;
    unsigned char localAddrBuf_[128]{};
    unsigned int localAddrLen_{0};
    void *tlsCredentials_{nullptr};
    std::size_t totalPendingBytes_{0};
    bool started_{false};

    void start();
    void stop();
    bool loadTlsCredentials();
    void freeTlsCredentials();

    void onUdpReadable();
    void onUdpWritable();
    bool handleIncomingDatagram(const unsigned char *senderAddr,
                                unsigned int senderAddrLen,
                                std::uint32_t ecn,
                                const unsigned char *data,
                                std::size_t datalen);
    std::shared_ptr<QuicConnection> createConnection(
        const unsigned char *senderAddr,
        unsigned int senderAddrLen,
        const unsigned char *pkt,
        std::size_t pktlen);
    void destroyConnection(const std::shared_ptr<QuicConnection> &conn);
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

    void finishStream(QuicConnection &conn,
                      const std::shared_ptr<StreamState> &state);
    void respondError(QuicConnection &conn,
                      const std::shared_ptr<StreamState> &state,
                      int status);
    void dispatchRequest(QuicConnection &conn,
                         const std::shared_ptr<StreamState> &state);
    void installCompletionHook(
        const std::shared_ptr<QuicConnection> &conn,
        const std::shared_ptr<StreamState> &state);
    void flushStreamResponse(const std::shared_ptr<QuicConnection> &conn,
                             std::int64_t streamId);
    void appendPassThroughHeaders(
        std::string_view headerBlock,
        std::vector<std::pair<std::string, std::string>> &fields);
    void openResponseFile(const std::shared_ptr<StreamState> &state);
    void applyPseudoHeader(const std::shared_ptr<StreamState> &state,
                           std::string_view name,
                           std::string_view value);
    int recvHeaderImpl(QuicConnection *qc,
                       std::int64_t streamId,
                       nghttp3_rcbuf *name,
                       nghttp3_rcbuf *value,
                       bool isTrailer);
    void buildResponseNvs(
        ResponseHolder &holder,
        std::vector<std::pair<std::string, std::string>> &fields);

    // nghttp3 stream callbacks.
    static nghttp3_ssize readResponseData(nghttp3_conn *conn,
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
    static int onStreamOpen(ngtcp2_conn *conn,
                            std::int64_t streamId,
                            void *userData);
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
// Lifecycle: UDP socket, GnuTLS credentials, per-connection teardown
// ---------------------------------------------------------------------------

void Http3Server::Impl::freeTlsCredentials()
{
    if (tlsCredentials_ != nullptr)
    {
        gnutls_certificate_free_credentials(
            static_cast<gnutls_certificate_credentials_t>(tlsCredentials_));
        tlsCredentials_ = nullptr;
    }
}

bool Http3Server::Impl::loadTlsCredentials()
{
    freeTlsCredentials();
    if (certFile_.empty() || keyFile_.empty())
    {
        return false;
    }
    static std::once_flag gnutlsOnce;
    std::call_once(gnutlsOnce, []() {
        const int rc = gnutls_global_init();
        if (rc < 0)
        {
            LOG_ERROR << "Http3Server gnutls_global_init failed: " << rc;
        }
    });
    gnutls_certificate_credentials_t cred = nullptr;
    int rc = gnutls_certificate_allocate_credentials(&cred);
    if (rc >= 0 && cred != nullptr)
    {
        rc = gnutls_certificate_set_x509_key_file(
            cred, certFile_.c_str(), keyFile_.c_str(), GNUTLS_X509_FMT_PEM);
    }
    if (rc < 0 || cred == nullptr)
    {
        LOG_ERROR << "Http3Server[" << name_
                  << "] loading cert/key failed: " << rc;
        if (cred != nullptr)
        {
            gnutls_certificate_free_credentials(cred);
        }
        return false;
    }
    tlsCredentials_ = cred;
    return true;
}

void Http3Server::Impl::start()
{
    if (started_)
    {
        return;
    }
#if defined(__linux__)
    if (loop_ == nullptr)
    {
        LOG_ERROR << "Http3Server[" << name_
                  << "] start() requires a non-null event loop";
        return;
    }
    const int family = listenAddr_.isIpV6() ? AF_INET6 : AF_INET;
    udpFd_ = ::socket(family,
                      SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                      IPPROTO_UDP);
    if (udpFd_ < 0)
    {
        LOG_ERROR << "Http3Server[" << name_ << "] socket(UDP) failed: "
                  << std::strerror(errno);
        return;
    }
    int one = 1;
    ::setsockopt(udpFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    ::setsockopt(udpFd_, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
    ::setsockopt(udpFd_, IPPROTO_IP, IP_RECVTOS, &one, sizeof(one));
#ifdef IPV6_RECVTCLASS
    ::setsockopt(udpFd_, IPPROTO_IPV6, IPV6_RECVTCLASS, &one, sizeof(one));
#endif
#ifdef IPV6_RECVPKTINFO
    ::setsockopt(udpFd_, IPPROTO_IPV6, IPV6_RECVPKTINFO, &one, sizeof(one));
#endif
    const socklen_t addrLen =
        listenAddr_.isIpV6()
            ? static_cast<socklen_t>(sizeof(struct sockaddr_in6))
            : static_cast<socklen_t>(sizeof(struct sockaddr_in));
    if (::bind(udpFd_, listenAddr_.getSockAddr(), addrLen) < 0)
    {
        LOG_ERROR << "Http3Server[" << name_ << "] bind(UDP) failed: "
                  << std::strerror(errno);
        ::close(udpFd_);
        udpFd_ = -1;
        return;
    }

    // Refresh the local address from the bound socket so an ephemeral
    // port (listenAddr port 0) is reflected in address() and in the
    // QUIC path's local endpoint.
    {
        struct sockaddr_storage bound{};
        socklen_t boundLen = static_cast<socklen_t>(sizeof(bound));
        if (::getsockname(udpFd_,
                          reinterpret_cast<struct sockaddr *>(&bound),
                          &boundLen) == 0 &&
            boundLen > 0)
        {
            std::memset(localAddrBuf_, 0, sizeof(localAddrBuf_));
            std::memcpy(localAddrBuf_, &bound,
                        (std::min)(static_cast<std::size_t>(boundLen),
                                   sizeof(localAddrBuf_)));
            localAddrLen_ = static_cast<unsigned int>(boundLen);
            if (bound.ss_family == AF_INET &&
                boundLen >= sizeof(struct sockaddr_in))
            {
                listenAddr_ = InetAddress(
                    *reinterpret_cast<const struct sockaddr_in *>(&bound));
            }
            else if (bound.ss_family == AF_INET6 &&
                     boundLen >= sizeof(struct sockaddr_in6))
            {
                listenAddr_ = InetAddress(
                    *reinterpret_cast<const struct sockaddr_in6 *>(&bound));
            }
        }
        else
        {
            std::memset(localAddrBuf_, 0, sizeof(localAddrBuf_));
            std::memcpy(localAddrBuf_, listenAddr_.getSockAddr(), addrLen);
            localAddrLen_ = static_cast<unsigned int>(addrLen);
        }
    }

    recvBuf_.assign(kRecvBufSize, 0);
    if (certFile_.empty() || keyFile_.empty())
    {
        LOG_ERROR << "Http3Server[" << name_
                  << "] no certFile/keyFile configured (enableTls); QUIC "
                     "handshakes will be rejected";
    }
    else if (!loadTlsCredentials())
    {
        LOG_ERROR << "Http3Server[" << name_
                  << "] TLS credentials unavailable; QUIC handshakes will "
                     "be rejected";
    }

    udpChannel_ = std::make_unique<Channel>(loop_, udpFd_);
    udpChannel_->setReadCallback([this]() { onUdpReadable(); });
    udpChannel_->setWriteCallback([this]() { onUdpWritable(); });
    udpChannel_->enableReading();
    started_ = true;
    LOG_TRACE << "Http3Server[" << name_ << "] listening UDP on "
              << listenAddr_.toIpPort();
#else
    LOG_ERROR << "Http3Server[" << name_
              << "] requires Linux; not started";
#endif
}

void Http3Server::Impl::stop()
{
    if (!started_)
    {
        return;
    }
    started_ = false;
    std::vector<std::shared_ptr<QuicConnection>> conns;
    conns.reserve(connsByScid_.size());
    for (auto &kv : connsByScid_)
    {
        conns.push_back(kv.second);
    }
    for (auto &conn : conns)
    {
        if (conn->destroyed)
        {
            continue;
        }
        if (conn->http3Conn)
        {
            int rc = nghttp3_conn_submit_shutdown_notice(conn->http3Conn);
            if (rc != 0)
            {
                LOG_TRACE << "Http3Server[" << name_
                          << "] submit_shutdown_notice failed: " << rc;
            }
            rc = nghttp3_conn_shutdown(conn->http3Conn);
            if (rc != 0)
            {
                LOG_TRACE << "Http3Server[" << name_
                          << "] nghttp3_conn_shutdown failed: " << rc;
            }
            (void)pumpConnection(*conn);
        }
        if (conn->quicConn)
        {
            ngtcp2_connection_close_error ccerr{};
            ngtcp2_connection_close_error_default(&ccerr);
            ngtcp2_connection_close_error_set_application_error(
                &ccerr, NGHTTP3_H3_NO_ERROR, nullptr, 0);
            ngtcp2_path_storage ps{};
            ngtcp2_path_storage_init(
                &ps,
                reinterpret_cast<const struct sockaddr *>(localAddrBuf_),
                static_cast<ngtcp2_socklen>(localAddrLen_),
                reinterpret_cast<const struct sockaddr *>(conn->peerRaw),
                static_cast<ngtcp2_socklen>(conn->peerRawLen), nullptr);
            ngtcp2_pkt_info pi{};
            const ngtcp2_ssize nwritten = ngtcp2_conn_write_connection_close(
                conn->quicConn, &ps.path, &pi, conn->packetBuf.data(),
                conn->packetBuf.size(), &ccerr, nowNs());
            if (nwritten > 0)
            {
                (void)sendOrQueueDatagram(
                    *conn, conn->packetBuf.data(),
                    static_cast<std::size_t>(nwritten), pi.ecn);
            }
        }
        destroyConnection(conn);
    }
    connsByScid_.clear();
    connsByClientDcid_.clear();
    totalPendingBytes_ = 0;

    if (udpChannel_)
    {
        udpChannel_->disableAll();
        udpChannel_->remove();
        udpChannel_.reset();
    }
#if defined(__linux__)
    if (udpFd_ >= 0)
    {
        ::close(udpFd_);
        udpFd_ = -1;
    }
#endif
    freeTlsCredentials();
}

void Http3Server::Impl::destroyConnection(
    const std::shared_ptr<QuicConnection> &conn)
{
    if (!conn || conn->destroyed)
    {
        return;
    }
    conn->destroyed = true;

    if (loop_ != nullptr && conn->expiryArmed)
    {
        loop_->invalidateTimer(conn->expiryTimer);
        conn->expiryArmed = false;
        conn->expiryTimer = InvalidTimerId;
    }
    ++conn->expiryGeneration;

    if (!conn->scidKey.empty())
    {
        auto it = connsByScid_.find(conn->scidKey);
        if (it != connsByScid_.end() && it->second == conn)
        {
            connsByScid_.erase(it);
        }
    }
    if (!conn->clientDcidKey.empty())
    {
        auto it = connsByClientDcid_.find(conn->clientDcidKey);
        if (it != connsByClientDcid_.end())
        {
            if (auto locked = it->second.lock(); locked == conn)
            {
                connsByClientDcid_.erase(it);
            }
        }
    }

    totalPendingBytes_ =
        totalPendingBytes_ >= conn->pendingBytes
            ? totalPendingBytes_ - conn->pendingBytes
            : 0;
    conn->pendingBytes = 0;
    conn->pendingOut.clear();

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
}

std::shared_ptr<QuicConnection> Http3Server::Impl::createConnection(
    const unsigned char *senderAddr,
    unsigned int senderAddrLen,
    const unsigned char *pkt,
    std::size_t pktlen)
{
#if !defined(__linux__)
    (void)senderAddr;
    (void)senderAddrLen;
    (void)pkt;
    (void)pktlen;
    return nullptr;
#else
    if (tlsCredentials_ == nullptr)
    {
        LOG_TRACE << "Http3Server[" << name_
                  << "] dropping Initial: no TLS credentials";
        return nullptr;
    }
    if (connsByScid_.size() >= kDefaultMaxConnections)
    {
        LOG_TRACE << "Http3Server[" << name_
                  << "] dropping Initial: connection cap reached";
        return nullptr;
    }

    ngtcp2_pkt_hd hd{};
    const int acceptRc = ngtcp2_accept(&hd, pkt, pktlen);
    if (acceptRc < 0 && acceptRc != NGTCP2_ERR_RETRY)
    {
        LOG_TRACE << "Http3Server[" << name_
                  << "] ngtcp2_accept rejected packet: " << acceptRc;
        return nullptr;
    }
    ngtcp2_cid serverCid{};
    std::string scidKey;
    bool unique = false;
    for (int attempt = 0; attempt < 4 && !unique; ++attempt)
    {
        if (!fillRandom(serverCid.data, kScidLen))
        {
            LOG_ERROR << "Http3Server[" << name_
                      << "] entropy failure generating SCID";
            return nullptr;
        }
        serverCid.datalen = kScidLen;
        scidKey.assign(reinterpret_cast<const char *>(serverCid.data),
                       kScidLen);
        unique = connsByScid_.find(scidKey) == connsByScid_.end();
    }
    if (!unique)
    {
        LOG_ERROR << "Http3Server[" << name_
                  << "] could not generate a unique SCID";
        return nullptr;
    }

    auto conn = std::make_shared<QuicConnection>();
    conn->owner = this;
    conn->loop = loop_;
    conn->listenAddr = listenAddr_;
    conn->createdNs = nowNs();
    conn->scidKey = scidKey;
    conn->clientDcidKey.assign(
        reinterpret_cast<const char *>(hd.dcid.data), hd.dcid.datalen);
    if (senderAddrLen > sizeof(conn->peerRaw))
    {
        return nullptr;
    }
    std::memcpy(conn->peerRaw, senderAddr, senderAddrLen);
    conn->peerRawLen = senderAddrLen;
    {
        const auto *sa =
            reinterpret_cast<const struct sockaddr *>(senderAddr);
        if (sa->sa_family == AF_INET && senderAddrLen >= sizeof(sockaddr_in))
        {
            conn->peerAddr = InetAddress(
                *reinterpret_cast<const struct sockaddr_in *>(sa));
            conn->peerSet = true;
        }
        else if (sa->sa_family == AF_INET6 &&
                 senderAddrLen >= sizeof(sockaddr_in6))
        {
            conn->peerAddr = InetAddress(
                *reinterpret_cast<const struct sockaddr_in6 *>(sa));
            conn->peerSet = true;
        }
    }
    conn->cryptoRef.get_conn = &Impl::getConnFromCryptoRef;
    conn->cryptoRef.user_data = conn.get();

    gnutls_session_t tls = nullptr;
    int rc = gnutls_init(&tls, GNUTLS_SERVER);
    if (rc < 0 || tls == nullptr)
    {
        LOG_ERROR << "Http3Server[" << name_
                  << "] gnutls_init failed: " << rc;
        return nullptr;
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
        LOG_ERROR << "Http3Server[" << name_
                  << "] setting TLS priority failed: " << rc;
        gnutls_deinit(tls);
        conn->tlsSession = nullptr;
        return nullptr;
    }
    {
        gnutls_datum_t alpn{};
        alpn.data = reinterpret_cast<unsigned char *>(
            const_cast<char *>(NGHTTP3_ALPN_H3));
        alpn.size = 3;
        rc = gnutls_alpn_set_protocols(tls, &alpn, 1,
                                       GNUTLS_ALPN_MANDATORY);
        if (rc < 0)
        {
            LOG_ERROR << "Http3Server[" << name_
                      << "] setting ALPN failed: " << rc;
            gnutls_deinit(tls);
            conn->tlsSession = nullptr;
            return nullptr;
        }
    }
    rc = gnutls_credentials_set(
        tls, GNUTLS_CRD_CERTIFICATE,
        static_cast<gnutls_certificate_credentials_t>(tlsCredentials_));
    if (rc < 0)
    {
        LOG_ERROR << "Http3Server[" << name_
                  << "] setting credentials failed: " << rc;
        gnutls_deinit(tls);
        conn->tlsSession = nullptr;
        return nullptr;
    }
    rc = ngtcp2_crypto_gnutls_configure_server_session(tls);
    if (rc != 0)
    {
        LOG_ERROR << "Http3Server[" << name_
                  << "] configuring GnuTLS QUIC session failed: " << rc;
        gnutls_deinit(tls);
        conn->tlsSession = nullptr;
        return nullptr;
    }

    ngtcp2_path_storage_init(
        &conn->pathStorage,
        reinterpret_cast<const struct sockaddr *>(localAddrBuf_),
        static_cast<ngtcp2_socklen>(localAddrLen_),
        reinterpret_cast<const struct sockaddr *>(conn->peerRaw),
        static_cast<ngtcp2_socklen>(conn->peerRawLen), nullptr);

    ngtcp2_callbacks callbacks{};
    callbacks.client_initial = nullptr;
    callbacks.recv_client_initial = &ngtcp2_crypto_recv_client_initial_cb;
    callbacks.recv_crypto_data = &ngtcp2_crypto_recv_crypto_data_cb;
    callbacks.handshake_completed = &Impl::onHandshakeCompleted;
    callbacks.recv_version_negotiation = nullptr;
    callbacks.encrypt = &ngtcp2_crypto_encrypt_cb;
    callbacks.decrypt = &ngtcp2_crypto_decrypt_cb;
    callbacks.hp_mask = &ngtcp2_crypto_hp_mask_cb;
    callbacks.recv_stream_data = &Impl::onRecvStreamData;
    callbacks.acked_stream_data_offset = &Impl::onAckedStreamDataOffset;
    callbacks.stream_open = &Impl::onStreamOpen;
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
    settings.initial_ts = conn->createdNs;
    settings.max_tx_udp_payload_size = kMaxTxUdpPayloadSize;
    settings.handshake_timeout = NGTCP2_DEFAULT_HANDSHAKE_TIMEOUT;
    settings.no_pmtud = 0;

    {
        const std::size_t maxBody = limits_.maxBodyBytes;
        std::size_t aggregate = maxBody;
        if (maxBody > 0 &&
            maxBody <= (std::numeric_limits<std::size_t>::max)() /
                           kMaxConcurrentStreams)
        {
            aggregate = maxBody * kMaxConcurrentStreams;
        }
        else if (maxBody > 0)
        {
            aggregate = (std::numeric_limits<std::size_t>::max)();
        }
        conn->aggregateCapBytes =
            (std::min)(aggregate, kAggregateBodyCapBytes);
    }

    ngtcp2_transport_params params{};
    ngtcp2_transport_params_default(&params);
    params.original_dcid = hd.dcid;
    params.initial_max_stream_data_bidi_local = kInitialMaxStreamData;
    params.initial_max_stream_data_bidi_remote = kInitialMaxStreamData;
    params.initial_max_stream_data_uni = kInitialMaxStreamData;
    params.initial_max_data = kInitialMaxData;
    params.initial_max_streams_bidi = kMaxConcurrentStreams;
    params.initial_max_streams_uni = 4;
    params.max_idle_timeout =
        static_cast<ngtcp2_duration>(kIdleTimeoutSec) *
        static_cast<ngtcp2_duration>(NGTCP2_SECONDS);
    params.max_datagram_frame_size = 0;
    params.disable_active_migration = 1;
    params.active_connection_id_limit = 4;

    ngtcp2_cid clientCid = hd.dcid;
    rc = ngtcp2_conn_server_new(&conn->quicConn, &clientCid, &serverCid,
                                &conn->pathStorage.path, hd.version,
                                &callbacks, &settings, &params, nullptr,
                                conn.get());
    if (rc != 0 || conn->quicConn == nullptr)
    {
        LOG_ERROR << "Http3Server[" << name_
                  << "] ngtcp2_conn_server_new failed: " << rc;
        gnutls_deinit(tls);
        conn->tlsSession = nullptr;
        conn->quicConn = nullptr;
        return nullptr;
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

    rc = nghttp3_conn_server_new(&conn->http3Conn, &h3callbacks, &h3settings,
                                 nullptr, conn.get());
    if (rc != 0 || conn->http3Conn == nullptr)
    {
        LOG_ERROR << "Http3Server[" << name_
                  << "] nghttp3_conn_server_new failed: " << rc;
        ngtcp2_conn_del(conn->quicConn);
        conn->quicConn = nullptr;
        gnutls_deinit(tls);
        conn->tlsSession = nullptr;
        conn->http3Conn = nullptr;
        return nullptr;
    }
    nghttp3_conn_set_max_client_streams_bidi(conn->http3Conn,
                                             kMaxConcurrentStreams);
    nghttp3_conn_set_max_concurrent_streams(conn->http3Conn,
                                            kMaxConcurrentStreams);

    connsByScid_.emplace(conn->scidKey, conn);
    if (!conn->clientDcidKey.empty() &&
        conn->clientDcidKey != conn->scidKey)
    {
        connsByClientDcid_.emplace(conn->clientDcidKey,
                                   std::weak_ptr<QuicConnection>(conn));
    }
    return conn;
#endif
}

// ---------------------------------------------------------------------------
// UDP demultiplexing and the ngtcp2 write pump
// ---------------------------------------------------------------------------

bool Http3Server::Impl::handleIncomingDatagram(const unsigned char *senderAddr,
                                               unsigned int senderAddrLen,
                                               std::uint32_t ecn,
                                               const unsigned char *data,
                                               std::size_t datalen)
{
#if !defined(__linux__)
    (void)senderAddr;
    (void)senderAddrLen;
    (void)ecn;
    (void)data;
    (void)datalen;
    return false;
#else
    if (data == nullptr || datalen == 0 || senderAddrLen == 0)
    {
        return false;
    }
    const std::uint64_t ts = nowNs();
    ngtcp2_version_cid vc{};
    const int rc = ngtcp2_pkt_decode_version_cid(
        &vc, data, datalen, kScidLen);
    if (rc == NGTCP2_ERR_VERSION_NEGOTIATION)
    {
        if (vc.version == 0 || vc.dcid == nullptr || vc.scid == nullptr)
        {
            return false;
        }
        unsigned char buf[1200]{};
        unsigned char rnd = 0;
        (void)fillRandom(&rnd, 1);
        static constexpr std::uint32_t kVersions[] = {NGTCP2_PROTO_VER_V1};
        const ngtcp2_ssize nwritten = ngtcp2_pkt_write_version_negotiation(
            buf, sizeof(buf), rnd, vc.scid, vc.scidlen, vc.dcid, vc.dcidlen,
            kVersions, 1);
        if (nwritten > 0)
        {
            (void)trySendDatagram(udpFd_, senderAddr, senderAddrLen,
                                  nullptr, buf,
                                  static_cast<std::size_t>(nwritten));
        }
        return false;
    }
    if (rc < 0)
    {
        LOG_TRACE << "Http3Server[" << name_
                  << "] dropping undecodable packet: " << rc;
        return false;
    }
    if (vc.version != 0 && ngtcp2_is_reserved_version(vc.version))
    {
        return false;
    }
    if (vc.dcid == nullptr || vc.dcidlen == 0 ||
        vc.dcidlen > NGTCP2_MAX_CIDLEN)
    {
        return false;
    }

    std::string dcidKey(reinterpret_cast<const char *>(vc.dcid), vc.dcidlen);
    std::shared_ptr<QuicConnection> conn;
    if (auto it = connsByScid_.find(dcidKey); it != connsByScid_.end())
    {
        conn = it->second;
    }
    else if (auto it = connsByClientDcid_.find(dcidKey);
             it != connsByClientDcid_.end())
    {
        conn = it->second.lock();
        if (!conn)
            connsByClientDcid_.erase(it);
    }

    if (!conn)
    {
        if (vc.version == 0)
        {
            return false;
        }
        conn = createConnection(senderAddr, senderAddrLen, data, datalen);
        if (!conn)
        {
            return false;
        }
    }
    else
    {
        if (senderAddrLen <= sizeof(conn->peerRaw))
        {
            std::memcpy(conn->peerRaw, senderAddr, senderAddrLen);
            conn->peerRawLen = senderAddrLen;
            const auto *sa =
                reinterpret_cast<const struct sockaddr *>(senderAddr);
            if (sa->sa_family == AF_INET &&
                senderAddrLen >= sizeof(sockaddr_in))
            {
                conn->peerAddr = InetAddress(
                    *reinterpret_cast<const struct sockaddr_in *>(sa));
                conn->peerSet = true;
            }
            else if (sa->sa_family == AF_INET6 &&
                     senderAddrLen >= sizeof(sockaddr_in6))
            {
                conn->peerAddr = InetAddress(
                    *reinterpret_cast<const struct sockaddr_in6 *>(sa));
                conn->peerSet = true;
            }
        }
    }
    if (conn->destroyed || conn->quicConn == nullptr)
    {
        return false;
    }

    ngtcp2_path_storage ps{};
    ngtcp2_path_storage_init(
        &ps, reinterpret_cast<const struct sockaddr *>(localAddrBuf_),
        static_cast<ngtcp2_socklen>(localAddrLen_),
        reinterpret_cast<const struct sockaddr *>(conn->peerRaw),
        static_cast<ngtcp2_socklen>(conn->peerRawLen), nullptr);
    ngtcp2_pkt_info pi{};
    pi.ecn = ecn & NGTCP2_ECN_MASK;

    conn->inRead = true;
    const int readRc = ngtcp2_conn_read_pkt(conn->quicConn, &ps.path, &pi,
                                            data, datalen, ts);
    conn->inRead = false;
    if (readRc == 0)
    {
        requestFlush(*conn);
        return true;
    }
    if (readRc == NGTCP2_ERR_DRAINING || readRc == NGTCP2_ERR_CLOSING)
    {
        scheduleExpiry(*conn);
        return true;
    }
    if (readRc == NGTCP2_ERR_DROP_CONN || readRc == NGTCP2_ERR_RETRY)
    {
        destroyConnection(conn);
        return false;
    }
    LOG_TRACE << "Http3Server[" << name_
              << "] ngtcp2_conn_read_pkt failed: " << readRc;
    (void)writeConnectionClose(*conn, readRc);
    destroyConnection(conn);
    return false;
#endif
}

void Http3Server::Impl::onUdpReadable()
{
#if defined(__linux__)
    if (udpFd_ < 0 || recvBuf_.empty())
    {
        return;
    }
    for (;;)
    {
        struct sockaddr_storage sender{};
        struct iovec iov{};
        iov.iov_base = recvBuf_.data();
        iov.iov_len = recvBuf_.size();
        alignas(cmsghdr) unsigned char ctrlBuf[512]{};
        struct msghdr msg{};
        msg.msg_name = &sender;
        msg.msg_namelen = sizeof(sender);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = ctrlBuf;
        msg.msg_controllen = sizeof(ctrlBuf);

        const ssize_t n = ::recvmsg(udpFd_, &msg, 0);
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
            LOG_ERROR << "Http3Server[" << name_ << "] recvmsg failed: "
                      << std::strerror(errno);
            break;
        }
        if (n == 0)
        {
            continue;
        }
        if (msg.msg_flags & MSG_TRUNC)
        {
            LOG_TRACE << "Http3Server[" << name_
                      << "] dropping truncated datagram";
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
        if (msg.msg_namelen == 0 ||
            msg.msg_namelen > sizeof(struct sockaddr_storage))
        {
            continue;
        }
        (void)handleIncomingDatagram(
            reinterpret_cast<unsigned char *>(&sender),
            static_cast<unsigned int>(msg.msg_namelen), ecn, recvBuf_.data(),
            static_cast<std::size_t>(n));
        if (!started_)
        {
            break;
        }
    }
#endif
}

void Http3Server::Impl::onUdpWritable()
{
    for (auto it = connsByScid_.begin(); it != connsByScid_.end();)
    {
        auto next = std::next(it);
        auto conn = it->second;
        sendPendingDatagrams(*conn);
        it = next;
    }
}

int Http3Server::Impl::sendOrQueueDatagram(QuicConnection &conn,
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
    const ssize_t n = trySendDatagram(udpFd_, conn.peerRaw, conn.peerRawLen,
                                      &pi, data, datalen);
    if (n == static_cast<ssize_t>(datalen))
    {
        return 0;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
    {
        conn.pendingOut.push_back(
            QuicConnection::PendingDatagram{
                std::string(reinterpret_cast<const char *>(data), datalen),
                ecn & NGTCP2_ECN_MASK});
        conn.pendingBytes += datalen;
        totalPendingBytes_ += datalen;
        if (udpChannel_)
        {
            udpChannel_->enableWriting();
        }
        return 0;
    }
    if (n >= 0)
    {
        LOG_TRACE << "Http3Server[" << name_
                  << "] partial UDP send dropped: " << n << "/" << datalen;
        return -1;
    }
    LOG_TRACE << "Http3Server[" << name_ << "] sendmsg failed: "
              << std::strerror(errno);
    return -1;
#else
    (void)conn;
    (void)data;
    (void)datalen;
    (void)ecn;
    return -1;
#endif
}

void Http3Server::Impl::sendPendingDatagrams(QuicConnection &conn)
{
#if defined(__linux__)
    while (!conn.pendingOut.empty())
    {
        auto &front = conn.pendingOut.front();
        ngtcp2_pkt_info pi{};
        pi.ecn = front.ecn;
        const ssize_t n = trySendDatagram(
            udpFd_, conn.peerRaw, conn.peerRawLen, &pi,
            reinterpret_cast<const unsigned char *>(front.bytes.data()),
            front.bytes.size());
        if (n == static_cast<ssize_t>(front.bytes.size()))
        {
            totalPendingBytes_ -= front.bytes.size();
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
        LOG_TRACE << "Http3Server[" << name_
                  << "] dropping queued datagram after send error: "
                  << std::strerror(errno);
        totalPendingBytes_ -= front.bytes.size();
        conn.pendingBytes -= front.bytes.size();
        conn.pendingOut.pop_front();
    }
    if (conn.pendingOut.empty() && totalPendingBytes_ == 0 && udpChannel_)
    {
        udpChannel_->disableWriting();
    }
    if (conn.pendingOut.empty() && conn.wantPumpOnDrain && !conn.destroyed)
    {
        conn.wantPumpOnDrain = false;
        requestFlush(conn);
    }
#endif
}

bool Http3Server::Impl::pumpConnection(QuicConnection &conn)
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
                LOG_ERROR << "Http3Server[" << name_
                          << "] nghttp3_conn_writev_stream failed: " << nvec;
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
            reinterpret_cast<const struct sockaddr *>(localAddrBuf_),
            static_cast<ngtcp2_socklen>(localAddrLen_),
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
            LOG_TRACE << "Http3Server[" << name_
                      << "] ngtcp2_conn_writev_stream failed: " << nwritten;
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
        if (outPs.path.remote.addr != nullptr &&
            outPs.path.remote.addrlen > 0 &&
            outPs.path.remote.addrlen <= sizeof(conn.peerRaw))
        {
            std::memcpy(conn.peerRaw, outPs.path.remote.addr,
                        outPs.path.remote.addrlen);
            conn.peerRawLen =
                static_cast<unsigned int>(outPs.path.remote.addrlen);
        }
        if (hasH3Data && conn.http3Conn != nullptr)
        {
            const std::size_t accepted =
                pdatalen > 0 ? static_cast<std::size_t>(pdatalen) : 0;
            const int arc = nghttp3_conn_add_write_offset(
                conn.http3Conn, streamId, accepted);
            if (arc < 0 && arc != NGHTTP3_ERR_STREAM_NOT_FOUND)
            {
                LOG_TRACE << "Http3Server[" << name_
                          << "] nghttp3_conn_add_write_offset failed: "
                          << arc;
            }
        }
        (void)sendOrQueueDatagram(conn, conn.packetBuf.data(),
                                  static_cast<std::size_t>(nwritten),
                                  pi.ecn);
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
            auto weakSelf = conn.weak_from_this();
            std::weak_ptr<Impl> weakImpl = weak_from_this();
            (void)loop_->runAfter(0.0, [weakSelf, weakImpl]() {
                if (auto locked = weakSelf.lock())
                {
                    if (auto impl = weakImpl.lock())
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

void Http3Server::Impl::requestFlush(QuicConnection &conn)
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
        if (auto self = conn.weak_from_this().lock())
        {
            destroyConnection(self);
            return;
        }
    }
}

void Http3Server::Impl::scheduleExpiry(QuicConnection &conn)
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
    double delaySec = 0.0;
    if (expiry > now)
    {
        delaySec =
            static_cast<double>(expiry - now) / 1000000000.0;
    }
    else
    {
        delaySec = 0.001;
    }
    const std::uint64_t generation = ++conn.expiryGeneration;
    auto weakSelf = conn.weak_from_this();
    std::weak_ptr<Impl> weakImpl = weak_from_this();
    conn.expiryTimer = loop_->runAfter(
        delaySec, [weakSelf, weakImpl, generation]() {
            if (auto locked = weakSelf.lock())
            {
                if (auto impl = weakImpl.lock())
                {
                    impl->onExpiry(locked, generation);
                }
            }
        });
    conn.scheduledExpiryNs = expiry;
    conn.expiryArmed = true;
}

void Http3Server::Impl::onExpiry(const std::shared_ptr<QuicConnection> &conn,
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
        LOG_TRACE << "Http3Server[" << name_
                  << "] connection expiry teardown: " << rc;
        destroyConnection(conn);
        return;
    }
    if (rc < 0)
    {
        LOG_TRACE << "Http3Server[" << name_
                  << "] ngtcp2_conn_handle_expiry returned: " << rc;
    }
    requestFlush(*conn);
}

bool Http3Server::Impl::writeConnectionClose(QuicConnection &conn, int libErr)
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
        &ps, reinterpret_cast<const struct sockaddr *>(localAddrBuf_),
        static_cast<ngtcp2_socklen>(localAddrLen_),
        reinterpret_cast<const struct sockaddr *>(conn.peerRaw),
        static_cast<ngtcp2_socklen>(conn.peerRawLen), nullptr);
    ngtcp2_pkt_info pi{};
    const ngtcp2_ssize nwritten = ngtcp2_conn_write_connection_close(
        conn.quicConn, &ps.path, &pi, conn.packetBuf.data(),
        conn.packetBuf.size(), &ccerr, nowNs());
    if (nwritten <= 0)
    {
        LOG_TRACE << "Http3Server[" << name_
                  << "] write_connection_close produced nothing: "
                  << nwritten;
        return false;
    }
    (void)sendOrQueueDatagram(conn, conn.packetBuf.data(),
                              static_cast<std::size_t>(nwritten), pi.ecn);
    return true;
}

// ---------------------------------------------------------------------------
// Request assembly and response conversion (mirroring the HTTP/2 sibling)
// ---------------------------------------------------------------------------

void Http3Server::Impl::applyPseudoHeader(
    const std::shared_ptr<StreamState> &state,
    std::string_view name,
    std::string_view value)
{
    if (name == ":method")
    {
        if (state->methodSeen || value.empty())
        {
            setBadRequest(state, 400);
            return;
        }
        for (const unsigned char c : value)
        {
            if (c <= 0x20 || c >= 0x7F)
            {
                setBadRequest(state, 400);
                return;
            }
        }
        state->methodSeen = true;
        state->method.assign(value.data(), value.size());
        state->request.method = httpMethodFromString(value);
        state->request.methodStr = state->method;
        state->isHead =
            (state->request.method == http::HttpMethod::kHead);
        return;
    }
    if (name == ":path")
    {
        if (state->pathSeen)
        {
            setBadRequest(state, 400);
            return;
        }
        for (const unsigned char c : value)
        {
            if (c < 0x20 || c == 0x7F)
            {
                setBadRequest(state, 400);
                return;
            }
        }
        state->pathSeen = true;
        state->target.assign(value.data(), value.size());
        const std::size_t q = state->target.find('?');
        if (q == std::string::npos)
        {
            state->request.path = state->target;
            state->request.query = {};
        }
        else
        {
            state->request.path =
                std::string_view(state->target.data(), q);
            state->request.query = std::string_view(
                state->target.data() + q + 1, state->target.size() - q - 1);
        }
        state->request.rawTarget = state->target;
        return;
    }
    if (name == ":authority")
    {
        if (state->authoritySeen || value.empty())
        {
            setBadRequest(state, 400);
            return;
        }
        state->authoritySeen = true;
        state->headerStorage.emplace_back("host", std::string(value));
        auto &stored = state->headerStorage.back();
        if (!state->request.addHeader(
                stored.first, stored.second, limits_.maxHeadersCount))
        {
            setBadRequest(state, 431);
        }
        return;
    }
    if (name == ":scheme")
    {
        if (state->schemeSeen || value.empty())
        {
            setBadRequest(state, 400);
            return;
        }
        for (const unsigned char c : value)
        {
            if (c <= 0x20 || c >= 0x7F)
            {
                setBadRequest(state, 400);
                return;
            }
        }
        state->schemeSeen = true;
        return;
    }
    // :protocol (extended CONNECT), :status and unknown pseudo headers
    // are not valid on a server-bound request.
    setBadRequest(state, 400);
}

int Http3Server::Impl::recvHeaderImpl(QuicConnection *qc,
                                      std::int64_t streamId,
                                      nghttp3_rcbuf *name,
                                      nghttp3_rcbuf *value,
                                      bool isTrailer)
{
    auto state = findStream(qc, streamId);
    if (!state || state->badRequest)
    {
        return 0;
    }
    ++state->headerCount;
    const nghttp3_vec nameVec = nghttp3_rcbuf_get_buf(name);
    const nghttp3_vec valueVec = nghttp3_rcbuf_get_buf(value);
    if (nameVec.base == nullptr || valueVec.base == nullptr)
    {
        setBadRequest(state, 400);
        return 0;
    }
    state->headerBytes += nameVec.len + valueVec.len + 32;
    if (state->headerCount > limits_.maxHeadersCount ||
        state->headerBytes > limits_.maxHeaderBytes)
    {
        setBadRequest(state, 431);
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
            setBadRequest(state, 400);
            return 0;
        }
    }
    if (nameSv.empty())
    {
        setBadRequest(state, 400);
        return 0;
    }
    if (nameSv[0] == ':')
    {
        if (state->regularHeaderSeen)
        {
            setBadRequest(state, 400);
            return 0;
        }
        applyPseudoHeader(state, nameSv, valueSv);
        return 0;
    }
    if (!isValidFieldName(nameSv) || !isValidFieldValue(valueSv))
    {
        setBadRequest(state, 400);
        return 0;
    }
    state->regularHeaderSeen = true;
    if (http::iequalsAscii(nameSv, "connection") ||
        http::iequalsAscii(nameSv, "transfer-encoding") ||
        http::iequalsAscii(nameSv, "keep-alive") ||
        http::iequalsAscii(nameSv, "upgrade") ||
        http::iequalsAscii(nameSv, "proxy-connection") ||
        (http::iequalsAscii(nameSv, "te") &&
         !http::iequalsAscii(valueSv, "trailers")))
    {
        // Connection-specific fields are malformed in HTTP/3: reject the
        // request, except a non-"trailers" TE value, which is dropped.
        if (http::iequalsAscii(nameSv, "te"))
        {
            return 0;
        }
        setBadRequest(state, 400);
        return 0;
    }
    if (http::iequalsAscii(nameSv, "content-length"))
    {
        std::size_t parsed = 0;
        if (!parseDecimal(valueSv, parsed))
        {
            setBadRequest(state, 400);
            return 0;
        }
        if (state->hasContentLength && state->contentLength != parsed)
        {
            setBadRequest(state, 400);
            return 0;
        }
        state->hasContentLength = true;
        state->contentLength = parsed;
    }
    state->headerStorage.emplace_back(std::string(nameSv),
                                      std::string(valueSv));
    auto &stored = state->headerStorage.back();
    if (!state->request.addHeader(
            stored.first, stored.second, limits_.maxHeadersCount))
    {
        setBadRequest(state, 431);
    }
    return 0;
}

void Http3Server::Impl::installCompletionHook(
    const std::shared_ptr<QuicConnection> &conn,
    const std::shared_ptr<StreamState> &state)
{
    std::weak_ptr<Impl> weakSelf = weak_from_this();
    std::weak_ptr<QuicConnection> weakConn = conn;
    const std::int64_t streamId = state->streamId;
    // The writer references *responseBuf; keep the buffer alive as long
    // as the writer even if the stream is reset before the handler
    // completes.
    auto buffer = state->responseBuf;
    state->writer->setCompletionHook(
        [weakSelf, weakConn, streamId, buffer = std::move(buffer)](bool) {
            (void)buffer;
            // Hop back to the loop; the handler may complete the writer
            // from any thread.
            auto connPtr = weakConn.lock();
            if (!connPtr)
            {
                return; // connection gone: its streams are gone too
            }
            EventLoop *loop = connPtr->loop;
            auto dispatch = [weakSelf, weakConn, streamId]() {
                if (auto impl = weakSelf.lock())
                {
                    if (auto lockedConn = weakConn.lock())
                    {
                        impl->flushStreamResponse(lockedConn, streamId);
                    }
                }
            };
            if (loop != nullptr && !loop->isInLoopThread())
            {
                loop->queueInLoop(std::move(dispatch));
            }
            else
            {
                dispatch();
            }
        });
}

void Http3Server::Impl::respondError(QuicConnection &conn,
                                     const std::shared_ptr<StreamState> &state,
                                     int status)
{
    if (!state || state->dispatched || state->responded)
    {
        return;
    }
    state->dispatched = true;
    state->discardBody = true;
    auto writer = std::make_shared<http::HttpResponseWriter>(
        *state->responseBuf, true, false, false);
    writer->setHeadMethod(state->isHead);
    state->writer = writer;
    if (auto self = conn.weak_from_this().lock())
    {
        installCompletionHook(self, state);
    }
    writer->sendText("HTTP/3 request rejected: " + std::to_string(status),
                     status);
}

// The full request is available (END_STREAM): validate and hand it to the
// application handler.
void Http3Server::Impl::finishStream(
    QuicConnection &conn,
    const std::shared_ptr<StreamState> &state)
{
    if (!state || state->dispatched || conn.destroyed)
    {
        return;
    }
    if (state->badRequest)
    {
        respondError(conn, state, state->errorStatus);
        return;
    }
    if (!state->headersDone)
    {
        respondError(conn, state, 400);
        return;
    }
    if (!state->methodSeen ||
        (!state->pathSeen &&
         state->request.method != http::HttpMethod::kConnect) ||
        state->request.findHeader("host").empty())
    {
        respondError(conn, state, 400);
        return;
    }
    if (state->hasContentLength &&
        state->bodyBytesStored != state->contentLength)
    {
        respondError(conn, state, 400);
        return;
    }
    dispatchRequest(conn, state);
}

void Http3Server::Impl::dispatchRequest(
    QuicConnection &conn,
    const std::shared_ptr<StreamState> &state)
{
    if (conn.destroyed || !state)
    {
        return;
    }
    auto self = conn.weak_from_this().lock();
    if (!self)
    {
        return;
    }
    state->dispatched = true;
    auto &req = state->request;
    req.body = state->body;
    req.contentLength = state->contentLength;
    req.hasContentLength = state->hasContentLength;
    req.keepAlive = true;
    req.version = kHttp3Version;

    auto writer = std::make_shared<http::HttpResponseWriter>(
        *state->responseBuf, true, false, false);
    writer->setHeadMethod(state->isHead);
    state->writer = writer;
    installCompletionHook(self, state);

    if (handler_)
    {
        handler_(req, writer);
    }
    else
    {
        writer->sendText("No HTTP/3 request handler", 500);
    }
}

void Http3Server::Impl::appendPassThroughHeaders(
    std::string_view headerBlock,
    std::vector<std::pair<std::string, std::string>> &fields)
{
    std::vector<std::pair<std::string_view, std::string_view>> headers;
    parseHeaderLines(headerBlock, headers);
    for (const auto &h : headers)
    {
        std::string name = toLowerAscii(h.first);
        if (name == "content-length" || name == "transfer-encoding" ||
            isConnectionSpecificHeader(name))
        {
            continue;
        }
        fields.emplace_back(std::move(name),
                            sanitizeFieldValue(h.second));
    }
}

void Http3Server::Impl::openResponseFile(
    const std::shared_ptr<StreamState> &state)
{
    auto &holder = *state->dataHolder;
    const std::string &path = state->writer->sendFilePath();
    const auto range = state->writer->sendFileRange();
    holder.file.open(path, std::ifstream::binary);
    if (!holder.file)
    {
        LOG_WARN << "HTTP/3 stream " << state->streamId
                 << ": cannot open sendfile source " << path;
        return;
    }
    holder.file.seekg(0, std::ifstream::end);
    const std::streamoff end =
        static_cast<std::streamoff>(holder.file.tellg());
    const std::uint64_t size =
        end > 0 ? static_cast<std::uint64_t>(end) : 0;
    std::uint64_t offset = static_cast<std::uint64_t>(range.first);
    if (offset > size)
    {
        offset = size;
    }
    std::uint64_t remaining = size - offset;
    if (range.second != 0)
    {
        remaining = (std::min)(remaining,
                               static_cast<std::uint64_t>(range.second));
    }
    holder.file.seekg(static_cast<std::streamoff>(offset),
                      std::ifstream::beg);
    if (!holder.file)
    {
        return;
    }
    holder.remaining = remaining;
    holder.fileMode = remaining > 0;
}

void Http3Server::Impl::buildResponseNvs(
    ResponseHolder &holder,
    std::vector<std::pair<std::string, std::string>> &fields)
{
    auto &arena = holder.headerArena;
    struct FieldRef
    {
        std::size_t nameOff{0};
        std::size_t nameLen{0};
        std::size_t valueOff{0};
        std::size_t valueLen{0};
    };
    std::vector<FieldRef> refs;
    refs.reserve(fields.size());
    for (const auto &field : fields)
    {
        FieldRef ref{};
        ref.nameOff = arena.size();
        arena.append(field.first);
        ref.nameLen = field.first.size();
        ref.valueOff = arena.size();
        arena.append(field.second);
        ref.valueLen = field.second.size();
        refs.push_back(ref);
    }
    holder.nvs.clear();
    holder.nvs.reserve(refs.size());
    for (const auto &ref : refs)
    {
        nghttp3_nv nv{};
        nv.name =
            reinterpret_cast<std::uint8_t *>(arena.data() + ref.nameOff);
        nv.value =
            reinterpret_cast<std::uint8_t *>(arena.data() + ref.valueOff);
        nv.namelen = ref.nameLen;
        nv.valuelen = ref.valueLen;
        nv.flags = NGHTTP3_NV_FLAG_NONE;
        holder.nvs.push_back(nv);
    }
}

// Runs on the loop thread once the writer has completed: converts the
// buffered HTTP/1.1-shaped response into h3 HEADERS + DATA for this
// stream, submitted through a data reader over the holder.
void Http3Server::Impl::flushStreamResponse(
    const std::shared_ptr<QuicConnection> &connPtr,
    std::int64_t streamId)
{
    if (!connPtr)
    {
        return;
    }
    QuicConnection &conn = *connPtr;
    if (conn.destroyed || conn.http3Conn == nullptr)
    {
        return;
    }
    auto state = findStream(&conn, streamId);
    if (!state || state->responded || !state->responseBuf ||
        !state->writer)
    {
        return;
    }
    MsgBuffer &buf = *state->responseBuf;
    std::string_view raw =
        buf.readableBytes() > 0
            ? std::string_view(buf.peek(), buf.readableBytes())
            : std::string_view{};

    // Interim (1xx) blocks serialized before the final response become
    // informational responses (101 is not supported on HTTP/3 streams).
    while (!raw.empty())
    {
        const std::size_t lineEnd = raw.find("\r\n");
        if (lineEnd == std::string_view::npos)
        {
            break;
        }
        int interimStatus = 0;
        if (!parseStatusLine(raw.substr(0, lineEnd), interimStatus) ||
            interimStatus < 100 || interimStatus >= 200 ||
            interimStatus == 101)
        {
            break;
        }
        const std::size_t term = raw.find("\r\n\r\n", lineEnd);
        if (term == std::string_view::npos)
        {
            break;
        }
        const std::string_view headerBlock =
            raw.substr(lineEnd + 2,
                       term > lineEnd + 2 ? term - lineEnd - 2 : 0);
        std::vector<std::pair<std::string, std::string>> fields;
        fields.emplace_back(":status", std::to_string(interimStatus));
        appendPassThroughHeaders(headerBlock, fields);
        auto nvs = makeNvs(fields);
        const int rc = nghttp3_conn_submit_info(conn.http3Conn, streamId,
                                                nvs.data(), nvs.size());
        if (rc != 0)
        {
            LOG_TRACE << "HTTP/3 nghttp3_conn_submit_info failed on stream "
                      << streamId << ": " << rc;
        }
        state->continueSent = true;
        raw.remove_prefix(term + 4);
    }

    if (raw.empty())
    {
        // Nothing final was serialized (interim-only writer): answer 500
        // so the stream cannot hang.
        std::vector<std::pair<std::string, std::string>> fields;
        fields.emplace_back(":status", "500");
        auto holder = std::make_shared<ResponseHolder>();
        holder->buf = state->responseBuf;
        holder->writer = state->writer;
        state->dataHolder = std::move(holder);
        buildResponseNvs(*state->dataHolder, fields);
        state->responded = true;
        nghttp3_data_reader dr{};
        dr.read_data = &Impl::readResponseData;
        const int rc = nghttp3_conn_submit_response(
            conn.http3Conn, streamId, state->dataHolder->nvs.data(),
            state->dataHolder->nvs.size(), &dr);
        if (rc != 0)
        {
            LOG_TRACE << "HTTP/3 nghttp3_conn_submit_response(500) failed "
                         "on stream "
                      << streamId << ": " << rc;
        }
        requestFlush(conn);
        return;
    }

    int status = 0;
    std::string_view headerBlock;
    std::string_view bodyView;
    const std::size_t lineEnd = raw.find("\r\n");
    if (lineEnd == std::string_view::npos ||
        !parseStatusLine(raw.substr(0, lineEnd), status))
    {
        LOG_WARN << "HTTP/3 stream " << streamId
                 << ": malformed serialized response, answering 500";
        status = 500;
    }
    else
    {
        const std::string_view afterLine = raw.substr(lineEnd + 2);
        splitSerializedResponse(afterLine, headerBlock, bodyView);
    }
    if (status == 101)
    {
        LOG_ERROR << "HTTP/3: 101 response not supported on stream "
                  << streamId << ", closing stream";
        state->responded = true;
        const int rc = nghttp3_conn_close_stream(conn.http3Conn, streamId,
                                                 NGHTTP3_H3_INTERNAL_ERROR);
        if (rc != 0 && rc != NGHTTP3_ERR_STREAM_NOT_FOUND)
        {
            LOG_TRACE << "HTTP/3 nghttp3_conn_close_stream(101) failed: "
                      << rc;
        }
        requestFlush(conn);
        return;
    }
    if (status < 200)
    {
        // A 1xx cannot be a final response; treat it as a failure.
        LOG_WARN << "HTTP/3 stream " << streamId
                 << ": interim-only response, answering 500";
        status = 500;
        headerBlock = {};
        bodyView = {};
    }

    std::vector<std::pair<std::string_view, std::string_view>> headers;
    parseHeaderLines(headerBlock, headers);
    bool chunked = false;
    std::optional<std::size_t> declaredLength;
    for (const auto &h : headers)
    {
        if (http::iequalsAscii(h.first, "transfer-encoding"))
        {
            if (containsTokenCi(h.second, "chunked"))
            {
                chunked = true;
            }
        }
        else if (http::iequalsAscii(h.first, "content-length"))
        {
            std::size_t value = 0;
            if (parseDecimal(h.second, value))
            {
                declaredLength = value;
            }
        }
    }

    // Fresh holder for this stream's DATA reader.
    auto holder = std::make_shared<ResponseHolder>();
    holder->buf = state->responseBuf;
    holder->writer = state->writer;
    state->dataHolder = holder;

    if (state->writer->hasSendFile())
    {
        openResponseFile(state);
    }
    else if (chunked)
    {
        if (!decodeChunkedBody(bodyView, holder->bodyDecoded))
        {
            // Lenient fallback for a raw (unframed) stream body.
            holder->bodyDecoded.clear();
            if (!bodyView.empty())
            {
                holder->bodyDecoded.assign(bodyView.data(),
                                           bodyView.size());
            }
        }
        holder->bodyView = holder->bodyDecoded;
    }
    else
    {
        holder->bodyView = bodyView;
    }

    const bool bodyForbidden =
        state->isHead || status == 204 || status == 304;
    const auto maxSizeT = (std::numeric_limits<std::size_t>::max)();
    std::size_t actualBodyBytes = 0;
    if (holder->fileMode)
    {
        actualBodyBytes =
            holder->remaining > static_cast<std::uint64_t>(maxSizeT)
                ? maxSizeT
                : static_cast<std::size_t>(holder->remaining);
    }
    else
    {
        actualBodyBytes = holder->bodyView.size();
    }
    if (bodyForbidden)
    {
        // HEAD / 204 / 304: keep Content-Length meaningful but never
        // emit DATA.
        holder->fileMode = false;
        holder->remaining = 0;
        holder->bodyView = {};
        holder->bodyDecoded.clear();
        if (holder->file.is_open())
        {
            holder->file.close();
        }
    }

    std::vector<std::pair<std::string, std::string>> fields;
    fields.reserve(headers.size() + 2);
    fields.emplace_back(":status", std::to_string(status));
    for (const auto &h : headers)
    {
        std::string name = toLowerAscii(h.first);
        if (name == "content-length" || name == "transfer-encoding" ||
            isConnectionSpecificHeader(name))
        {
            continue;
        }
        std::string value = sanitizeFieldValue(h.second);
        if (!isValidFieldName(name) ||
            !nghttp3_check_header_name(
                reinterpret_cast<const std::uint8_t *>(name.data()),
                name.size()) ||
            !nghttp3_check_header_value(
                reinterpret_cast<const std::uint8_t *>(value.data()),
                value.size()))
        {
            LOG_TRACE << "HTTP/3 stream " << streamId
                      << ": skipping invalid response header " << name;
            continue;
        }
        fields.emplace_back(std::move(name), std::move(value));
    }
    if (state->isHead)
    {
        const std::size_t len =
            declaredLength ? *declaredLength : actualBodyBytes;
        if (declaredLength || len > 0)
        {
            fields.emplace_back("content-length", std::to_string(len));
        }
    }
    else if (status == 304)
    {
        if (declaredLength)
        {
            fields.emplace_back("content-length",
                                std::to_string(*declaredLength));
        }
    }
    else if (!bodyForbidden && actualBodyBytes > 0)
    {
        // The DATA payload is authoritative; a stale Content-Length
        // from the HTTP/1.1 serialization would break framing.
        fields.emplace_back("content-length",
                            std::to_string(actualBodyBytes));
    }

    buildResponseNvs(*holder, fields);
    state->responded = true;
    nghttp3_data_reader dr{};
    dr.read_data = &Impl::readResponseData;
    const int rc = nghttp3_conn_submit_response(
        conn.http3Conn, streamId, holder->nvs.data(), holder->nvs.size(),
        &dr);
    if (rc != 0)
    {
        LOG_TRACE << "HTTP/3 nghttp3_conn_submit_response failed on stream "
                  << streamId << ": " << rc << ", closing";
        const int crc = nghttp3_conn_close_stream(conn.http3Conn, streamId,
                                                  NGHTTP3_H3_INTERNAL_ERROR);
        if (crc != 0 && crc != NGHTTP3_ERR_STREAM_NOT_FOUND)
        {
            LOG_TRACE << "HTTP/3 nghttp3_conn_close_stream failed: " << crc;
        }
    }
    if (state->writer->closeAfterConnection())
    {
        conn.closeWhenStreamsDone = true;
    }
    requestFlush(conn);
}

// ---------------------------------------------------------------------------
// nghttp3 stream callbacks
// ---------------------------------------------------------------------------

nghttp3_ssize Http3Server::Impl::readResponseData(nghttp3_conn *conn,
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
    if (state == nullptr || !state->dataHolder)
    {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        return 0;
    }
    auto *holder = state->dataHolder.get();
    if (holder->fileMode)
    {
        if (holder->remaining == 0)
        {
            *pflags |= NGHTTP3_DATA_FLAG_EOF;
            return 0;
        }
        const std::size_t want =
            holder->remaining < kIoChunkSize
                ? static_cast<std::size_t>(holder->remaining)
                : kIoChunkSize;
        holder->retainedChunks.emplace_back();
        std::string &chunk = holder->retainedChunks.back();
        chunk.resize(want);
        holder->file.read(chunk.data(),
                          static_cast<std::streamsize>(want));
        const std::size_t got =
            static_cast<std::size_t>(holder->file.gcount());
        if (got == 0)
        {
            holder->retainedChunks.pop_back();
            *pflags |= NGHTTP3_DATA_FLAG_EOF;
            return 0;
        }
        chunk.resize(got);
        holder->offeredBytes += got;
        holder->remaining -= got;
        vec[0].base = reinterpret_cast<std::uint8_t *>(chunk.data());
        vec[0].len = got;
        if (holder->remaining == 0)
        {
            *pflags |= NGHTTP3_DATA_FLAG_EOF;
        }
        return 1;
    }
    if (holder->offset >= holder->bodyView.size())
    {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        return 0;
    }
    const std::size_t avail = holder->bodyView.size() - holder->offset;
    const std::size_t n = (std::min)(avail, kIoChunkSize);
    vec[0].base = reinterpret_cast<std::uint8_t *>(
        const_cast<char *>(holder->bodyView.data() + holder->offset));
    vec[0].len = n;
    holder->offset += n;
    if (holder->offset >= holder->bodyView.size())
    {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
    }
    return 1;
}

int Http3Server::Impl::onAckedStreamData(nghttp3_conn *conn,
                                         std::int64_t streamId,
                                         std::uint64_t datalen,
                                         void *connUserData,
                                         void *streamUserData)
{
    (void)conn;
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed)
    {
        return 0;
    }
    auto state = findStream(qc, streamId);
    if (!state || !state->dataHolder)
    {
        return 0;
    }
    auto *holder = state->dataHolder.get();
    holder->ackedBytes += datalen;
    if (holder->ackedBytes > holder->offeredBytes)
    {
        holder->ackedBytes = holder->offeredBytes;
    }
    while (!holder->retainedChunks.empty() &&
           holder->ackedBytes >=
               holder->retiredBytes + holder->retainedChunks.front().size())
    {
        holder->retiredBytes += holder->retainedChunks.front().size();
        holder->retainedChunks.pop_front();
    }
    return 0;
}

int Http3Server::Impl::onStreamClose(nghttp3_conn *conn,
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
    if (state)
    {
        if (qc->aggregateBodyBytes >= state->bodyBytesStored)
        {
            qc->aggregateBodyBytes -= state->bodyBytesStored;
        }
        else
        {
            qc->aggregateBodyBytes = 0;
        }
        qc->streams.erase(streamId);
    }
    if (qc->closeWhenStreamsDone && qc->streams.empty() &&
        qc->http3Conn != nullptr && !qc->destroyed && qc->owner != nullptr)
    {
        qc->closeWhenStreamsDone = false;
        const int rc = nghttp3_conn_shutdown(qc->http3Conn);
        if (rc != 0)
        {
            LOG_TRACE << "HTTP/3 nghttp3_conn_shutdown failed: " << rc;
        }
        qc->owner->requestFlush(*qc);
    }
    return 0;
}

int Http3Server::Impl::onRecvData(nghttp3_conn *conn,
                                  std::int64_t streamId,
                                  const std::uint8_t *data,
                                  std::size_t datalen,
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
    if (datalen > 0)
    {
        ngtcp2_conn_extend_max_stream_offset(qc->quicConn, streamId, datalen);
        ngtcp2_conn_extend_max_offset(qc->quicConn, datalen);
    }
    auto state = findStream(qc, streamId);
    if (!state || state->badRequest || state->discardBody ||
        state->dispatched)
    {
        return 0;
    }
    if (!qc->owner)
    {
        return 0;
    }
    const std::size_t maxBody = qc->owner->limits_.maxBodyBytes;
    const std::size_t received = state->bodyBytesStored;
    if (received > maxBody || datalen > maxBody - received)
    {
        setBadRequest(state, 413);
        qc->owner->respondError(*qc, state, 413);
        return 0;
    }
    if (state->hasContentLength &&
        received + datalen > state->contentLength)
    {
        setBadRequest(state, 400);
        qc->owner->respondError(*qc, state, 400);
        return 0;
    }
    if (qc->aggregateBodyBytes > qc->aggregateCapBytes ||
        datalen > qc->aggregateCapBytes - qc->aggregateBodyBytes)
    {
        setBadRequest(state, 413);
        qc->owner->respondError(*qc, state, 413);
        return 0;
    }
    qc->aggregateBodyBytes += datalen;
    state->bodyBytesStored += datalen;
    if (datalen == 0)
    {
        return 0;
    }
    state->body.append(reinterpret_cast<const char *>(data), datalen);
    return 0;
}

int Http3Server::Impl::onDeferredConsume(nghttp3_conn *conn,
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

int Http3Server::Impl::onBeginHeaders(nghttp3_conn *conn,
                                      std::int64_t streamId,
                                      void *connUserData,
                                      void *streamUserData)
{
    (void)streamUserData;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed || !qc->owner)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    if (findStream(qc, streamId))
    {
        return 0;
    }
    auto state = std::make_shared<StreamState>();
    state->streamId = streamId;
    state->responseBuf = std::make_shared<MsgBuffer>(4096);
    state->request.keepAlive = true;
    state->request.version = kHttp3Version;

    const bool peerRefused =
        qc->peerGoaway &&
        qc->peerGoawayId != NGHTTP3_SHUTDOWN_NOTICE_PUSH_ID &&
        streamId >= qc->peerGoawayId;
    if (peerRefused ||
        qc->streams.size() >=
            static_cast<std::size_t>(kMaxConcurrentStreams))
    {
        setBadRequest(state, 503);
        state->discardBody = true;
    }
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

int Http3Server::Impl::onRecvHeader(nghttp3_conn *conn,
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

int Http3Server::Impl::onEndHeaders(nghttp3_conn *conn,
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
    if (!state || state->dispatched)
    {
        return 0;
    }
    state->headersDone = true;
    if (state->hasContentLength &&
        state->contentLength > qc->owner->limits_.maxBodyBytes)
    {
        setBadRequest(state, 413);
    }
    if (state->badRequest)
    {
        qc->owner->respondError(*qc, state, state->errorStatus);
        return 0;
    }
    if (fin)
    {
        qc->owner->finishStream(*qc, state);
    }
    return 0;
}

int Http3Server::Impl::onBeginTrailers(nghttp3_conn *conn,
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

int Http3Server::Impl::onRecvTrailer(nghttp3_conn *conn,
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

int Http3Server::Impl::onEndTrailers(nghttp3_conn *conn,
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
    if (!fin)
    {
        return 0;
    }
    if (auto state = findStream(qc, streamId))
    {
        qc->owner->finishStream(*qc, state);
    }
    return 0;
}

int Http3Server::Impl::onStopSending(nghttp3_conn *conn,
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
        LOG_TRACE << "HTTP/3 ngtcp2_conn_shutdown_stream failed on stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

int Http3Server::Impl::onEndStream(nghttp3_conn *conn,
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
        qc->owner->finishStream(*qc, state);
    }
    return 0;
}

int Http3Server::Impl::onResetStream(nghttp3_conn *conn,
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
        LOG_TRACE << "HTTP/3 ngtcp2_conn_shutdown_stream_write failed on "
                     "stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

int Http3Server::Impl::onShutdown(nghttp3_conn *conn,
                                  std::int64_t id,
                                  void *connUserData)
{
    (void)conn;
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc)
    {
        return 0;
    }
    qc->peerGoaway = true;
    qc->peerGoawayId = id;
    LOG_TRACE << "HTTP/3 peer GOAWAY id=" << id;
    return 0;
}

// ---------------------------------------------------------------------------
// ngtcp2 callbacks
// ---------------------------------------------------------------------------

int Http3Server::Impl::onHandshakeCompleted(ngtcp2_conn *conn, void *userData)
{
    (void)conn;
    auto *qc = static_cast<QuicConnection *>(userData);
    if (!qc || qc->destroyed || !qc->quicConn || !qc->http3Conn ||
        qc->http3Bound)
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
        LOG_ERROR << "HTTP/3 open control stream failed: " << rc;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    rc = nghttp3_conn_bind_control_stream(qc->http3Conn, controlId);
    if (rc != 0)
    {
        LOG_ERROR << "HTTP/3 bind control stream failed: " << rc;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    rc = ngtcp2_conn_open_uni_stream(qc->quicConn, &qencId, nullptr);
    if (rc != 0)
    {
        LOG_ERROR << "HTTP/3 open QPACK encoder stream failed: " << rc;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    rc = ngtcp2_conn_open_uni_stream(qc->quicConn, &qdecId, nullptr);
    if (rc != 0)
    {
        LOG_ERROR << "HTTP/3 open QPACK decoder stream failed: " << rc;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    rc = nghttp3_conn_bind_qpack_streams(qc->http3Conn, qencId, qdecId);
    if (rc != 0)
    {
        LOG_ERROR << "HTTP/3 bind QPACK streams failed: " << rc;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    qc->http3Bound = true;
    return 0;
}

int Http3Server::Impl::onRecvStreamData(ngtcp2_conn *conn,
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
        LOG_TRACE << "HTTP/3 dropping early stream data on stream "
                  << streamId;
        nghttp3_conn_shutdown_stream_read(qc->http3Conn, streamId);
        return 0;
    }
    const int fin = (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0 ? 1 : 0;
    const nghttp3_ssize nread = nghttp3_conn_read_stream(
        qc->http3Conn, streamId, data, datalen, fin);
    if (nread < 0)
    {
        LOG_TRACE << "HTTP/3 nghttp3_conn_read_stream failed on stream "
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

int Http3Server::Impl::onAckedStreamDataOffset(ngtcp2_conn *conn,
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
        LOG_TRACE << "HTTP/3 nghttp3_conn_add_ack_offset failed on stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

int Http3Server::Impl::onStreamOpen(ngtcp2_conn *conn,
                                    std::int64_t streamId,
                                    void *userData)
{
    (void)conn;
    (void)streamId;
    (void)userData;
    return 0;
}

int Http3Server::Impl::onQuicStreamClose(ngtcp2_conn *conn,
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
        LOG_TRACE << "HTTP/3 nghttp3_conn_close_stream failed on stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

int Http3Server::Impl::onQuicStreamReset(ngtcp2_conn *conn,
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
        LOG_TRACE << "HTTP/3 nghttp3_conn_close_stream(reset) failed on "
                     "stream "
                  << streamId << ": " << rc;
    }
    return 0;
}

void Http3Server::Impl::onRand(std::uint8_t *dest,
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
        LOG_FATAL << "Http3Server: entropy source unavailable; aborting";
        abort();
    }
}

int Http3Server::Impl::onGetNewConnectionId(ngtcp2_conn *conn,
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

int Http3Server::Impl::onRemoveConnectionId(ngtcp2_conn *conn,
                                            const ngtcp2_cid *cid,
                                            void *userData)
{
    (void)conn;
    (void)cid;
    (void)userData;
    return 0;
}

int Http3Server::Impl::onPathValidation(ngtcp2_conn *conn,
                                        std::uint32_t flags,
                                        const ngtcp2_path *path,
                                        ngtcp2_path_validation_result res,
                                        void *userData)
{
    (void)conn;
    (void)flags;
    (void)path;
    (void)userData;
    LOG_TRACE << "HTTP/3 path validation result "
              << static_cast<int>(res);
    return 0;
}

int Http3Server::Impl::onExtendMaxStreamData(ngtcp2_conn *conn,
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
        LOG_TRACE << "HTTP/3 nghttp3_conn_unblock_stream failed on stream "
                  << streamId << ": " << rc;
    }
    if (qc->owner)
    {
        qc->owner->requestFlush(*qc);
    }
    return 0;
}

int Http3Server::Impl::onExtendMaxStreams(ngtcp2_conn *conn,
                                          std::uint64_t maxStreams,
                                          void *userData)
{
    (void)conn;
    (void)maxStreams;
    (void)userData;
    return 0;
}

int Http3Server::Impl::onStreamStopSending(ngtcp2_conn *conn,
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

int Http3Server::Impl::onRecvStatelessReset(ngtcp2_conn *conn,
                                            const ngtcp2_pkt_stateless_reset *sr,
                                            void *userData)
{
    (void)conn;
    (void)sr;
    (void)userData;
    return NGTCP2_ERR_CALLBACK_FAILURE;
}

ngtcp2_conn *Http3Server::Impl::getConnFromCryptoRef(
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
// (USE_HTTP3 undefined, e.g. non-Linux builds): every entry point is a
// no-op and start() warns once, mirroring the HTTP/2 fallback style.
// ---------------------------------------------------------------------------
struct Http3Server::Impl
{
    Impl(EventLoop *loop, const InetAddress &listenAddr, std::string name)
        : loop_(loop), listenAddr_(listenAddr), name_(std::move(name))
    {
    }

    EventLoop *loop_{nullptr};
    InetAddress listenAddr_;
    std::string name_;
    RequestHandler handler_;
    http::HttpParserLimits limits_;
    std::string certFile_;
    std::string keyFile_;

    void start()
    {
        static std::once_flag once;
        std::call_once(once, [this]() {
            LOG_WARN << "Http3Server[" << name_
                     << "] engine compiled without USE_HTTP3 (ngtcp2/"
                        "nghttp3/GnuTLS); HTTP/3 cannot be served";
        });
    }

    void stop()
    {
    }
};

#endif // USE_HTTP3

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

Http3Server::Http3Server(EventLoop *loop,
                         const InetAddress &listenAddr,
                         std::string name)
    : impl_(std::make_shared<Impl>(loop, listenAddr, std::move(name)))
{
}

Http3Server::~Http3Server()
{
    if (impl_)
    {
        impl_->stop();
    }
}

void Http3Server::start()
{
    if (impl_)
    {
        impl_->start();
    }
}

void Http3Server::stop()
{
    if (impl_)
    {
        impl_->stop();
    }
}

void Http3Server::setHandler(RequestHandler handler)
{
    if (impl_)
    {
        impl_->handler_ = std::move(handler);
    }
}

void Http3Server::setParserLimits(const http::HttpParserLimits &limits)
{
    if (impl_)
    {
        impl_->limits_ = limits;
    }
}

void Http3Server::enableTls(std::string certFile, std::string keyFile)
{
    if (!impl_)
    {
        return;
    }
    impl_->certFile_ = std::move(certFile);
    impl_->keyFile_ = std::move(keyFile);
#ifdef USE_HTTP3
    // On a started server, (re)load credentials in place so subsequent
    // handshakes use them; existing connections keep their sessions.
    if (impl_->started_ && !impl_->loadTlsCredentials())
    {
        LOG_ERROR << "Http3Server[" << impl_->name_
                  << "] enableTls: loading cert/key failed";
    }
#endif
}

const InetAddress &Http3Server::address() const
{
    return impl_->listenAddr_;
}






} // namespace http3
} // namespace ultrantor
