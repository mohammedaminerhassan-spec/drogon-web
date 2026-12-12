#include "Http3Server.h"

// Skeleton translation unit (WORKPLAN DEV batch 3, row U5; design in
// docs/HTTP3-DESIGN.md). Compiles to an empty TU when USE_HTTP3 is not
// defined. When defined, the coordinator's CMake has already located
// ngtcp2/nghttp3/picotls; the socket/loop wiring below is real, and
// every QUIC call site is a numbered TODO at its integration point.
// Symbol names in TODO comments are [UNVERIFIED] until checked against
// the pinned headers at milestone M0 - do not code from memory.

#ifdef USE_HTTP3

#include <trantor/utils/Logger.h>
#include <cerrno>
#include <cstring>
#include <utility>

#if defined(__linux__)
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

// Included for the exact integration points referenced in
// dispatchRequest()/sendResponse() below. The forward() seam itself is
// only called from milestone M2 onward.
// #include "../HttpServer.h"        // HttpInternalForwardHelper::forward
// #include "../HttpRequestImpl.h"   // setMethod/setPath/addHeader/stream*
// #include "../HttpResponseImpl.h"  // headers()/cookies()/getBodyData()
// #include "../HttpAppFrameworkImpl.h"  // limits, handleSessionForResponse
// #include "../AOPAdvice.h"         // passPreSendingAdvices

// ngtcp2/nghttp3 headers: included for real because USE_HTTP3 is only
// defined by CMake after these libraries are found (macro contract in
// Http3Server.h). Header paths are high-confidence for 1.x installs
// (include/ngtcp2/ngtcp2.h, include/nghttp3/nghttp3.h) - still confirm
// against the pinned build at M0.
#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
// [UNVERIFIED - picotls crypto-helper include path/name, confirm at M0]
// #include <ngtcp2/ngtcp2_crypto.h>
// #include <ngtcp2/ngtcp2_crypto_picotls.h>
// #include <picotls.h>

namespace drogon
{

struct Http3Server::QuicConnection
{
    // Type names ngtcp2_conn / nghttp3_conn are confident (public
    // typedefs in ngtcp2.h / nghttp3.h of every 1.x release). Ownership:
    // this struct owns both pointers; the .cc deletes them in reverse
    // creation order. TODO(M1): exact create/free pairing per pinned
    // headers ([UNVERIFIED] ngtcp2_conn_new_server/ngtcp2_conn_del,
    // nghttp3_conn_server_new/nghttp3_conn_del signatures).
    ngtcp2_conn *quicConn{nullptr};
    nghttp3_conn *http3Conn{nullptr};
    Http3Server *owner{nullptr};
    trantor::InetAddress peerAddr;
    std::string scid;  // raw bytes, from getrandom(2) - never rand()
    trantor::TimerId expiryTimer{trantor::InvalidTimerId};
    // TODO(M2): per-stream state keyed by stream id (int64 per ngtcp2):
    // owned HttpRequestImplPtr while DATA accumulates (or stream-mode
    // reader push), response-started atomic mirroring PendingResponse
    // (HttpServer.cc:76-80), HEAD flag (design §5.1).
};

Http3Server::Http3Server(trantor::EventLoop *loop,
                         const trantor::InetAddress &listenAddr,
                         std::string name,
                         Config config)
    : loop_(loop), listenAddr_(listenAddr), name_(std::move(name)),
      config_(std::move(config))
{
}

Http3Server::~Http3Server() = default;

void Http3Server::start()
{
    if (started_)
    {
        return;
    }
#if defined(__linux__)
    // Real UDP socket wiring (design §4.2). trantor's Socket factory is
    // TCP-only (inner/Socket.h:17-34), so create the datagram socket
    // directly and register it as a plain Channel on our loop.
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
    if (beforeListenSetSockOptCallback_)
    {
        beforeListenSetSockOptCallback_(udpFd_);
    }
    // TODO(M1): SO_RCVBUF burst sizing (design §4.5), UDP_GRO opt-in is
    // a measured perf-stage item only (design §4.4) - never enable here.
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
    udpChannel_ = std::make_unique<trantor::Channel>(loop_, udpFd_);
    udpChannel_->setReadCallback([this]() { onUdpReadable(); });
    udpChannel_->setWriteCallback([this]() { onUdpWritable(); });
    udpChannel_->enableReading();
    started_ = true;
    LOG_TRACE << "Http3Server[" << name_ << "] listening UDP on "
              << listenAddr_.toIpPort();
    // TODO(M1): build picotls context from config_.certFile/keyFile
    // (ALPN "h3"), create the ngtcp2 server settings/callbacks object
    // ([UNVERIFIED] ngtcp2_settings / ngtcp2_crypto_picotls_* entry
    // points), and arm the first expiry timer.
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
    // TODO(M1/M2): graceful drain before close - ask ngtcp2 for
    // CONNECTION_CLOSE ([UNVERIFIED] ngtcp2_conn_close/shutdown_stream
    // names) and let HttpServer::drainRequests-style accounting finish;
    // force-deleting connections here drops in-flight responses.
    connsByDcid_.clear();
}

void Http3Server::onUdpReadable()
{
    // TODO(M1) exact sequence (design §4.2):
    // 1. loop recvmsg(udpFd_, ...) until EAGAIN, bounded batch per call;
    //    drop datagrams >64KiB before any library call (design §4.5).
    // 2. route by DCID in connsByDcid_; Long Header Initial + miss =>
    //    create QuicConnection (respect maxConnections + per-IP limit,
    //    design §4.5); Short Header + miss => drop.
    // 3. feed bytes via [UNVERIFIED] ngtcp2_conn_read_pkt(conn, &pi,
    //    data, len, timestamp) - peer addr goes in pkt_info.
    // 4. stateless Retry/address validation via ngtcp2 callbacks
    //    ([UNVERIFIED] retry-token callback names) - never disabled.
    // 5. after each feed: pumpConnection(conn) then scheduleExpiry(conn).
    // 6. migration: drop packets for a known DCID from an unknown path
    //    (design §4.5) until path validation is deliberately designed.
}

void Http3Server::onUdpWritable()
{
    // TODO(M1): drain pending output (sendPendingDatagrams on every
    // connection with pending packets), then disableWriting() when the
    // queues are empty. Output is normally produced synchronously from
    // onUdpReadable()/pumpConnection(), so EPOLLOUT is the EAGAIN path.
}

bool Http3Server::pumpConnection(QuicConnection &conn)
{
    (void)conn;
    // TODO(M1): pull nghttp3 output ([UNVERIFIED] nghttp3_conn_writev_
    // stream) into ngtcp2 ([UNVERIFIED] ngtcp2_conn_writev_stream),
    // then sendPendingDatagrams(conn); return "progress made" so the
    // caller loops until WOULD_BLOCK. All calls on loop_ thread only.
    return false;
}

void Http3Server::sendPendingDatagrams(QuicConnection &conn)
{
    (void)conn;
    // TODO(M1 basic sendmsg loop; M4 sendmmsg batching + UDP_SEGMENT
    // GSO cmsg behind the same seam - [UNVERIFIED] ngtcp2 GSO flags).
    // On EAGAIN: udpChannel_->enableWriting() and resume in
    // onUdpWritable(); on hard error: schedule connection close.
}

void Http3Server::scheduleExpiry(QuicConnection &conn)
{
    (void)conn;
    // TODO(M1): [UNVERIFIED] ngtcp2_conn_get_expiry /
    // ngtcp2_conn_handle_expiry - invalidateTimer(conn.expiryTimer),
    // then runAfter(delta) re-entering pumpConnection(conn). Idle
    // timeout from config_.idleTimeout mirrors
    // HttpAppFrameworkImpl::getIdleConnectionTimeout().
}

void Http3Server::dispatchRequest(int64_t streamId,
                                  const HttpRequestImplPtr &req)
{
    (void)streamId;
    (void)req;
    // TODO(M2) (design §5.1/§5.2):
    // 1. req fields were filled by nghttp3 callbacks (begin_headers /
    //    recv_header): setMethod(:method), setPath+setQuery(:path),
    //    addHeader for regular fields + :authority->host, setSecure(true),
    //    setPeerAddr/setLocalAddr/setCreationDate, leave the
    //    TcpConnection pointer null (design §1 gap 2).
    // 2. HEAD: rewrite to GET + remember header-only rendering here
    //    (the TCP logic at HttpServer.cc:422-426 does not run for H3).
    // 3. call HttpInternalForwardHelper::forward(req, callback) where
    //    callback hops to loop_ via runInLoop if needed, claims the
    //    per-stream response-started atomic once, then sendResponse().
    // 4. stream mode (M4): streamStart() before forward(), DATA pushes
    //    via the RequestStreamReader, streamFinish()/streamError() on
    //    end-of-stream/reset (HttpRequestImpl.h:625-631).
}

void Http3Server::sendResponse(int64_t streamId, const HttpResponsePtr &resp)
{
    (void)streamId;
    (void)resp;
    // TODO(M2) (design §5.3) - replicate the handleResponse tail:
    // 1. HttpAppFrameworkImpl::handleSessionForResponse(req, resp)
    //    (decl HttpAppFrameworkImpl.h:692; called at HttpServer.cc:869).
    // 2. AopAdvice::passPreSendingAdvices(req, resp) (HttpServer.cc:873).
    // 3. compression decision as in getCompressedResponse
    //    (HttpServer.cc:91-94, 875) without renderToBuffer().
    // 4. build nghttp3 header list from HttpResponseImpl::headers()
    //    (lowercase keys) + cookies() as set-cookie, dropping
    //    hop-by-hop fields (connection, transfer-encoding except
    //    trailers, upgrade, keep-alive); strip content-length unless
    //    the body length is known exactly.
    // 5. submit via [UNVERIFIED] nghttp3_conn_submit_response(streamId,
    //    nva, ...); buffered body as DATA+FIN. streamCallback pull,
    //    sendfile-as-DATA and the async-stream adapter are M4
    //    (design §5.3) - asyncStreamCallback must be rejected with a
    //    logged fallback, never silently dropped, until then.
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

}  // namespace drogon

#endif  // USE_HTTP3
