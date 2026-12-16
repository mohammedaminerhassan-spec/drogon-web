#include <ultrantor/net/TcpServer.h>
#include <ultrantor/utils/Logger.h>
#if defined(__linux__)
#include <sys/socket.h>
#endif
#include <functional>
#include <vector>
#include "Acceptor.h"
#include "inner/TcpConnectionImpl.h"
using namespace ultrantor;
using namespace std::placeholders;

TcpServer::TcpServer(EventLoop *loop,
                     const InetAddress &address,
                     std::string name,
                     bool reUseAddr,
                     bool reUsePort)
    : loop_(loop),
      acceptorPtr_(new Acceptor(loop, address, reUseAddr, reUsePort)),
      reUsePortSaved_(reUsePort),
      serverName_(std::move(name)),
      recvMessageCallback_([](const TcpConnectionPtr &, MsgBuffer *buffer) {
          LOG_ERROR << "unhandled recv message [" << buffer->readableBytes()
                    << " bytes]";
          buffer->retrieveAll();
      }),
      ioLoops_({loop}),
      numIoLoops_(1)
{
    acceptorPtr_->setNewConnectionCallback(
        [this](int fd, const InetAddress &peer) { newConnection(fd, peer); });
}

TcpServer::~TcpServer()
{
    LOG_TRACE << "TcpServer::~TcpServer [" << serverName_ << "] destructing";
    // ~Acceptor unregisters its channel from the poller, which
    // asserts loop-thread confinement; an exception escaping a
    // destructor calls std::terminate. Tear the acceptors down on
    // their own loop threads, mirroring stop():
    //  - on the owning loop thread: release now (deferred past the
    //    current event-handling iteration if one is in progress, via
    //    releaseAfterEventHandling);
    //  - off-thread with a running loop: hand ownership to the loop
    //    thread for deferred destruction. If the loop stops before
    //    running the closure the acceptor leaks its fd — strictly
    //    safer than throwing from a destructor;
    //  - stopped loop (or no loop): destroy directly; ~Acceptor then
    //    skips the poller unregistration and ~Channel/~Socket clean
    //    up (nothing else touches the pollers while stopped).
    if (loop_ != nullptr && loop_->isInLoopThread())
    {
        if (acceptorPtr_)
            loop_->releaseAfterEventHandling(acceptorPtr_);
        for (size_t i = 0; i < ioAcceptors_.size(); ++i)
        {
            std::unique_ptr<Acceptor> &acceptor = ioAcceptors_[i];
            if (!acceptor)
                continue;
            EventLoop *ioLoop =
                i < ioLoops_.size() ? ioLoops_[i] : loop_;
            if (ioLoop->isInLoopThread())
                ioLoop->releaseAfterEventHandling(acceptor);
            else
            {
                // queueInLoop stores the callable in std::function,
                // which requires a copy-constructible target: a lambda
                // capturing the unique_ptr directly does not compile.
                // Wrap it in a shared_ptr so the closure is copyable;
                // the acceptor still dies on the loop thread when the
                // closure runs and releases its last reference.
                auto holder = std::make_shared<std::unique_ptr<Acceptor>>(
                    std::move(acceptor));
                ioLoop->queueInLoop([holder]() {
                    if (*holder)
                        (*holder)->disableAccepting();
                });
            }
        }
        ioAcceptors_.clear();
    }
    else if (loop_ != nullptr && loop_->isRunning())
    {
        // One closure per acceptor: stop accepting first, then let
        // the closure end destroy it on the loop thread. (Between
        // this destructor's return and the closure running, a pending
        // accept event could still reach the TcpServer callbacks —
        // destroying a running server off-thread without stop() is an
        // application-contract violation; this minimizes the window.)
        if (acceptorPtr_)
        {
            // shared_ptr holder: see the ioAcceptors_ loop above.
            auto holder = std::make_shared<std::unique_ptr<Acceptor>>(
                std::move(acceptorPtr_));
            loop_->queueInLoop([holder]() {
                if (*holder)
                    (*holder)->disableAccepting();
            });
        }
        for (size_t i = 0; i < ioAcceptors_.size(); ++i)
        {
            std::unique_ptr<Acceptor> &acceptor = ioAcceptors_[i];
            if (!acceptor)
                continue;
            EventLoop *ioLoop =
                i < ioLoops_.size() ? ioLoops_[i] : loop_;
            auto holder = std::make_shared<std::unique_ptr<Acceptor>>(
                std::move(acceptor));
            ioLoop->queueInLoop([holder]() {
                if (*holder)
                    (*holder)->disableAccepting();
            });
        }
        ioAcceptors_.clear();
    }
    else
    {
        acceptorPtr_.reset();
        ioAcceptors_.clear();
    }
    // connSet_ / shardConnSets_ / timingWheelMap_ / loopPoolPtr_ are
    // destroyed by the remaining member teardown as before.
}

void TcpServer::setBeforeListenSockOptCallback(SockOptCallback cb)
{
    acceptorPtr_->setBeforeListenSockOptCallback(std::move(cb));
}

void TcpServer::setAfterAcceptSockOptCallback(SockOptCallback cb)
{
    acceptorPtr_->setAfterAcceptSockOptCallback(std::move(cb));
}

void TcpServer::newConnection(int sockfd, const InetAddress &peer)
{
    EventLoop *ioLoop = ioLoops_[nextLoopIdx_];
    if (++nextLoopIdx_ >= numIoLoops_)
    {
        nextLoopIdx_ = 0;
    }
    newConnectionOnLoop(ioLoop, sockfd, peer);
}

TcpConnectionPtr TcpServer::createConnectionOnLoop(EventLoop *ioLoop,
                                                   int sockfd,
                                                   const InetAddress &peer)
{
    LOG_TRACE << "new connection:fd=" << sockfd
              << " address=" << peer.toIpPort();
    if (acceptCallback_)
        acceptCallback_(sockfd, peer);
    TcpConnectionImplPtr newImplPtr;
    if (policyPtr_)
    {
        assert(sslContextPtr_);
        newImplPtr = std::make_shared<TcpConnectionImpl>(
            ioLoop,
            sockfd,
            InetAddress(Socket::getLocalAddr(sockfd)),
            peer,
            policyPtr_,
            sslContextPtr_,
            readBufferInitCap_);
        newImplPtr->setTlsHandshakeTimeout(tlsHandshakeTimeout_);
    }
    else
    {
        newImplPtr = std::make_shared<TcpConnectionImpl>(
            ioLoop,
            sockfd,
            InetAddress(Socket::getLocalAddr(sockfd)),
            peer,
            nullptr,
            nullptr,
            readBufferInitCap_);
    }
    TcpConnectionPtr newPtr = newImplPtr;
    if (zeroCopyEnabled_)
        newImplPtr->setZeroCopyEnabled(true);

    if (idleTimeout_ > 0)
    {
        auto wheelIt = timingWheelMap_.find(ioLoop);
        assert(wheelIt != timingWheelMap_.end() && wheelIt->second);
        if (wheelIt != timingWheelMap_.end() && wheelIt->second)
            newPtr->enableKickingOff(idleTimeout_, wheelIt->second);
    }
    newPtr->setRecvMsgCallback(recvMessageCallback_);

    newPtr->setConnectionCallback(
        [this](const TcpConnectionPtr &connectionPtr) {
            if (connectionCallback_)
                connectionCallback_(connectionPtr);
        });
    newPtr->setWriteCompleteCallback(
        [this](const TcpConnectionPtr &connectionPtr) {
            if (writeCompleteCallback_)
                writeCompleteCallback_(connectionPtr);
        });
    return newPtr;
}

void TcpServer::onReusePortAccept(size_t loopIdx,
                                  EventLoop *ioLoop,
                                  int fd,
                                  const InetAddress &peer)
{
    ioLoop->assertInLoopThread();
    TcpConnectionPtr newPtr = createConnectionOnLoop(ioLoop, fd, peer);
    newPtr->setCloseCallback(
        [this, loopIdx, ioLoop](const TcpConnectionPtr &closeConnPtr) {
            ioLoop->assertInLoopThread();
            if (loopIdx < shardConnSets_.size())
            {
                shardConnSets_[loopIdx].erase(closeConnPtr);
            }
            closeConnPtr->connectDestroyed();
        });
    shardConnSets_[loopIdx].insert(newPtr);
    newPtr->connectEstablished();
}

void TcpServer::newConnectionOnLoop(EventLoop *ioLoop,
                                    int sockfd,
                                    const InetAddress &peer)
{
    loop_->assertInLoopThread();
    TcpConnectionPtr newPtr = createConnectionOnLoop(ioLoop, sockfd, peer);
    newPtr->setCloseCallback([this](const TcpConnectionPtr &closeConnPtr) {
        connectionClosed(closeConnPtr);
    });
    connSet_.insert(newPtr);
    newPtr->connectEstablished();
}

void TcpServer::start()
{
    loop_->runInLoop([this]() {
        assert(!started_);
        started_ = true;
        if (idleTimeout_ > 0)
        {
            for (EventLoop *loop : ioLoops_)
            {
                timingWheelMap_[loop] =
                    std::make_shared<TimingWheel>(loop,
                                                  idleTimeout_,
                                                  1.0F,
                                                  idleTimeout_ < 500
                                                      ? idleTimeout_ + 1
                                                      : 100);
            }
        }
        LOG_TRACE << "map size=" << timingWheelMap_.size();
        acceptorPtr_->listen();
        startReusePortAcceptorsInLoop();
    });
}
void TcpServer::startReusePortAcceptorsInLoop()
{
    loop_->assertInLoopThread();
    if (!reusePortAcceptorsEnabled_ || numIoLoops_ <= 1)
        return;
#if defined(__linux__) && defined(SO_REUSEPORT)
    if (!reUsePortSaved_)
    {
        LOG_WARN << "TcpServer: per-loop reuseport acceptors need the "
                    "constructor reusePort argument; skipping";
        return;
    }
    ioAcceptors_.clear();
    ioAcceptors_.reserve(ioLoops_.size());
    shardConnSets_.clear();
    shardConnSets_.resize(ioLoops_.size());
    for (size_t i = 0; i < ioLoops_.size(); ++i)
    {
        EventLoop *ioLoop = ioLoops_[i];
        auto acceptor = std::make_unique<Acceptor>(ioLoop,
                                                   acceptorPtr_->addr(),
                                                   true,
                                                   true);
        acceptor->setNewConnectionCallback(
            [this, i, ioLoop](int fd, const InetAddress &peer) {
                onReusePortAccept(i, ioLoop, fd, peer);
            });
        Acceptor *raw = acceptor.get();
        ioAcceptors_.push_back(std::move(acceptor));
        ioLoop->runInLoop([raw]() { raw->listen(); });
    }
#else
    LOG_WARN << "TcpServer: per-loop reuseport acceptors unsupported "
                "on this platform; using base acceptor only";
#endif
}

void TcpServer::stopReusePortAcceptorsInLoop()
{
    loop_->assertInLoopThread();
    if (ioAcceptors_.empty())
        return;
    for (std::size_t i = 0; i < ioAcceptors_.size(); ++i)
    {
        Acceptor *raw = ioAcceptors_[i].get();
        EventLoop *ioLoop =
            i < ioLoops_.size() ? ioLoops_[i] : loop_;
        std::promise<void> pro;
        auto future = pro.get_future();
        ioLoop->runInLoop([raw, &pro]() {
            raw->disableAccepting();
            pro.set_value();
        });
        future.get();
    }
    ioAcceptors_.clear();
}

void TcpServer::stopShardConnections()
{
    for (size_t i = 0; i < shardConnSets_.size() && i < ioLoops_.size(); ++i)
    {
        EventLoop *ioLoop = ioLoops_[i];
        auto closeShard = [this, i]() {
            std::vector<TcpConnectionPtr> connPtrs;
            connPtrs.reserve(shardConnSets_[i].size());
            for (auto &conn : shardConnSets_[i])
            {
                connPtrs.push_back(conn);
            }
            for (auto &connection : connPtrs)
            {
                connection->forceClose();
            }
        };
        if (ioLoop->isInLoopThread())
        {
            closeShard();
        }
        else
        {
            std::promise<void> pro;
            auto f = pro.get_future();
            ioLoop->runInLoop([&closeShard, &pro]() {
                closeShard();
                pro.set_value();
            });
            f.get();
        }
    }
}

void TcpServer::stop()
{
    if (loop_->isInLoopThread())
    {
        stopReusePortAcceptorsInLoop();
        if (acceptorPtr_)
        {
            acceptorPtr_->disableAccepting();
            loop_->releaseAfterEventHandling(acceptorPtr_);
        }
        std::vector<TcpConnectionPtr> connPtrs;
        connPtrs.reserve(connSet_.size());
        for (auto &conn : connSet_)
        {
            connPtrs.push_back(conn);
        }
        for (auto &connection : connPtrs)
        {
            connection->forceClose();
        }
        stopShardConnections();
    }
    else
    {
        std::promise<void> pro;
        auto f = pro.get_future();
        loop_->queueInLoop([this, &pro]() {
            stopReusePortAcceptorsInLoop();
            acceptorPtr_.reset();
            std::vector<TcpConnectionPtr> connPtrs;
            connPtrs.reserve(connSet_.size());
            for (auto &conn : connSet_)
            {
                connPtrs.push_back(conn);
            }
            for (auto &connection : connPtrs)
            {
                connection->forceClose();
            }
            stopShardConnections();
            pro.set_value();
        });
        f.get();
    }
    loopPoolPtr_.reset();
    for (auto &iter : timingWheelMap_)
    {
        std::promise<void> pro;
        auto f = pro.get_future();
        iter.second->getLoop()->runInLoop([&iter, &pro]() mutable {
            iter.second.reset();
            pro.set_value();
        });
        f.get();
    }
}
void TcpServer::handleCloseInLoop(const TcpConnectionPtr &connectionPtr)
{
    size_t n = connSet_.erase(connectionPtr);
    (void)n;
    assert(n == 1);
    auto connLoop = connectionPtr->getLoop();
    connLoop->queueInLoop(
        [connectionPtr]() { connectionPtr->connectDestroyed(); });
}
void TcpServer::connectionClosed(const TcpConnectionPtr &connectionPtr)
{
    LOG_TRACE << "connectionClosed";
    if (loop_->isInLoopThread())
    {
        handleCloseInLoop(connectionPtr);
    }
    else
    {
        loop_->queueInLoop(
            [this, connectionPtr]() { handleCloseInLoop(connectionPtr); });
    }
}

std::string TcpServer::ipPort() const
{
    return acceptorPtr_->addr().toIpPort();
}

const ultrantor::InetAddress &TcpServer::address() const
{
    return acceptorPtr_->addr();
}

void TcpServer::enableSSL(
    const std::string &certPath,
    const std::string &keyPath,
    const std::vector<std::pair<std::string, std::string>> &sslConfCmds,
    const std::string &caPath)
{
    policyPtr_ = TLSPolicy::defaultServerPolicy(certPath, keyPath);
    policyPtr_->setConfCmds(sslConfCmds)
        .setCaPath(caPath)
        .setValidate(caPath.empty() ? false : true);
    sslContextPtr_ = newSSLContext(*policyPtr_, true);
}

void TcpServer::reloadSSL()
{
    if (loop_->isInLoopThread())
    {
        if (policyPtr_)
        {
            sslContextPtr_ = newSSLContext(*policyPtr_, true);
        }
    }
    else
    {
        loop_->queueInLoop([this]() {
            if (policyPtr_)
            {
                sslContextPtr_ = newSSLContext(*policyPtr_, true);
            }
        });
    }
}