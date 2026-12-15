#include "Http3Server.h"
#ifdef USE_HTTP3
#include "../HttpAppFrameworkImpl.h"
#include "../HttpRequestImpl.h"
#include "../HttpResponseImpl.h"
#include "../HttpServer.h"
#include <drogon/HttpResponse.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/net/AsyncStream.h>
#include <ultrantor/utils/Logger.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <deque>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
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
namespace
{

constexpr std::size_t kScidLen = 8;
constexpr std::size_t kRecvBufSize = 64 * 1024;
constexpr std::size_t kPacketBufSize = 2048;
constexpr std::size_t kMaxTxUdpPayloadSize = 1452;
constexpr uint64_t kInitialMaxStreamData = 1ull << 20;
constexpr uint64_t kInitialMaxData = 16ull << 20;
constexpr std::size_t kMaxPendingBytesPerConn = 1u << 20;
constexpr int kMaxPacketsPerPump = 256;
constexpr std::size_t kIoChunkSize = 64 * 1024;
constexpr std::size_t kDefaultMaxConnections = 1024;
constexpr std::size_t kAsyncPendingCap = 16u << 20;

uint64_t nowNs()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}
bool fillRandom(unsigned char *dest, std::size_t len)
{
    std::size_t done = 0;
    while (done < len)
    {
#if defined(__linux__)
        const ssize_t n =
            ::getrandom(dest + done, len - done, 0);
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

struct Http3ResponseHolder
{
    enum class Kind
    {
        kEmpty,
        kBuffer,
        kFile,
        kStreamCallback,
        kAsyncStream
    };
    Kind kind{Kind::kEmpty};
    HttpResponsePtr keepAliveResp;
    std::string_view bodyView;
    std::size_t offset{0};
    std::ifstream file;
    uint64_t remaining{0};
    std::deque<std::string> retainedChunks;
    uint64_t offeredBytes{0};
    uint64_t ackedBytes{0};
    uint64_t retiredBytes{0};
    std::function<std::size_t(char *, std::size_t)> streamCallback;
    bool streamFinished{false};
    std::mutex asyncMutex;
    std::string asyncPending;
    std::size_t asyncOffset{0};
    bool asyncClosed{false};
    // One contiguous block holding every header name and value of
    // this response, mirroring the HTTP/2 holder arena. nghttp3_nv
    // entries point into it and are fixed up only after the block is
    // fully built, so reallocation while appending cannot dangle
    // them; nghttp3 copies the fields at submit time and the holder
    // stays alive in the stream state until close regardless. This
    // block is independent of retainedChunks below: data vec bases
    // point into deque elements (stable across push_back) until the
    // ACK callback retires them, and the arena is never touched
    // after submit.
    std::string headerArena;
    std::vector<nghttp3_nv> nvs;
};

class Http3AsyncStream final : public ultrantor::AsyncStream
{
  public:
    Http3AsyncStream(std::shared_ptr<Http3ResponseHolder> holder,
                     ultrantor::EventLoop *loop,
                     std::function<void()> wake)
        : holder_(std::move(holder)), loop_(loop), wake_(std::move(wake))
    {
    }

    bool send(const char *data, size_t len) override
    {
        {
            std::lock_guard<std::mutex> lock(holder_->asyncMutex);
            if (holder_->asyncClosed)
            {
                return false;
            }
            if (holder_->asyncPending.size() - holder_->asyncOffset + len >
                kAsyncPendingCap)
            {
                return false;
            }
            holder_->asyncPending.append(data, len);
        }
        wakeLoop();
        return true;
    }

    std::size_t pendingBytes() const override
    {
        std::lock_guard<std::mutex> lock(holder_->asyncMutex);
        return holder_->asyncPending.size() - holder_->asyncOffset;
    }

    void close() override
    {
        {
            std::lock_guard<std::mutex> lock(holder_->asyncMutex);
            holder_->asyncClosed = true;
        }
        wakeLoop();
    }

  private:
    void wakeLoop()
    {
        if (!wake_)
        {
            return;
        }
        if (loop_)
        {
            loop_->runInLoop(wake_);
        }
        else
        {
            wake_();
        }
    }

    std::shared_ptr<Http3ResponseHolder> holder_;
    ultrantor::EventLoop *loop_;
    std::function<void()> wake_;
};

}

struct Http3Server::Http3StreamState
{
    int64_t streamId{0};
    QuicConnection *ownerConn{nullptr};
    HttpRequestImplPtr req;
    bool headersDone{false};
    bool trailers{false};
    bool dispatched{false};
    bool responded{false};
    bool isHead{false};
    bool methodSeen{false};
    bool pathSeen{false};
    bool authoritySeen{false};
    bool badMethod{false};
    bool discardBody{false};
    bool hasError{false};
    HttpStatusCode errorStatus{k400BadRequest};
    std::size_t bodyBytesStored{0};
    std::size_t headerCount{0};
    std::size_t headerBytes{0};
    std::string headerScratch;
    ultrantor::TimerId deadlineTimerId{ultrantor::InvalidTimerId};
    bool deadlineArmed{false};
    uint64_t deadlineGeneration{0};
    std::shared_ptr<Http3ResponseHolder> dataHolder;
};

struct Http3Server::QuicConnection
    : public std::enable_shared_from_this<QuicConnection>
{
    struct PendingDatagram
    {
        std::string bytes;
        uint32_t ecn{0};
    };

    ngtcp2_conn *quicConn{nullptr};
    nghttp3_conn *http3Conn{nullptr};
    Http3Server *owner{nullptr};
    ultrantor::EventLoop *loop{nullptr};
    ultrantor::InetAddress listenAddr;

    gnutls_session_t tlsSession{nullptr};
    ngtcp2_crypto_conn_ref cryptoRef{};
    ngtcp2_path_storage pathStorage{};
    unsigned char peerRaw[sizeof(struct sockaddr_storage)]{};
    unsigned int peerRawLen{0};
    ultrantor::InetAddress peerAddr;
    bool peerSet{false};

    std::string scidKey;
    std::string clientDcidKey;

    std::array<unsigned char, kPacketBufSize> packetBuf{};
    std::deque<PendingDatagram> pendingOut;
    std::size_t pendingBytes{0};

    uint64_t createdNs{0};
    bool handshakeDone{false};
    bool http3Bound{false};
    bool pumping{false};
    bool writePending{false};
    bool inRead{false};
    bool destroyed{false};
    bool fatalPending{false};
    bool wantPumpOnDrain{false};
    bool peerGoaway{false};
    int64_t peerGoawayId{0};

    uint64_t expiryGeneration{0};
    uint64_t scheduledExpiryNs{0};
    ultrantor::TimerId expiryTimer{ultrantor::InvalidTimerId};
    bool expiryArmed{false};

    std::size_t aggregateBodyBytes{0};
    std::size_t aggregateCapBytes{0};
    uint64_t nextDeadlineGeneration{0};

    std::unordered_map<int64_t, std::shared_ptr<Http3StreamState>> streams;

    // Pooled response holders with retained arena/async capacity,
    // mirroring the HTTP/2 session pools. Retention honors the same
    // ceilings as the aggregate cap (16 MiB default, explicit
    // retained budget when configured) so pooled bytes stay inside
    // the per-connection budget instead of beside it.
    std::vector<Http3ResponseHolder *> holderPool;
    std::size_t pooledHolderBytes{0};
    bool holderPoolClosed{false};
    static constexpr std::size_t kHolderPoolCap = 128;
    static constexpr std::size_t kHolderPoolRetainedCap = 16 * 1024 * 1024;

    ~QuicConnection()
    {
        closeHolderPool();
    }
    std::size_t holderPoolRetainedCap() const
    {
        std::size_t cap = kHolderPoolRetainedCap;
        if (aggregateCapBytes > 0 && aggregateCapBytes < cap)
            cap = aggregateCapBytes;
        return cap;
    }
    static std::size_t holderRetainedBytes(const Http3ResponseHolder *p)
    {
        return p->asyncPending.capacity() + p->headerArena.capacity();
    }
    static void resetResponseHolder(Http3ResponseHolder *p)
    {
        p->kind = Http3ResponseHolder::Kind::kEmpty;
        p->keepAliveResp.reset();
        p->bodyView = std::string_view{};
        p->offset = 0;
        if (p->file.is_open())
        {
            p->file.close();
        }
        p->remaining = 0;
        p->retainedChunks.clear();
        p->offeredBytes = 0;
        p->ackedBytes = 0;
        p->retiredBytes = 0;
        p->streamCallback = {};
        p->streamFinished = false;
        {
            std::lock_guard<std::mutex> lock(p->asyncMutex);
            p->asyncPending.clear();
            p->asyncOffset = 0;
            p->asyncClosed = false;
            if (p->asyncPending.capacity() > 256 * 1024)
            {
                std::string{}.swap(p->asyncPending);
            }
        }
        p->headerArena.clear();
        if (p->headerArena.capacity() > 256 * 1024)
        {
            std::string{}.swap(p->headerArena);
        }
        p->nvs.clear();
    }
    std::shared_ptr<Http3ResponseHolder> acquireResponseHolder()
    {
        Http3ResponseHolder *raw = nullptr;
        if (!holderPool.empty())
        {
            raw = holderPool.back();
            holderPool.pop_back();
            const std::size_t retained = holderRetainedBytes(raw);
            pooledHolderBytes =
                pooledHolderBytes >= retained ? pooledHolderBytes - retained
                                              : 0;
        }
        else
        {
            raw = new Http3ResponseHolder();
        }
        auto deleter = [weakSelf = weak_from_this()](
                           Http3ResponseHolder *p) {
            if (auto conn = weakSelf.lock())
            {
                conn->releaseResponseHolder(p);
            }
            else
            {
                delete p;
            }
        };
        return std::shared_ptr<Http3ResponseHolder>(raw, deleter);
    }
    void releaseResponseHolder(Http3ResponseHolder *p)
    {
        if (holderPoolClosed)
        {
            delete p;
            return;
        }
        resetResponseHolder(p);
        const std::size_t bytes = holderRetainedBytes(p);
        if (holderPool.size() < kHolderPoolCap &&
            pooledHolderBytes + bytes <= holderPoolRetainedCap())
        {
            pooledHolderBytes += bytes;
            holderPool.push_back(p);
        }
        else
        {
            delete p;
        }
    }
    void closeHolderPool()
    {
        holderPoolClosed = true;
        for (auto *p : holderPool)
        {
            delete p;
        }
        holderPool.clear();
        pooledHolderBytes = 0;
    }
};

namespace
{

using QuicConnection = Http3Server::QuicConnection;
using Http3StreamState = Http3Server::Http3StreamState;

std::shared_ptr<Http3StreamState> findStream(QuicConnection *conn,
                                             int64_t streamId)
{
    if (!conn)
    {
        return nullptr;
    }
    auto it = conn->streams.find(streamId);
    return it == conn->streams.end() ? nullptr : it->second;
}

void setStreamError(const std::shared_ptr<Http3StreamState> &state,
                    HttpStatusCode code)
{
    if (state && !state->hasError)
    {
        state->hasError = true;
        state->errorStatus = code;
    }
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

std::optional<size_t> fileBodyLength(HttpResponseImpl *respPtr)
{
    std::ifstream in(utils::toNativePath(respPtr->sendfileName()),
                     std::ifstream::binary | std::ifstream::ate);
    if (!in)
    {
        return std::nullopt;
    }
    const auto size = static_cast<uint64_t>(in.tellg());
    const uint64_t offset = respPtr->sendfileRange().first;
    if (offset > size)
    {
        return std::nullopt;
    }
    if (respPtr->sendfileRange().second != 0)
    {
        return static_cast<size_t>(
            (std::min)(uint64_t{respPtr->sendfileRange().second},
                       size - offset));
    }
    return static_cast<size_t>(size - offset);
}

bool openSendfile(HttpResponseImpl *respPtr, Http3ResponseHolder &holder)
{
    holder.file.open(utils::toNativePath(respPtr->sendfileName()),
                     std::ifstream::binary);
    if (!holder.file)
    {
        return false;
    }
    holder.file.seekg(0, std::ifstream::end);
    const uint64_t size = static_cast<uint64_t>(holder.file.tellg());
    const uint64_t offset = respPtr->sendfileRange().first;
    if (offset > size)
    {
        holder.file.close();
        return false;
    }
    uint64_t remaining = size - offset;
    if (respPtr->sendfileRange().second != 0)
    {
        remaining =
            (std::min)(remaining, uint64_t{respPtr->sendfileRange().second});
    }
    holder.file.seekg(static_cast<std::streamoff>(offset),
                      std::ifstream::beg);
    if (!holder.file)
    {
        holder.file.close();
        return false;
    }
    holder.remaining = remaining;
    return true;
}

void buildResponseHeaders(HttpResponseImpl *respPtr,
                          int status,
                          const std::optional<size_t> &knownLength,
                          Http3ResponseHolder &holder)
{
    auto &arena = holder.headerArena;
    struct FieldRef
    {
        std::size_t nameOff{0};
        std::size_t nameLen{0};
        std::size_t valueOff{0};
        std::size_t valueLen{0};
    };
    std::vector<FieldRef> fields;
    const auto &headers = respPtr->headers();
    fields.reserve(headers.size() + respPtr->cookies().size() + 4);
    const auto appendField = [&](const std::string &name,
                                 const std::string &value) {
        FieldRef ref{};
        ref.nameOff = arena.size();
        arena.append(name);
        ref.nameLen = name.size();
        ref.valueOff = arena.size();
        arena.append(value);
        ref.valueLen = value.size();
        fields.push_back(ref);
    };
    appendField(":status", std::to_string(status));
    const bool hasContentType =
        headers.find("content-type") != headers.end();
    const bool hasContentLength =
        headers.find("content-length") != headers.end();
    if (!hasContentType)
    {
        auto ct = respPtr->contentTypeString();
        if (!ct.empty())
        {
            appendField("content-type", ct);
        }
    }
    if (knownLength && !hasContentLength)
    {
        appendField("content-length", std::to_string(*knownLength));
    }

    static constexpr std::string_view kSkip[] = {
        "connection", "transfer-encoding", "keep-alive", "upgrade",
        "proxy-connection", "proxy-authorization", "te", "host",
        "content-length", "content-type",
    };
    for (const auto &kv : headers)
    {
        const std::string &name = kv.first;
        if (!name.empty() && name[0] == ':')
        {
            continue;
        }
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
        {
            continue;
        }
        if (!nghttp3_check_header_name(
                reinterpret_cast<const uint8_t *>(name.data()), name.size()) ||
            !nghttp3_check_header_value(
                reinterpret_cast<const uint8_t *>(kv.second.data()),
                kv.second.size()))
        {
            LOG_TRACE << "HTTP/3 skipping invalid response header " << name;
            continue;
        }
        appendField(name, kv.second);
    }
    if (hasContentLength)
    {
        appendField("content-length", headers.at("content-length"));
    }
    if (hasContentType)
    {
        appendField("content-type", headers.at("content-type"));
    }

    for (const auto &kv : respPtr->cookies())
    {
        std::string line = kv.second.cookieString();
        static constexpr std::string_view kPrefix = "Set-Cookie: ";
        static constexpr std::string_view kCrlf = "\r\n";
        if (line.rfind(kPrefix, 0) == 0)
        {
            line.erase(0, kPrefix.size());
        }
        if (!line.empty() && line.size() >= kCrlf.size() &&
            line.compare(line.size() - kCrlf.size(), kCrlf.size(), kCrlf) == 0)
        {
            line.resize(line.size() - kCrlf.size());
        }
        if (!line.empty())
        {
            appendField("set-cookie", line);
        }
    }

    auto &framework = HttpAppFrameworkImpl::instance();
    if (framework.sendServerHeader())
    {
        std::string value = framework.getServerHeaderString();
        while (!value.empty() &&
               (value.back() == '\r' || value.back() == '\n'))
        {
            value.pop_back();
        }
        static constexpr std::string kPrefix = "server: ";
        if (value.rfind(kPrefix, 0) == 0)
        {
            value.erase(0, kPrefix.size());
        }
        if (!value.empty())
        {
            appendField("server", value);
        }
    }
    if (framework.sendDateHeader())
    {
        appendField("date",
                    utils::getHttpFullDateStr(ultrantor::Date::date()));
    }

    // Fix up nv pointers only now that the arena will not grow
    // again for this response.
    holder.nvs.reserve(fields.size());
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
        holder.nvs.push_back(nv);
    }
}
nghttp3_ssize http3ReadData(nghttp3_conn *conn,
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
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    auto *state = static_cast<Http3StreamState *>(streamUserData);
    if (state == nullptr || !state->dataHolder)
    {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        return 0;
    }
    auto *holder = state->dataHolder.get();
    switch (holder->kind)
    {
        case Http3ResponseHolder::Kind::kEmpty:
            *pflags |= NGHTTP3_DATA_FLAG_EOF;
            return 0;
        case Http3ResponseHolder::Kind::kBuffer:
        {
            if (holder->offset >= holder->bodyView.size())
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                return 0;
            }
            const std::size_t avail = holder->bodyView.size() - holder->offset;
            const std::size_t n = (std::min)(avail, kIoChunkSize);
            vec[0].base = reinterpret_cast<uint8_t *>(
                const_cast<char *>(holder->bodyView.data() + holder->offset));
            vec[0].len = n;
            holder->offset += n;
            if (holder->offset >= holder->bodyView.size())
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
            }
            return 1;
        }
        case Http3ResponseHolder::Kind::kFile:
        {
            if (holder->remaining == 0)
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                return 0;
            }
            const std::size_t want64 =
                holder->remaining < kIoChunkSize
                    ? static_cast<std::size_t>(holder->remaining)
                    : kIoChunkSize;
            holder->retainedChunks.emplace_back();
            std::string &chunk = holder->retainedChunks.back();
            chunk.resize(want64);
            holder->file.read(chunk.data(),
                              static_cast<std::streamsize>(want64));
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
            vec[0].base = reinterpret_cast<uint8_t *>(chunk.data());
            vec[0].len = got;
            if (holder->remaining == 0)
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
            }
            return 1;
        }
        case Http3ResponseHolder::Kind::kStreamCallback:
        {
            if (holder->streamFinished || !holder->streamCallback)
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                return 0;
            }
            holder->retainedChunks.emplace_back();
            std::string &chunk = holder->retainedChunks.back();
            chunk.resize(kIoChunkSize);
            std::size_t n = 0;
            try
            {
                n = holder->streamCallback(chunk.data(), chunk.size());
            }
            catch (...)
            {
                holder->retainedChunks.pop_back();
                return NGHTTP3_ERR_CALLBACK_FAILURE;
            }
            if (n == 0)
            {
                holder->streamFinished = true;
                holder->retainedChunks.pop_back();
                try
                {
                    holder->streamCallback(nullptr, 0);
                }
                catch (...)
                {
                }
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                return 0;
            }
            if (n > chunk.size())
            {
                n = chunk.size();
            }
            chunk.resize(n);
            holder->offeredBytes += n;
            vec[0].base = reinterpret_cast<uint8_t *>(chunk.data());
            vec[0].len = n;
            return 1;
        }
        case Http3ResponseHolder::Kind::kAsyncStream:
        {
            std::lock_guard<std::mutex> lock(holder->asyncMutex);
            if (holder->asyncOffset < holder->asyncPending.size())
            {
                const std::size_t avail =
                    holder->asyncPending.size() - holder->asyncOffset;
                const std::size_t n = (std::min)(avail, kIoChunkSize);
                holder->retainedChunks.emplace_back(
                    holder->asyncPending.data() + holder->asyncOffset, n);
                std::string &chunk = holder->retainedChunks.back();
                holder->offeredBytes += n;
                vec[0].base = reinterpret_cast<uint8_t *>(chunk.data());
                vec[0].len = n;
                holder->asyncOffset += n;
                if (holder->asyncOffset >= holder->asyncPending.size())
                {
                    holder->asyncPending.clear();
                    holder->asyncOffset = 0;
                    if (holder->asyncClosed)
                    {
                        *pflags |= NGHTTP3_DATA_FLAG_EOF;
                    }
                }
                return 1;
            }
            if (holder->asyncClosed)
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                return 0;
            }
            return NGHTTP3_ERR_WOULDBLOCK;
        }
    }
    *pflags |= NGHTTP3_DATA_FLAG_EOF;
    return 0;
}
int http3AckedStreamData(nghttp3_conn *conn,
                         int64_t streamId,
                         uint64_t datalen,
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

int http3StreamClose(nghttp3_conn *conn,
                     int64_t streamId,
                     uint64_t appErrorCode,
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
        if (qc->owner)
        {
            qc->owner->disarmStreamDeadline(state);
        }
        if (qc->aggregateBodyBytes >= state->bodyBytesStored)
        {
            qc->aggregateBodyBytes -= state->bodyBytesStored;
        }
        else
        {
            qc->aggregateBodyBytes = 0;
        }
        if (state->dataHolder &&
            state->dataHolder->kind ==
                Http3ResponseHolder::Kind::kAsyncStream)
        {
            std::lock_guard<std::mutex> lock(state->dataHolder->asyncMutex);
            state->dataHolder->asyncClosed = true;
            state->dataHolder->asyncPending.clear();
            state->dataHolder->asyncOffset = 0;
        }
        qc->streams.erase(streamId);
    }
    return 0;
}

int http3RecvData(nghttp3_conn *conn,
                  int64_t streamId,
                  const uint8_t *data,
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
    if (!state || state->hasError || state->discardBody || state->dispatched)
    {
        return 0;
    }
    auto &req = state->req;
    if (!req)
    {
        return 0;
    }
    const std::size_t maxBody =
        HttpAppFrameworkImpl::instance().getClientMaxBodySize();
    const std::size_t received = req->realContentLength();
    if (received > maxBody || datalen > maxBody - received)
    {
        setStreamError(state, k413RequestEntityTooLarge);
        qc->owner->respondError(*qc, state);
        return 0;
    }
    if (auto declared = req->getContentLengthHeaderValue();
        declared && received + datalen > *declared)
    {
        setStreamError(state, k400BadRequest);
        qc->owner->respondError(*qc, state);
        return 0;
    }
    if (qc->aggregateBodyBytes > qc->aggregateCapBytes ||
        datalen > qc->aggregateCapBytes - qc->aggregateBodyBytes)
    {
        setStreamError(state, k413RequestEntityTooLarge);
        qc->owner->respondError(*qc, state);
        return 0;
    }
    qc->aggregateBodyBytes += datalen;
    state->bodyBytesStored += datalen;
    if (datalen == 0)
    {
        return 0;
    }
    if (!req->appendToBody(reinterpret_cast<const char *>(data), datalen))
    {
        setStreamError(state, k500InternalServerError);
        qc->owner->respondError(*qc, state);
        return 0;
    }
    return 0;
}

int http3DeferredConsume(nghttp3_conn *conn,
                         int64_t streamId,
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

int http3BeginHeaders(nghttp3_conn *conn,
                      int64_t streamId,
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
    if (findStream(qc, streamId))
    {
        return 0;
    }
    auto state = std::make_shared<Http3StreamState>();
    state->streamId = streamId;
    state->ownerConn = qc;
    auto req = std::make_shared<HttpRequestImpl>(qc->loop);
    req->setPeerAddr(qc->peerAddr);
    req->setLocalAddr(qc->listenAddr);
    req->setCreationDate(ultrantor::Date::date());
    req->setSecure(true);
    req->setVersion(Version::kHttp11);
    state->req = req;

    std::size_t maxStreams =
        HttpAppFrameworkImpl::instance().getHttp2MaxConcurrentStreams();
    if (maxStreams == 0)
    {
        maxStreams = 1;
    }
    const bool peerRefused =
        qc->peerGoaway &&
        qc->peerGoawayId != NGHTTP3_SHUTDOWN_NOTICE_PUSH_ID &&
        streamId >= qc->peerGoawayId;
    if (peerRefused || qc->streams.size() >= maxStreams)
    {
        setStreamError(state, k503ServiceUnavailable);
        state->discardBody = true;
    }
    qc->streams.emplace(streamId, state);
    const int rc = nghttp3_conn_set_stream_user_data(conn, streamId,
                                                     state.get());
    if (rc != 0)
    {
        qc->streams.erase(streamId);
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    qc->owner->armStreamDeadline(*qc, state);
    return 0;
}

int http3RecvHeaderImpl(QuicConnection *qc,
                        int64_t streamId,
                        nghttp3_rcbuf *name,
                        nghttp3_rcbuf *value,
                        bool isTrailer)
{
    auto state = findStream(qc, streamId);
    if (!state || state->hasError)
    {
        return 0;
    }
    auto &framework = HttpAppFrameworkImpl::instance();
    std::size_t maxCount = framework.getClientMaxHeaderCount();
    if (maxCount == 0)
    {
        maxCount = 100;
    }
    std::size_t maxBytes = framework.getClientMaxHeaderSectionSize();
    if (maxBytes == 0)
    {
        maxBytes = 64 * 1024;
    }
    ++state->headerCount;
    const nghttp3_vec nameVec = nghttp3_rcbuf_get_buf(name);
    const nghttp3_vec valueVec = nghttp3_rcbuf_get_buf(value);
    if (nameVec.base == nullptr || valueVec.base == nullptr)
    {
        setStreamError(state, k400BadRequest);
        return 0;
    }
    state->headerBytes += nameVec.len + valueVec.len + 4;
    if (state->headerCount > maxCount || state->headerBytes > maxBytes)
    {
        setStreamError(state, k431RequestHeaderFieldsTooLarge);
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
    auto &req = state->req;
    if (!req)
    {
        setStreamError(state, k400BadRequest);
        return 0;
    }
    if (hasControlChar(nameSv) || hasControlChar(valueSv))
    {
        bool bad = false;
        for (const unsigned char c : valueSv)
        {
            if ((c < 0x20 && c != '\t') || c == 0x7F)
            {
                bad = true;
                break;
            }
        }
        if (bad || hasControlChar(nameSv))
        {
            setStreamError(state, k400BadRequest);
            return 0;
        }
    }

    if (!nameSv.empty() && nameSv[0] == ':')
    {
        if (nameSv == ":method")
        {
            if (state->methodSeen ||
                !req->setMethod(valueSv.data(),
                                valueSv.data() + valueSv.size()))
            {
                state->badMethod = true;
                setStreamError(state, k400BadRequest);
            }
            state->methodSeen = true;
            state->isHead = (valueSv == "HEAD");
        }
        else if (nameSv == ":path")
        {
            if (hasControlChar(valueSv))
            {
                setStreamError(state, k400BadRequest);
                state->pathSeen = true;
                return 0;
            }
            if (state->pathSeen)
            {
                setStreamError(state, k400BadRequest);
            }
            const std::size_t q = valueSv.find('?');
            if (q == std::string_view::npos)
            {
                req->setPath(valueSv.data(), valueSv.data() + valueSv.size());
            }
            else
            {
                req->setPath(valueSv.data(), valueSv.data() + q);
                req->setQuery(valueSv.data() + q + 1,
                              valueSv.data() + valueSv.size());
            }
            state->pathSeen = true;
        }
        else if (nameSv == ":authority")
        {
            if (state->authoritySeen || valueSv.empty())
            {
                setStreamError(state, k400BadRequest);
            }
            else
            {
                state->authoritySeen = true;
                // Ingest through the arena-backed view path like
                // every other header on this stream, instead of the
                // materializing overload (which forced the whole
                // header map into existence on the first field).
                // Duplicate or invalid host values return false and
                // are rejected with 400, matching the HTTP/1 view
                // path duplicate-host rule.
                auto &line = state->headerScratch;
                line.clear();
                line.reserve(6 + valueSv.size());
                line.append("host: ");
                line.append(valueSv.data(), valueSv.size());
                if (!req->addHeader(std::string_view(line)))
                {
                    setStreamError(state, k400BadRequest);
                }
            }
        }
        else if (nameSv == ":scheme")
        {
        }
        else
        {
            setStreamError(state, k400BadRequest);
        }
        return 0;
    }
    if (nameSv == "connection" || nameSv == "transfer-encoding" ||
        nameSv == "keep-alive" || nameSv == "upgrade" ||
        nameSv == "proxy-connection" ||
        (nameSv == "te" && valueSv != "trailers"))
    {
        if (nameSv == "te")
        {
            return 0;
        }
        setStreamError(state, k400BadRequest);
        return 0;
    }
    auto &line = state->headerScratch;
    line.clear();
    line.reserve(nameSv.size() + 2 + valueSv.size());
    line.append(nameSv.data(), nameSv.size());
    line.append(": ");
    line.append(valueSv.data(), valueSv.size());
    if (!req->addHeader(std::string_view(line)))
    {
        setStreamError(state, k400BadRequest);
    }
    return 0;
}

int http3RecvHeader(nghttp3_conn *conn,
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
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    return http3RecvHeaderImpl(qc, streamId, name, value, false);
}

int http3EndHeaders(nghttp3_conn *conn,
                    int64_t streamId,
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
    if (auto declared = state->req->getContentLengthHeaderValue();
        declared && *declared > 0)
    {
        if (*declared >
            HttpAppFrameworkImpl::instance().getClientMaxBodySize())
        {
            setStreamError(state, k413RequestEntityTooLarge);
        }
        else if (!state->req->reserveBodySize(*declared))
        {
            setStreamError(state, k500InternalServerError);
        }
    }
    if (state->hasError)
    {
        qc->owner->respondError(*qc, state);
        return 0;
    }
    if (fin)
    {
        qc->owner->finishStream(*qc, state);
    }
    return 0;
}

int http3BeginTrailers(nghttp3_conn *conn,
                       int64_t streamId,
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

int http3RecvTrailer(nghttp3_conn *conn,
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
    auto *qc = static_cast<QuicConnection *>(connUserData);
    if (!qc || qc->destroyed)
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    return http3RecvHeaderImpl(qc, streamId, name, value, true);
}

int http3EndTrailers(nghttp3_conn *conn,
                     int64_t streamId,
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

int http3StopSending(nghttp3_conn *conn,
                     int64_t streamId,
                     uint64_t appErrorCode,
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

int http3EndStream(nghttp3_conn *conn,
                   int64_t streamId,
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

int http3ResetStream(nghttp3_conn *conn,
                     int64_t streamId,
                     uint64_t appErrorCode,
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

int http3Shutdown(nghttp3_conn *conn, int64_t id, void *connUserData)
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
int http3HandshakeCompleted(ngtcp2_conn *conn, void *userData)
{
    auto *qc = static_cast<QuicConnection *>(userData);
    if (!qc || qc->destroyed || !qc->quicConn || !qc->http3Conn ||
        qc->http3Bound)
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

int http3RecvStreamData(ngtcp2_conn *conn,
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
            conn, streamId, static_cast<uint64_t>(nread));
        ngtcp2_conn_extend_max_offset(conn, static_cast<uint64_t>(nread));
    }
    return 0;
}

int http3AckedStreamDataOffset(ngtcp2_conn *conn,
                               int64_t streamId,
                               uint64_t offset,
                               uint64_t datalen,
                               void *userData,
                               void *streamUserData)
{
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

int http3StreamOpen(ngtcp2_conn *conn, int64_t streamId, void *userData)
{
    (void)conn;
    (void)streamId;
    (void)userData;
    return 0;
}

int http3QuicStreamClose(ngtcp2_conn *conn,
                         uint32_t flags,
                         int64_t streamId,
                         uint64_t appErrorCode,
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
    const uint64_t code =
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

int http3QuicStreamReset(ngtcp2_conn *conn,
                         int64_t streamId,
                         uint64_t finalSize,
                         uint64_t appErrorCode,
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

void http3Rand(uint8_t *dest, std::size_t destlen,
               const ngtcp2_rand_ctx *randCtx)
{
    (void)randCtx;
    if (!fillRandom(dest, destlen))
    {
        static thread_local uint64_t state = 0;
        if (state == 0)
        {
            state = nowNs() ^ 0x9e3779b97f4a7c15ull;
        }
        for (std::size_t i = 0; i < destlen; ++i)
        {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            dest[i] = static_cast<uint8_t>(state >> 56);
        }
    }
}

int http3GetNewConnectionId(ngtcp2_conn *conn,
                            ngtcp2_cid *cid,
                            uint8_t *token,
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

int http3RemoveConnectionId(ngtcp2_conn *conn,
                            const ngtcp2_cid *cid,
                            void *userData)
{
    (void)conn;
    (void)cid;
    (void)userData;
    return 0;
}

int http3PathValidation(ngtcp2_conn *conn,
                        uint32_t flags,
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

int http3ExtendMaxStreamData(ngtcp2_conn *conn,
                             int64_t streamId,
                             uint64_t maxData,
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

int http3ExtendMaxStreams(ngtcp2_conn *conn, uint64_t maxStreams,
                          void *userData)
{
    (void)conn;
    (void)maxStreams;
    (void)userData;
    return 0;
}

int http3StreamStopSending(ngtcp2_conn *conn,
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

int http3RecvStatelessReset(ngtcp2_conn *conn,
                            const ngtcp2_pkt_stateless_reset *sr,
                            void *userData)
{
    (void)conn;
    (void)sr;
    (void)userData;
    return NGTCP2_ERR_CALLBACK_FAILURE;
}

ngtcp2_conn *getConnFromCryptoRef(ngtcp2_crypto_conn_ref *ref)
{
    if (ref == nullptr || ref->user_data == nullptr)
    {
        return nullptr;
    }
    auto *qc = static_cast<QuicConnection *>(ref->user_data);
    return qc ? qc->quicConn : nullptr;
}

}

Http3Server::Http3Server(ultrantor::EventLoop *loop,
                         const ultrantor::InetAddress &listenAddr,
                         std::string name,
                         Config config)
    : loop_(loop), listenAddr_(listenAddr), name_(std::move(name)),
      config_(std::move(config))
{
}

Http3Server::~Http3Server()
{
    if (started_)
    {
        stop();
    }
}

void Http3Server::start()
{
    if (started_)
    {
        return;
    }
#if defined(__linux__)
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
    if (beforeListenSetSockOptCallback_)
    {
        beforeListenSetSockOptCallback_(udpFd_);
    }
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

    std::memset(localAddrBuf_, 0, sizeof(localAddrBuf_));
    std::memcpy(localAddrBuf_, listenAddr_.getSockAddr(), addrLen);
    localAddrLen_ = static_cast<unsigned int>(addrLen);

    recvBuf_.assign(kRecvBufSize, 0);
    tlsCredentials_ = nullptr;
    if (config_.certFile.empty() || config_.keyFile.empty())
    {
        LOG_ERROR << "Http3Server[" << name_
                  << "] no certFile/keyFile configured; QUIC handshakes "
                     "will be rejected";
    }
    else
    {
        static std::once_flag gnutlsOnce;
        std::call_once(gnutlsOnce, []() {
            const int rc = gnutls_global_init();
            if (rc < 0)
            {
                LOG_ERROR << "Http3Server gnutls_global_init failed: "
                          << rc;
            }
        });
        gnutls_certificate_credentials_t cred = nullptr;
        int rc = gnutls_certificate_allocate_credentials(&cred);
        if (rc >= 0 && cred != nullptr)
        {
            rc = gnutls_certificate_set_x509_key_file(
                cred, config_.certFile.c_str(), config_.keyFile.c_str(),
                GNUTLS_X509_FMT_PEM);
        }
        if (rc < 0 || cred == nullptr)
        {
            LOG_ERROR << "Http3Server[" << name_
                      << "] loading cert/key failed: " << rc;
            if (cred != nullptr)
            {
                gnutls_certificate_free_credentials(cred);
            }
        }
        else
        {
            tlsCredentials_ = cred;
        }
    }
    if (config_.enableZeroRtt)
    {
        LOG_WARN << "Http3Server[" << name_
                 << "] enableZeroRtt requested but 0-RTT is not enabled; "
                    "early data is rejected";
    }

    udpChannel_ = std::make_unique<ultrantor::Channel>(loop_, udpFd_);
    udpChannel_->setReadCallback([this]() { onUdpReadable(); });
    udpChannel_->setWriteCallback([this]() { onUdpWritable(); });
    udpChannel_->enableReading();
    started_ = true;
    LOG_TRACE << "Http3Server[" << name_ << "] listening UDP on "
              << listenAddr_.toIpPort();
#else
    LOG_ERROR << "Http3Server[" << name_
              << "] requires Linux (fork invariant); not started";
#endif
}

void Http3Server::stop()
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
    if (tlsCredentials_ != nullptr)
    {
        gnutls_certificate_free_credentials(
            static_cast<gnutls_certificate_credentials_t>(tlsCredentials_));
        tlsCredentials_ = nullptr;
    }
}

void Http3Server::destroyConnection(
    const std::shared_ptr<QuicConnection> &conn)
{
    if (!conn || conn->destroyed)
    {
        return;
    }
    conn->destroyed = true;
    // Close the holder pool first: holders still referenced by
    // stream states are dropped by streams.clear() below and their
    // deleters must delete them instead of pooling them into a
    // dying connection.
    conn->closeHolderPool();

    if (loop_ != nullptr && conn->expiryArmed)
    {
        loop_->invalidateTimer(conn->expiryTimer);
        conn->expiryArmed = false;
        conn->expiryTimer = ultrantor::InvalidTimerId;
    }
    ++conn->expiryGeneration;

    for (auto &kv : conn->streams)
    {
        auto *state = kv.second.get();
        if (state && state->deadlineArmed)
        {
            if (loop_ != nullptr)
            {
                loop_->invalidateTimer(state->deadlineTimerId);
            }
            state->deadlineArmed = false;
            state->deadlineTimerId = ultrantor::InvalidTimerId;
        }
    }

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

std::shared_ptr<Http3Server::QuicConnection> Http3Server::createConnection(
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
    const std::size_t maxConns = config_.maxConnections != 0
                                     ? config_.maxConnections
                                     : kDefaultMaxConnections;
    if (connsByScid_.size() >= maxConns)
    {
        LOG_TRACE << "Http3Server[" << name_
                  << "] dropping Initial: connection cap reached";
        return nullptr;
    }

    ngtcp2_pkt_hd hd{};
    const int acceptRc =
        ngtcp2_accept(&hd, pkt, pktlen);
    if (acceptRc == NGTCP2_ERR_INVALID_ARGUMENT || acceptRc < 0)
    {
        if (acceptRc != NGTCP2_ERR_RETRY)
        {
            LOG_TRACE << "Http3Server[" << name_
                      << "] ngtcp2_accept rejected packet: " << acceptRc;
            return nullptr;
        }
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
            conn->peerAddr = ultrantor::InetAddress(
                *reinterpret_cast<const struct sockaddr_in *>(sa));
            conn->peerSet = true;
        }
        else if (sa->sa_family == AF_INET6 &&
                 senderAddrLen >= sizeof(sockaddr_in6))
        {
            conn->peerAddr = ultrantor::InetAddress(
                *reinterpret_cast<const struct sockaddr_in6 *>(sa));
            conn->peerSet = true;
        }
    }
    conn->cryptoRef.get_conn = &getConnFromCryptoRef;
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
        tls, GNUTLS_CRD_CERTIFICATE, tlsCredentials_);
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
    callbacks.handshake_completed = &http3HandshakeCompleted;
    callbacks.recv_version_negotiation = nullptr;
    callbacks.encrypt = &ngtcp2_crypto_encrypt_cb;
    callbacks.decrypt = &ngtcp2_crypto_decrypt_cb;
    callbacks.hp_mask = &ngtcp2_crypto_hp_mask_cb;
    callbacks.recv_stream_data = &http3RecvStreamData;
    callbacks.acked_stream_data_offset = &http3AckedStreamDataOffset;
    callbacks.stream_open = &http3StreamOpen;
    callbacks.stream_close = &http3QuicStreamClose;
    callbacks.recv_stateless_reset = &http3RecvStatelessReset;
    callbacks.recv_retry = nullptr;
    callbacks.extend_max_local_streams_bidi = nullptr;
    callbacks.extend_max_local_streams_uni = nullptr;
    callbacks.rand = &http3Rand;
    callbacks.get_new_connection_id = &http3GetNewConnectionId;
    callbacks.remove_connection_id = &http3RemoveConnectionId;
    callbacks.update_key = &ngtcp2_crypto_update_key_cb;
    callbacks.path_validation = &http3PathValidation;
    callbacks.select_preferred_addr = nullptr;
    callbacks.stream_reset = &http3QuicStreamReset;
    callbacks.extend_max_remote_streams_bidi = &http3ExtendMaxStreams;
    callbacks.extend_max_remote_streams_uni = &http3ExtendMaxStreams;
    callbacks.extend_max_stream_data = &http3ExtendMaxStreamData;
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
    callbacks.stream_stop_sending = &http3StreamStopSending;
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

    std::size_t maxStreams =
        HttpAppFrameworkImpl::instance().getHttp2MaxConcurrentStreams();
    if (maxStreams == 0)
    {
        maxStreams = 1;
    }
    const std::size_t maxBody =
        HttpAppFrameworkImpl::instance().getClientMaxBodySize();
    conn->aggregateCapBytes =
        (maxStreams > 0 &&
         maxBody > (std::numeric_limits<std::size_t>::max)() / maxStreams)
            ? (std::numeric_limits<std::size_t>::max)()
            : maxBody * maxStreams;
    {
        // Same default ceiling rationale as HTTP/2: the derived
        // aggregate (maxBody x maxStreams, ~100 MiB at stock defaults)
        // per connection multiplies with connection count. Honor an
        // explicit retained-bytes configuration when present.
        const size_t explicitBudget =
            HttpAppFrameworkImpl::instance().getHttp2MaxRetainedBytes();
        const size_t ceiling =
            explicitBudget > 0 ? explicitBudget : 16 * 1024 * 1024;
        if (conn->aggregateCapBytes > ceiling)
        {
            conn->aggregateCapBytes = ceiling;
        }
    }

    ngtcp2_transport_params params{};
    ngtcp2_transport_params_default(&params);
    params.original_dcid = hd.dcid;
    params.initial_max_stream_data_bidi_local = kInitialMaxStreamData;
    params.initial_max_stream_data_bidi_remote = kInitialMaxStreamData;
    params.initial_max_stream_data_uni = kInitialMaxStreamData;
    params.initial_max_data = kInitialMaxData;
    params.initial_max_streams_bidi = static_cast<uint64_t>(maxStreams);
    params.initial_max_streams_uni = 4;
    params.max_idle_timeout =
        static_cast<ngtcp2_duration>(config_.idleTimeout.count()) *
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
    h3callbacks.acked_stream_data = &http3AckedStreamData;
    h3callbacks.stream_close = &http3StreamClose;
    h3callbacks.recv_data = &http3RecvData;
    h3callbacks.deferred_consume = &http3DeferredConsume;
    h3callbacks.begin_headers = &http3BeginHeaders;
    h3callbacks.recv_header = &http3RecvHeader;
    h3callbacks.end_headers = &http3EndHeaders;
    h3callbacks.begin_trailers = &http3BeginTrailers;
    h3callbacks.recv_trailer = &http3RecvTrailer;
    h3callbacks.end_trailers = &http3EndTrailers;
    h3callbacks.stop_sending = &http3StopSending;
    h3callbacks.end_stream = &http3EndStream;
    h3callbacks.reset_stream = &http3ResetStream;
    h3callbacks.shutdown = &http3Shutdown;

    nghttp3_settings h3settings{};
    nghttp3_settings_default(&h3settings);
    {
        std::size_t maxField =
            HttpAppFrameworkImpl::instance().getClientMaxHeaderSectionSize();
        if (maxField == 0)
        {
            maxField = 64 * 1024;
        }
        h3settings.max_field_section_size = static_cast<uint64_t>(maxField);
    }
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
    nghttp3_conn_set_max_client_streams_bidi(
        conn->http3Conn, static_cast<uint64_t>(maxStreams));
    nghttp3_conn_set_max_concurrent_streams(conn->http3Conn, maxStreams);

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

bool Http3Server::handleIncomingDatagram(const unsigned char *senderAddr,
                                          unsigned int senderAddrLen,
                                          uint32_t ecn,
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
    const uint64_t ts = nowNs();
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
        static constexpr uint32_t kVersions[] = {NGTCP2_PROTO_VER_V1};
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
                conn->peerAddr = ultrantor::InetAddress(
                    *reinterpret_cast<const struct sockaddr_in *>(sa));
                conn->peerSet = true;
            }
            else if (sa->sa_family == AF_INET6 &&
                     senderAddrLen >= sizeof(sockaddr_in6))
            {
                conn->peerAddr = ultrantor::InetAddress(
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

void Http3Server::onUdpReadable()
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

void Http3Server::onUdpWritable()
{
    for (auto it = connsByScid_.begin(); it != connsByScid_.end();)
    {
        auto next = std::next(it);
        auto conn = it->second;
        sendPendingDatagrams(*conn);
        it = next;
    }
}

int Http3Server::sendOrQueueDatagram(QuicConnection &conn,
                                     const unsigned char *data,
                                     std::size_t datalen,
                                     uint32_t ecn)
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

void Http3Server::sendPendingDatagrams(QuicConnection &conn)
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

bool Http3Server::pumpConnection(QuicConnection &conn)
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
            (void)loop_->runAfter(0.0, [weakSelf]() {
                if (auto locked = weakSelf.lock())
                {
                    if (!locked->destroyed && locked->owner)
                    {
                        locked->owner->requestFlush(*locked);
                    }
                }
            });
        }
    }
    return progress;
}

void Http3Server::requestFlush(QuicConnection &conn)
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

void Http3Server::scheduleExpiry(QuicConnection &conn)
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
            conn.expiryTimer = ultrantor::InvalidTimerId;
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
        conn.expiryTimer = ultrantor::InvalidTimerId;
    }
    const uint64_t now = nowNs();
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
    const uint64_t generation = ++conn.expiryGeneration;
    auto weakSelf = conn.weak_from_this();
    conn.expiryTimer = loop_->runAfter(
        delaySec, [weakSelf, generation, this]() {
            if (auto locked = weakSelf.lock())
            {
                onExpiry(locked, generation);
            }
        });
    conn.scheduledExpiryNs = expiry;
    conn.expiryArmed = true;
}

void Http3Server::onExpiry(const std::shared_ptr<QuicConnection> &conn,
                           uint64_t generation)
{
    if (!conn || conn->destroyed || conn->quicConn == nullptr ||
        conn->expiryGeneration != generation)
    {
        return;
    }
    conn->expiryArmed = false;
    conn->expiryTimer = ultrantor::InvalidTimerId;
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

bool Http3Server::writeConnectionClose(QuicConnection &conn, int libErr)
{
    if (conn.destroyed || conn.quicConn == nullptr)
    {
        return false;
    }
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

void Http3Server::armStreamDeadline(
    QuicConnection &conn,
    const std::shared_ptr<Http3StreamState> &state)
{
    if (!state || conn.destroyed || loop_ == nullptr)
    {
        return;
    }
    const std::size_t timeout =
        HttpAppFrameworkImpl::instance().getRequestDeadlineTimeout();
    if (timeout == 0)
    {
        return;
    }
    const uint64_t generation = ++conn.nextDeadlineGeneration;
    state->deadlineGeneration = generation;
    const int64_t streamId = state->streamId;
    auto weakSelf = conn.weak_from_this();
    state->deadlineTimerId = loop_->runAfter(
        static_cast<double>(timeout),
        [weakSelf, streamId, generation, this]() {
            if (auto locked = weakSelf.lock())
            {
                onStreamDeadline(locked, streamId, generation);
            }
        });
    state->deadlineArmed = true;
}

void Http3Server::disarmStreamDeadline(
    const std::shared_ptr<Http3StreamState> &state)
{
    if (!state || !state->deadlineArmed)
    {
        return;
    }
    if (loop_ != nullptr)
    {
        loop_->invalidateTimer(state->deadlineTimerId);
    }
    state->deadlineArmed = false;
    state->deadlineTimerId = ultrantor::InvalidTimerId;
}

void Http3Server::onStreamDeadline(
    const std::shared_ptr<QuicConnection> &conn,
    int64_t streamId,
    uint64_t generation)
{
    if (!conn || conn->destroyed)
    {
        return;
    }
    auto state = findStream(conn.get(), streamId);
    if (!state || state->dispatched ||
        state->deadlineGeneration != generation)
    {
        return;
    }
    state->deadlineArmed = false;
    state->deadlineTimerId = ultrantor::InvalidTimerId;
    LOG_TRACE << "HTTP/3 stream " << streamId
              << " request deadline exceeded";
    setStreamError(state, k408RequestTimeout);
    respondError(*conn, state);
    if (conn->http3Conn && !conn->destroyed)
    {
        const int rc = nghttp3_conn_close_stream(
            conn->http3Conn, streamId, NGHTTP3_H3_REQUEST_CANCELLED);
        if (rc != 0 && rc != NGHTTP3_ERR_STREAM_NOT_FOUND)
        {
            LOG_TRACE << "HTTP/3 close on deadline failed: " << rc;
        }
        requestFlush(*conn);
    }
}

void Http3Server::respondError(
    QuicConnection &conn,
    const std::shared_ptr<Http3StreamState> &state)
{
    if (!state || state->responded || state->dispatched)
    {
        return;
    }
    state->discardBody = true;
    HttpResponsePtr resp;
    try
    {
        if (state->req)
        {
            resp = HttpAppFrameworkImpl::instance().getCustomErrorHandler()(
                state->errorStatus, state->req);
        }
    }
    catch (...)
    {
        resp.reset();
    }
    if (!resp)
    {
        resp = HttpResponse::newHttpResponse(state->errorStatus, CT_TEXT_HTML);
    }
    sendResponse(conn, state, resp);
}

void Http3Server::finishStream(
    QuicConnection &conn,
    const std::shared_ptr<Http3StreamState> &state)
{
    if (!state || state->dispatched || conn.destroyed)
    {
        return;
    }
    disarmStreamDeadline(state);
    state->dispatched = true;
    if (state->hasError)
    {
        state->dispatched = false;
        respondError(conn, state);
        return;
    }
    auto &req = state->req;
    if (!req || !state->headersDone || !state->methodSeen ||
        !state->pathSeen || state->badMethod || !state->authoritySeen ||
        req->getHeaderBy("host").empty())
    {
        if (req)
        {
            setStreamError(state, k400BadRequest);
            state->dispatched = false;
            respondError(conn, state);
        }
        return;
    }
    if (auto declared = req->getContentLengthHeaderValue();
        declared && req->realContentLength() != *declared)
    {
        setStreamError(state, k400BadRequest);
        state->dispatched = false;
        respondError(conn, state);
        return;
    }
    if (req->getHeaderBy("content-length").empty() &&
        req->realContentLength() > 0)
    {
        req->addHeader("content-length",
                       std::to_string(req->realContentLength()));
    }
    dispatchRequest(conn, state, req);
}

void Http3Server::dispatchRequest(
    QuicConnection &conn,
    const std::shared_ptr<Http3StreamState> &state,
    const HttpRequestImplPtr &req)
{
    if (conn.destroyed || !state || !req)
    {
        return;
    }
    auto self = conn.weak_from_this().lock();
    if (!self)
    {
        return;
    }
    HttpInternalForwardHelper::forwardHttp2(
        req, [self, state, this](const HttpResponsePtr &response) {
            if (self->destroyed || !response)
            {
                return;
            }
            auto *loop = self->loop;
            if (loop == nullptr)
            {
                return;
            }
            if (loop->isInLoopThread())
            {
                sendResponse(*self, state, response);
            }
            else
            {
                auto respCopy = response;
                loop->queueInLoop([self, state, respCopy, this]() {
                    if (!self->destroyed)
                    {
                        sendResponse(*self, state, respCopy);
                    }
                });
            }
        });
}

void Http3Server::sendResponse(
    QuicConnection &conn,
    const std::shared_ptr<Http3StreamState> &state,
    const HttpResponsePtr &response)
{
    if (conn.destroyed || !conn.http3Conn || !response || !state)
    {
        return;
    }
    if (loop_ != nullptr)
    {
        loop_->assertInLoopThread();
    }
    if (state->responded)
    {
        LOG_ERROR << "Sending more than 1 final response for HTTP/3 "
                     "stream "
                  << state->streamId << ", ignoring later response";
        return;
    }
    auto *respImpl = static_cast<HttpResponseImpl *>(response.get());
    const int status = static_cast<int>(respImpl->statusCode());

    if (status >= 100 && status < 200 &&
        status != static_cast<int>(k101SwitchingProtocols))
    {
        char statusBuf[8]{};
        const auto conv =
            std::to_chars(statusBuf, statusBuf + sizeof(statusBuf), status);
        const std::size_t statusLen =
            static_cast<std::size_t>(conv.ptr - statusBuf);
        nghttp3_nv nv{};
        nv.name = reinterpret_cast<uint8_t *>(
            const_cast<char *>(":status"));
        nv.value = reinterpret_cast<uint8_t *>(statusBuf);
        nv.namelen = 7;
        nv.valuelen = statusLen;
        nv.flags = NGHTTP3_NV_FLAG_NONE;
        const int rc = nghttp3_conn_submit_info(conn.http3Conn,
                                                state->streamId, &nv, 1);
        if (rc != 0)
        {
            LOG_TRACE << "nghttp3_conn_submit_info failed on stream "
                      << state->streamId << ": " << rc;
        }
        requestFlush(conn);
        return;
    }
    if (status == static_cast<int>(k101SwitchingProtocols))
    {
        LOG_ERROR << "HTTP/3: 101 response not supported on stream "
                  << state->streamId << ", closing stream";
        state->responded = true;
        const int rc = nghttp3_conn_close_stream(
            conn.http3Conn, state->streamId, NGHTTP3_H3_INTERNAL_ERROR);
        if (rc != 0 && rc != NGHTTP3_ERR_STREAM_NOT_FOUND)
        {
            LOG_TRACE << "nghttp3_conn_close_stream(101) failed: " << rc;
        }
        requestFlush(conn);
        return;
    }

    auto holder = conn.acquireResponseHolder();

    if (respImpl->asyncStreamCallback() && !state->isHead &&
        respImpl->contentLengthIsAllowed())
    {
        holder->kind = Http3ResponseHolder::Kind::kAsyncStream;
        state->responded = true;
        buildResponseHeaders(respImpl, status, std::nullopt, *holder);
        state->dataHolder = holder;
        nghttp3_data_reader dr{};
        dr.read_data = &http3ReadData;
        const int rc = nghttp3_conn_submit_response(
            conn.http3Conn, state->streamId, holder->nvs.data(),
            holder->nvs.size(), &dr);
        if (rc != 0)
        {
            LOG_TRACE << "nghttp3_conn_submit_response(async) failed on "
                         "stream "
                      << state->streamId << ": " << rc << ", closing";
            const int crc = nghttp3_conn_close_stream(
                conn.http3Conn, state->streamId, NGHTTP3_H3_INTERNAL_ERROR);
            if (crc != 0 && crc != NGHTTP3_ERR_STREAM_NOT_FOUND)
            {
                LOG_TRACE << "nghttp3_conn_close_stream(async) failed: "
                          << crc;
            }
            requestFlush(conn);
            return;
        }
        const int64_t streamId = state->streamId;
        auto *loopPtr = loop_;
        auto wake = [weakSelf = conn.weak_from_this(), streamId, loopPtr]() {
            auto wakeFn = [weakSelf, streamId]() {
                if (auto locked = weakSelf.lock())
                {
                    if (!locked->destroyed && locked->http3Conn)
                    {
                        const int rc = nghttp3_conn_resume_stream(
                            locked->http3Conn, streamId);
                        if (rc != 0 &&
                            rc != NGHTTP3_ERR_STREAM_NOT_FOUND)
                        {
                            LOG_TRACE << "nghttp3_conn_resume_stream "
                                         "failed: "
                                      << rc;
                        }
                        if (locked->owner)
                        {
                            locked->owner->requestFlush(*locked);
                        }
                    }
                }
            };
            if (loopPtr)
            {
                loopPtr->runInLoop(wakeFn);
            }
            else
            {
                wakeFn();
            }
        };
        auto responseStream = std::make_unique<ResponseStream>(
            std::make_unique<Http3AsyncStream>(holder, loopPtr,
                                               std::move(wake)));
        responseStream->setRawMode(true);
        respImpl->asyncStreamCallback()(std::move(responseStream));
        requestFlush(conn);
        return;
    }

    HttpResponsePtr resp = response;
    auto *respPtr = respImpl;
    const bool bodyAllowed = respPtr->contentLengthIsAllowed();
    std::optional<size_t> knownLength;
    if (!bodyAllowed || state->isHead)
    {
        holder->kind = Http3ResponseHolder::Kind::kEmpty;
        if (bodyAllowed && state->isHead)
        {
            if (respPtr->streamCallback())
            {
                knownLength.reset();
            }
            else if (!respPtr->sendfileName().empty())
            {
                knownLength = fileBodyLength(respPtr);
            }
            else
            {
                knownLength = respPtr->getBody().size();
            }
        }
    }
    else if (respPtr->streamCallback())
    {
        holder->kind = Http3ResponseHolder::Kind::kStreamCallback;
        holder->streamCallback = respPtr->streamCallback();
    }
    else if (!respPtr->sendfileName().empty())
    {
        if (openSendfile(respPtr, *holder))
        {
            holder->kind = Http3ResponseHolder::Kind::kFile;
            knownLength = static_cast<size_t>(holder->remaining);
        }
        else
        {
            resp = HttpResponse::newHttpResponse(k500InternalServerError,
                                                 CT_TEXT_HTML);
            respPtr = static_cast<HttpResponseImpl *>(resp.get());
            holder->kind = Http3ResponseHolder::Kind::kEmpty;
        }
    }
    else
    {
        holder->kind = Http3ResponseHolder::Kind::kBuffer;
        holder->keepAliveResp = resp;
        holder->bodyView =
            respPtr->getBodyLength() == 0
                ? std::string_view{}
                : respPtr->getBody();
        knownLength = holder->bodyView.size();
    }

    state->responded = true;
    buildResponseHeaders(respPtr, status, knownLength, *holder);
    state->dataHolder = holder;

    nghttp3_data_reader dr{};
    dr.read_data = &http3ReadData;
    const int rc = nghttp3_conn_submit_response(
        conn.http3Conn, state->streamId, holder->nvs.data(),
        holder->nvs.size(), &dr);
    if (rc != 0)
    {
        LOG_TRACE << "nghttp3_conn_submit_response failed on stream "
                  << state->streamId << ": " << rc << ", closing";
        const int crc = nghttp3_conn_close_stream(
            conn.http3Conn, state->streamId, NGHTTP3_H3_INTERNAL_ERROR);
        if (crc != 0 && crc != NGHTTP3_ERR_STREAM_NOT_FOUND)
        {
            LOG_TRACE << "nghttp3_conn_close_stream failed: " << crc;
        }
    }
    requestFlush(conn);
}

std::string Http3Server::altSvcHeaderValue(uint16_t udpPort,
                                           uint64_t maxAgeSeconds)
{
    if (udpPort == 0)
    {
        return {};
    }
    return "h3=\":" + std::to_string(udpPort) +
           "\"; ma=" + std::to_string(maxAgeSeconds);
}

}

#endif
