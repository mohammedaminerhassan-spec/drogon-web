#include "Acceptor.h"
using namespace ultrantor;

#ifndef O_CLOEXEC
#define O_CLOEXEC O_NOINHERIT
#endif

Acceptor::Acceptor(EventLoop *loop,
                   const InetAddress &addr,
                   bool reUseAddr,
                   bool reUsePort)

    :
#ifndef _WIN32
      idleFd_(::open("/dev/null", O_RDONLY | O_CLOEXEC)),
#endif
      sock_(
          Socket::createNonblockingSocketOrDie(addr.getSockAddr()->sa_family)),
      addr_(addr),
      loop_(loop),
      acceptChannel_(loop, sock_.fd())
{
    sock_.setReuseAddr(reUseAddr);
    sock_.setReusePort(reUsePort);
    sock_.bindAddress(addr_);
    acceptChannel_.setReadCallback(std::bind(&Acceptor::readCallback, this));
    if (addr_.toPort() == 0)
    {
        addr_ = InetAddress{Socket::getLocalAddr(sock_.fd())};
    }
}
Acceptor::~Acceptor()
{
    if (loop_ != nullptr && loop_->isInLoopThread())
    {
        disableAccepting();
    }
    else if (!acceptChannel_.isNoneEvent())
    {
        // Only warn when the accept channel was never unregistered; callers
        // such as ~TcpServer disable acceptors before destruction.
        LOG_WARN << "Acceptor destroyed off its loop thread with an active "
                    "accept channel; skipping poller unregistration";
    }
#ifndef _WIN32
    ::close(idleFd_);
#endif
}
void Acceptor::listen()
{
    loop_->assertInLoopThread();
    if (beforeListenSetSockOptCallback_)
        beforeListenSetSockOptCallback_(sock_.fd());
    sock_.listen();
    acceptChannel_.enableReading();
}

void Acceptor::disableAccepting()
{
    if (!acceptChannel_.isNoneEvent())
    {
        acceptChannel_.disableAll();
        acceptChannel_.remove();
    }
}

void Acceptor::readCallback()
{
    static constexpr int kMaxAcceptsPerEvent = 256;
    for (int accepted = 0; accepted < kMaxAcceptsPerEvent; ++accepted)
    {
        InetAddress peer;
        int newsock = sock_.accept(&peer);
        if (newsock >= 0)
        {
            bool consumed = false;
            try
            {
                if (afterAcceptSetSockOptCallback_)
                    afterAcceptSetSockOptCallback_(newsock);
                if (newConnectionCallback_)
                {
                    newConnectionCallback_(newsock, peer);
                }
                else
                {
#ifndef _WIN32
                    ::close(newsock);
#else
                    closesocket(newsock);
#endif
                }
                consumed = true;
            }
            catch (...)
            {
                if (!consumed)
                {
#ifndef _WIN32
                    ::close(newsock);
#else
                    closesocket(newsock);
#endif
                }
                LOG_ERROR << "Acceptor: new-connection callback threw; "
                             "accepted fd closed";
            }
            continue;
        }
        const int savedErrno = errno;
        if (savedErrno == EAGAIN || savedErrno == EWOULDBLOCK)
        {
            break;
        }
        LOG_SYSERR << "Acceptor::readCallback";
#ifndef _WIN32
        if (savedErrno == EMFILE)
        {
            ::close(idleFd_);
            idleFd_ = sock_.accept(&peer);
            ::close(idleFd_);
            idleFd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        }
#endif
        break;
    }
}
