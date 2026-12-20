#pragma once
#include <ultrantor/exports.h>
#include <ultrantor/net/EventLoopThreadPool.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/net/callbacks.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/TimingWheel.h>
#include <csignal>
#include <memory>
#include <set>
#include <string>

namespace ultrantor
{
class Acceptor;
class ULTRANTOR_EXPORT TcpServer : NonCopyable
{
  public:
    TcpServer(EventLoop *loop,
              const InetAddress &address,
              std::string name,
              bool reUseAddr = true,
              bool reUsePort = true);
    ~TcpServer();
    void start();
    void stop();
    void setIoLoopNum(size_t num)
    {
        assert(!started_);
        loopPoolPtr_ = std::make_shared<EventLoopThreadPool>(num);
        if (threadPerCoreConfigured_)
            loopPoolPtr_->setThreadPerCoreAffinity(threadPerCoreAffinity_);
        loopPoolPtr_->start();
        ioLoops_ = loopPoolPtr_->getLoops();
        numIoLoops_ = ioLoops_.size();
    }
    void setIoLoopThreadPool(const std::shared_ptr<EventLoopThreadPool> &pool)
    {
        assert(pool->size() > 0);
        assert(!started_);
        loopPoolPtr_ = pool;
        if (threadPerCoreConfigured_)
            loopPoolPtr_->setThreadPerCoreAffinity(threadPerCoreAffinity_);
        loopPoolPtr_->start();
        ioLoops_ = loopPoolPtr_->getLoops();
        numIoLoops_ = ioLoops_.size();
    }
    void setThreadPerCoreAffinity(bool enable)
    {
        threadPerCoreAffinity_ = enable;
        threadPerCoreConfigured_ = true;
        if (loopPoolPtr_)
            loopPoolPtr_->setThreadPerCoreAffinity(enable);
    }
    bool threadPerCoreAffinity() const
    {
        return threadPerCoreAffinity_;
    }
    void setReusePortAcceptors(bool enable)
    {
        assert(!started_);
        reusePortAcceptorsEnabled_ = enable;
    }
    bool reusePortAcceptors() const
    {
        return reusePortAcceptorsEnabled_;
    }
    void setIoLoops(const std::vector<ultrantor::EventLoop *> &ioLoops)
    {
        assert(!ioLoops.empty());
        assert(!started_);
        ioLoops_ = ioLoops;
        numIoLoops_ = ioLoops_.size();
        loopPoolPtr_.reset();
    }
    void setRecvMessageCallback(const RecvMessageCallback &cb)
    {
        recvMessageCallback_ = cb;
    }
    void setRecvMessageCallback(RecvMessageCallback &&cb)
    {
        recvMessageCallback_ = std::move(cb);
    }
    void setConnectionCallback(const ConnectionCallback &cb)
    {
        connectionCallback_ = cb;
    }
    void setConnectionCallback(ConnectionCallback &&cb)
    {
        connectionCallback_ = std::move(cb);
    }
    void setWriteCompleteCallback(const WriteCompleteCallback &cb)
    {
        writeCompleteCallback_ = cb;
    }
    void setWriteCompleteCallback(WriteCompleteCallback &&cb)
    {
        writeCompleteCallback_ = std::move(cb);
    }
    using AcceptCallback =
        std::function<void(int sockfd, const InetAddress &peer)>;
    void setAcceptCallback(const AcceptCallback &cb)
    {
        acceptCallback_ = cb;
    }
    void setAcceptCallback(AcceptCallback &&cb)
    {
        acceptCallback_ = std::move(cb);
    }
    void setTlsHandshakeTimeout(size_t timeoutSeconds)
    {
        tlsHandshakeTimeout_ = timeoutSeconds;
    }
    void setConnectionReadBufferInitCap(size_t capBytes)
    {
        readBufferInitCap_ = capBytes;
    }
    void setZeroCopyEnabled(bool enabled)
    {
        zeroCopyEnabled_ = enabled;
    }
    bool isZeroCopyEnabled() const
    {
        return zeroCopyEnabled_;
    }
    void setBeforeListenSockOptCallback(SockOptCallback cb);
    void setAfterAcceptSockOptCallback(SockOptCallback cb);
    const std::string &name() const
    {
        return serverName_;
    }
    std::string ipPort() const;
    const ultrantor::InetAddress &address() const;
    EventLoop *getLoop() const
    {
        return loop_;
    }
    std::vector<EventLoop *> getIoLoops() const
    {
        return ioLoops_;
    }
    void kickoffIdleConnections(size_t timeout)
    {
        loop_->runInLoop([this, timeout]() {
            assert(!started_);
            idleTimeout_ = timeout;
        });
    }
    [[deprecated("Use enableSSL(TLSPolicyPtr) instead")]] void enableSSL(
        const std::string &certPath,
        const std::string &keyPath,
        const std::vector<std::pair<std::string, std::string>> &sslConfCmds =
            {},
        const std::string &caPath = "");
    void enableSSL(TLSPolicyPtr policy)
    {
        policyPtr_ = std::move(policy);
        sslContextPtr_ = newSSLContext(*policyPtr_, true);
    }
    void reloadSSL();

  private:
    void handleCloseInLoop(const TcpConnectionPtr &connectionPtr);
    void newConnection(int fd, const InetAddress &peer);
    TcpConnectionPtr createConnectionOnLoop(EventLoop *ioLoop,
                                            int fd,
                                            const InetAddress &peer);
    void newConnectionOnLoop(EventLoop *ioLoop,
                             int fd,
                             const InetAddress &peer);
    void onReusePortAccept(size_t loopIdx,
                           EventLoop *ioLoop,
                           int fd,
                           const InetAddress &peer);
    void startReusePortAcceptorsInLoop();
    void stopReusePortAcceptorsInLoop();
    void stopShardConnections();
    void connectionClosed(const TcpConnectionPtr &connectionPtr);

    EventLoop *loop_;
    std::unique_ptr<Acceptor> acceptorPtr_;
    bool reUsePortSaved_{true};
    std::string serverName_;
    std::set<TcpConnectionPtr> connSet_;
    std::vector<std::set<TcpConnectionPtr>> shardConnSets_;

    RecvMessageCallback recvMessageCallback_;
    ConnectionCallback connectionCallback_;
    WriteCompleteCallback writeCompleteCallback_;
    AcceptCallback acceptCallback_;
    size_t tlsHandshakeTimeout_{0};
    size_t readBufferInitCap_{8192};
    bool zeroCopyEnabled_{false};

    size_t idleTimeout_{0};
    bool threadPerCoreAffinity_{false};
    bool threadPerCoreConfigured_{false};
    bool reusePortAcceptorsEnabled_{false};
    std::vector<std::unique_ptr<Acceptor>> ioAcceptors_;
    std::map<EventLoop *, std::shared_ptr<TimingWheel>> timingWheelMap_;
    std::shared_ptr<EventLoopThreadPool> loopPoolPtr_;
    std::vector<EventLoop *> ioLoops_;
    size_t nextLoopIdx_{0};
    size_t numIoLoops_{0};

#ifndef _WIN32
    class IgnoreSigPipe
    {
      public:
        IgnoreSigPipe()
        {
            ::signal(SIGPIPE, SIG_IGN);
            LOG_TRACE << "Ignore SIGPIPE";
        }
    };

    IgnoreSigPipe initObj;
#endif
    bool started_{false};
    TLSPolicyPtr policyPtr_{nullptr};
    SSLContextPtr sslContextPtr_{nullptr};
};

}
