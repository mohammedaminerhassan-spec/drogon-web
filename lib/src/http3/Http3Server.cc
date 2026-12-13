#include "Http3Server.h"
#ifdef USE_HTTP3
// Scaffold for the QUIC listener described in Http3Server.h. Only
// the Linux UDP socket setup and altSvcHeaderValue() are functional;
// the ngtcp2/nghttp3 pump and stream dispatch below are stubs.

#include <trantor/utils/Logger.h>
#include <cerrno>
#include <cstring>
#include <utility>

#if defined(__linux__)
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif
#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
namespace drogon
{

struct Http3Server::QuicConnection
{
    ngtcp2_conn *quicConn{nullptr};
    nghttp3_conn *http3Conn{nullptr};
    Http3Server *owner{nullptr};
    trantor::InetAddress peerAddr;
    std::string scid;
    trantor::TimerId expiryTimer{trantor::InvalidTimerId};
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
    connsByDcid_.clear();
}

void Http3Server::onUdpReadable()
{
}

void Http3Server::onUdpWritable()
{
}

bool Http3Server::pumpConnection(QuicConnection &conn)
{
    (void)conn;
    return false;
}

void Http3Server::sendPendingDatagrams(QuicConnection &conn)
{
    (void)conn;
}

void Http3Server::scheduleExpiry(QuicConnection &conn)
{
    (void)conn;
}

void Http3Server::dispatchRequest(int64_t streamId,
                                  const HttpRequestImplPtr &req)
{
    (void)streamId;
    (void)req;
}

void Http3Server::sendResponse(int64_t streamId, const HttpResponsePtr &resp)
{
    (void)streamId;
    (void)resp;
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
