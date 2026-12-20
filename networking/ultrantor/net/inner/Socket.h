#pragma once

#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/utils/Logger.h>
#include <cstring>
#include <stdexcept>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <fcntl.h>

namespace ultrantor
{
class Socket : NonCopyable
{
  public:
    static int createNonblockingSocketOrDie(int family)
    {
#ifdef __linux__
        int sock = ::socket(family,
                            SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                            IPPROTO_TCP);
#else
        int sock = static_cast<int>(::socket(family, SOCK_STREAM, IPPROTO_TCP));
        setNonBlockAndCloseOnExec(sock);
#endif
        if (sock < 0)
        {
            const int err = errno;
            LOG_SYSERR << "sockets::createNonblockingSocketOrDie";
            throw std::runtime_error(
                std::string("Failed to create nonblocking socket: ") +
                std::strerror(err));
        }
        LOG_TRACE << "sock=" << sock;
        return sock;
    }

    static int getSocketError(int sockfd)
    {
        int optval;
        socklen_t optlen = static_cast<socklen_t>(sizeof optval);
#ifdef _WIN32
        if (::getsockopt(
                sockfd, SOL_SOCKET, SO_ERROR, (char *)&optval, &optlen) < 0)
#else
        if (::getsockopt(sockfd, SOL_SOCKET, SO_ERROR, &optval, &optlen) < 0)
#endif
        {
            return errno;
        }
        else
        {
            return optval;
        }
    }

    static int connect(int sockfd, const InetAddress &addr)
    {
        if (addr.isIpV6())
            return ::connect(sockfd,
                             addr.getSockAddr(),
                             static_cast<socklen_t>(
                                 sizeof(struct sockaddr_in6)));
        else
            return ::connect(sockfd,
                             addr.getSockAddr(),
                             static_cast<socklen_t>(
                                 sizeof(struct sockaddr_in)));
    }

    static bool isSelfConnect(int sockfd);

    explicit Socket(int sockfd) : sockFd_(sockfd)
    {
    }
    ~Socket();
    void bindAddress(const InetAddress &localaddr);
    void listen();
    int accept(InetAddress *peeraddr);
    void closeWrite();
    int fd()
    {
        return sockFd_;
    }
    static struct sockaddr_in6 getLocalAddr(int sockfd);
    static struct sockaddr_in6 getPeerAddr(int sockfd);
    void setTcpNoDelay(bool on);
    void setReuseAddr(bool on);
    void setReusePort(bool on);
    void setKeepAlive(bool on);
    bool setZeroCopy(bool on);
    int getSocketError();

  protected:
    int sockFd_;

  public:
    static void setNonBlockAndCloseOnExec(int sockfd)
    {
#ifdef _WIN32
        u_long arg = 1;
        auto ret = ioctlsocket(sockfd, (long)FIONBIO, &arg);
        if (ret)
        {
            LOG_ERROR << "ioctlsocket error";
        }
#else
        int flags = ::fcntl(sockfd, F_GETFL, 0);
        flags |= O_NONBLOCK;
        int ret = ::fcntl(sockfd, F_SETFL, flags);
        flags = ::fcntl(sockfd, F_GETFD, 0);
        flags |= FD_CLOEXEC;
        ret = ::fcntl(sockfd, F_SETFD, flags);
        (void)ret;
#endif
    }
};

}
