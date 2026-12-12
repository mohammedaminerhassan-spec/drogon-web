#pragma once

// Http3Server skeleton (WORKPLAN DEV batch 3, row U5). See
// docs/HTTP3-DESIGN.md for the full design.
//
// This header compiles to NOTHING when USE_HTTP3 is not defined: the
// coordinator's CMake must define USE_HTTP3 only after ngtcp2, nghttp3
// and picotls have been found (pinned source builds on Ubuntu 22.04;
// the jammy apt packages are draft-era 0.1.x and must not be used).
// There is deliberately no functional QUIC in this skeleton: the UDP
// socket + EventLoop wiring in the .cc is real, every ngtcp2/nghttp3
// call site is a TODO marker at the exact integration point.

#ifdef USE_HTTP3

#include "../impl_forwards.h"
#include <trantor/net/Channel.h>
#include <trantor/net/EventLoop.h>
#include <trantor/net/InetAddress.h>
#include <trantor/utils/NonCopyable.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

namespace drogon
{

// Parallel sibling of HttpServer (lib/src/HttpServer.h), NOT a subclass:
// HttpServer owns a trantor::TcpServer and is TCP-coupled end to end.
// Http3Server owns one non-blocking UDP socket wrapped in a
// trantor::Channel on its EventLoop. One instance per ioLoop mirrors
// ListenerManager's Linux branch (lib/src/ListenerManager.cc:67-135);
// milestone 1 may run a single instance on the main loop (design §4.3).
class Http3Server : public trantor::NonCopyable
{
  public:
    // Internal configuration. certFile/keyFile reuse the framework SSL
    // path semantics (same PEM files as the TCP TLSPolicy; picotls loads
    // them directly - there is no SSL_CTX on the QUIC path, and the
    // trantor OpenSSL provider cannot be reused, design §2).
    struct Config
    {
        std::string certFile;
        std::string keyFile;
        // 0 = framework default at integration time (design §6).
        std::size_t maxConnections{0};
        // Mirrors HttpAppFrameworkImpl idleConnectionTimeout_ default (60).
        std::chrono::seconds idleTimeout{60};
        // Default OFF, permanently, until a per-listener opt-in with a
        // ticket-key/replay design exists (design §7). Never flip this
        // default to make a benchmark look better.
        bool enableZeroRtt{false};
    };

    Http3Server(trantor::EventLoop *loop,
                const trantor::InetAddress &listenAddr,
                std::string name,
                Config config);
    // Out-of-line: QuicConnection is incomplete in this header.
    ~Http3Server();

    void start();
    void stop();

    const trantor::InetAddress &address() const
    {
        return listenAddr_;
    }

    bool listening() const
    {
        return started_;
    }

    void setBeforeListenSockOptCallback(std::function<void(int)> cb)
    {
        beforeListenSetSockOptCallback_ = std::move(cb);
    }

    // Value for an `Alt-Svc` response header advertising this UDP
    // listener, e.g. `h3=":443"; ma=86400`. Empty string when udpPort
    // is 0. Pure string logic (no QUIC types); the coordinator wires it
    // into HTTP/1.1 (and later HTTP/2) responses only while enabled.
    static std::string altSvcHeaderValue(uint16_t udpPort,
                                         uint64_t maxAgeSeconds);

  private:
    // Per-connection state. Complete definition lives in Http3Server.cc
    // and holds the ngtcp2_conn*/nghttp3_conn* pointers (type names
    // confident; every function signature is [UNVERIFIED] until checked
    // against the pinned headers at milestone M0 - design §9).
    struct QuicConnection;

    // Channel read callback: drain datagrams, route by DCID, feed
    // ngtcp2, drain output packets, reschedule expiry. TODO(M1).
    void onUdpReadable();
    // Channel write callback: enabled only while output is pending.
    // TODO(M1) together with sendPendingDatagrams().
    void onUdpWritable();
    // Feed one datagram / drive one connection after reads, submits
    // and expiries. TODO(M1/M2).
    bool pumpConnection(QuicConnection &conn);
    // Drain ngtcp2 output packets to sendmmsg/sendmsg (GSO cmsg later).
    // TODO(M1 basic, M4 GSO/GRO).
    void sendPendingDatagrams(QuicConnection &conn);
    // Map ngtcp2 next-expiry onto loop_->runAfter + invalidateTimer.
    // TODO(M1).
    void scheduleExpiry(QuicConnection &conn);
    // Hand a completed H3 request to drogon routing via
    // HttpInternalForwardHelper::forward (lib/src/HttpServer.h:139),
    // the same seam as the HTTP/2 round. TODO(M2).
    void dispatchRequest(int64_t streamId, const HttpRequestImplPtr &req);
    // Serialize an HttpResponsePtr onto an H3 stream. Must replicate
    // the handleResponse tail (session-for-response, pre-sending AOP,
    // compression) - HttpServer.cc:869-875 - and must NOT use
    // HttpResponseImpl::renderToBuffer (HTTP/1.1 wire format). TODO(M2).
    void sendResponse(int64_t streamId, const HttpResponsePtr &resp);

    trantor::EventLoop *loop_;
    trantor::InetAddress listenAddr_;
    std::string name_;
    Config config_;

    int udpFd_{-1};
    std::unique_ptr<trantor::Channel> udpChannel_;
    // Key: raw server-chosen DCID bytes (design §4.3). Bounded by
    // config_.maxConnections + idle expiry; never evict live handshakes.
    std::unordered_map<std::string, std::unique_ptr<QuicConnection>>
        connsByDcid_;
    std::function<void(int)> beforeListenSetSockOptCallback_;
    bool started_{false};
};

}  // namespace drogon

#endif  // USE_HTTP3
