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
    // Channel teardown (disableAll/remove) asserts loop-thread
    // confinement; an exception escaping a destructor calls
    // std::terminate. On the loop thread, tear down as before.
    // Off-thread, skip the poller unregistration: ~Socket closes the
    // fd (which also drops it from any epoll/kqueue interest list)
    // and ~Channel removes the registry entry (list-only, safe from
    // any destroying thread). The residual race — the loop thread
    // delivering an event to the dying channel between ~Channel and
    // ~Socket — is covered by the Channel destruction contract:
    // channels must be destroyed on the loop thread or while the
    // loop is stopped. TcpServer's destructor routes acceptor
    // destruction onto the loop thread when one is running.
    if (loop_ != nullptr && loop_->isInLoopThread())
    {
        disableAccepting();
    }
    else
    {
        LOG_WARN << "Acceptor destroyed off its loop thread; "
                    "skipping poller unregistration";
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
            // The accepted fd must not leak when a callback throws:
            // the exception would otherwise unwind to the loop's
            // channel handler and the fd would be lost forever. Both
            // callbacks consume the fd only on success, so a throw
            // means ownership was not transferred and the catch
            // closes it. (A callback that takes ownership and then
            // throws violates the fd-ownership contract; the close
            // there is best-effort.) Swallow after logging so the
            // accept batch keeps serving.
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
