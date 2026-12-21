#include <ultrantor/net/TcpServer.h>
#include <ultrantor/utils/Logger.h>
#if defined(__linux__)
#include <sys/socket.h>
#endif
#include <functional>
#include <future>
#include <map>
#include <set>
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

    // Stop accepting synchronously so that no new-connection callback (which
    // captures `this`) can fire after the destructor body runs. Blocking on a
    // running loop follows the same shutdown contract TcpServer::stop()
    // already uses; a server must not be destroyed from a thread that one of
    // its IO loops is simultaneously blocked on.
    const auto disableAcceptor = [](EventLoop *targetLoop,
                                    Acceptor &acceptor) {
        if (targetLoop == nullptr)
            return;
        if (targetLoop->isInLoopThread())
        {
            acceptor.disableAccepting();
        }
        else if (targetLoop->isRunning())
        {
            std::promise<void> pro;
            auto future = pro.get_future();
            targetLoop->runInLoop([&acceptor, &pro]() {
                acceptor.disableAccepting();
                pro.set_value();
            });
            future.get();
        }
        else
        {
            // Loop is not running: best-effort direct disable.
            acceptor.disableAccepting();
        }
    };

    if (acceptorPtr_ != nullptr)
        disableAcceptor(loop_, *acceptorPtr_);
    for (size_t i = 0; i < ioAcceptors_.size(); ++i)
    {
        if (!ioAcceptors_[i])
            continue;
        EventLoop *ioLoop = i < ioLoops_.size() ? ioLoops_[i] : loop_;
        disableAcceptor(ioLoop, *ioAcceptors_[i]);
    }
    acceptorPtr_.reset();
    ioAcceptors_.clear();

    // Force-close every connection on its owning loop and detach the
    // server-owned callbacks first, so that nothing referencing `this` can
    // run afterwards (previously live connections were simply abandoned by
    // the member destructors, leaving close callbacks pointing at freed
    // memory or tearing connections down on the wrong thread).
    const auto teardownConnections =
        [](std::set<TcpConnectionPtr> &connSet) {
            if (connSet.empty())
                return;
            std::map<EventLoop *, std::vector<TcpConnectionPtr>> byLoop;
            for (const auto &conn : connSet)
            {
                if (conn != nullptr)
                    byLoop[conn->getLoop()].push_back(conn);
            }
            const auto detachCallbacks = [](const TcpConnectionPtr &conn) {
                conn->setConnectionCallback(nullptr);
                conn->setWriteCompleteCallback(nullptr);
                conn->setCloseCallback(nullptr);
            };
            const auto closeOne = [](const TcpConnectionPtr &conn) {
                conn->setConnectionCallback(nullptr);
                conn->setWriteCompleteCallback(nullptr);
                conn->setCloseCallback(nullptr);
                conn->forceClose();
                conn->connectDestroyed();
            };
            for (auto &entry : byLoop)
            {
                EventLoop *connLoop = entry.first;
                std::vector<TcpConnectionPtr> conns =
                    std::move(entry.second);
                if (connLoop == nullptr)
                    continue;
                if (connLoop->isInLoopThread())
                {
                    for (const auto &conn : conns)
                        closeOne(conn);
                }
                else if (connLoop->isRunning())
                {
                    std::promise<void> pro;
                    auto future = pro.get_future();
                    connLoop->runInLoop(
                        [conns = std::move(conns), &pro, closeOne]() {
                            for (const auto &conn : conns)
                                closeOne(conn);
                            pro.set_value();
                        });
                    future.get();
                }
                else
                {
                    // Loop is not running: only detach callbacks (no
                    // concurrency, so this is safe). Full teardown is left
                    // to member destruction; if the EventLoop object itself
                    // is already gone this path is best-effort.
                    for (const auto &conn : conns)
                        detachCallbacks(conn);
                }
            }
        };
    teardownConnections(connSet_);
    for (auto &shard : shardConnSets_)
        teardownConnections(shard);
    connSet_.clear();
    shardConnSets_.clear();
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
        // When dedicated per-loop SO_REUSEPORT acceptors are active, skip
        // listening on the base main-thread acceptor so 100% of incoming
        // connections go directly to their owning worker loop with zero
        // cross-thread handoff and no extra acceptor competing for CPU.
        if (!startReusePortAcceptorsInLoop())
        {
            acceptorPtr_->listen();
        }
    });
}
bool TcpServer::startReusePortAcceptorsInLoop()
{
    loop_->assertInLoopThread();
    if (!reusePortAcceptorsEnabled_ || numIoLoops_ <= 1)
        return false;
#if defined(__linux__) && defined(SO_REUSEPORT)
    if (!reUsePortSaved_)
    {
        LOG_WARN << "TcpServer: per-loop reuseport acceptors need the "
                    "constructor reusePort argument; skipping";
        return false;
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
    return true;
#else
    LOG_WARN << "TcpServer: per-loop reuseport acceptors unsupported "
                "on this platform; using base acceptor only";
    return false;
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
    // Tear the timing wheels down BEFORE resetting the loop pool: the wheels
    // are torn down on their IO loops, and loopPoolPtr_.reset() destroys
    // those loops (when this server owns the pool), which would leave
    // timingWheelMap_ holding dangling EventLoop pointers.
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
    loopPoolPtr_.reset();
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