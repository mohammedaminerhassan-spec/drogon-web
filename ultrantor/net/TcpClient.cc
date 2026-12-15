#include <ultrantor/net/TcpClient.h>
#include <ultrantor/net/inner/TLSProvider.h>

#include <ultrantor/utils/Logger.h>
#include "Connector.h"
#include "inner/TcpConnectionImpl.h"
#include <ultrantor/net/EventLoop.h>

#include <functional>
#include <algorithm>
#include <atomic>
#include <memory>

#include "Socket.h"

#include <stdio.h>

using namespace ultrantor;
using namespace std::placeholders;

namespace ultrantor
{
#ifndef _WIN32
TcpClient::IgnoreSigPipe TcpClient::initObj;
#endif

static void defaultConnectionCallback(const TcpConnectionPtr &conn)
{
    LOG_TRACE << conn->localAddr().toIpPort() << " -> "
              << conn->peerAddr().toIpPort() << " is "
              << (conn->connected() ? "UP" : "DOWN");
}

static void defaultMessageCallback(const TcpConnectionPtr &, MsgBuffer *buf)
{
    buf->retrieveAll();
}

}

TcpClient::TcpClient(EventLoop *loop,
                     const InetAddress &serverAddr,
                     const std::string &nameArg)
    : loop_(loop),
      connector_(new Connector(loop, serverAddr, false)),
      name_(nameArg),
      connectionCallback_(defaultConnectionCallback),
      messageCallback_(defaultMessageCallback),
      retry_(false),
      connect_(true)
{
    (void)validateCert_;
    LOG_TRACE << "TcpClient::TcpClient[" << name_ << "] - connector ";
}

TcpClient::~TcpClient()
{
    LOG_TRACE << "TcpClient::~TcpClient[" << name_ << "] - connector ";
    std::lock_guard<std::mutex> lock(mutex_);
    if (connection_ == nullptr)
    {
        connector_->stop();
        return;
    }
    assert(loop_ == connection_->getLoop());
    // mutex_ is held for the whole destructor, so a plain copy under the
    // lock is equivalent to the old atomic_load_explicit (deprecated in
    // C++20 and rejected by -Werror=deprecated-declarations).
    auto conn = connection_;
    loop_->runInLoop([conn = std::move(conn)]() {
        conn->setCloseCallback([](const TcpConnectionPtr &connPtr) mutable {
            connPtr->getLoop()->queueInLoop(
                [connPtr] { connPtr->connectDestroyed(); });
        });
    });
    connection_->forceClose();
}

void TcpClient::connect()
{
    LOG_TRACE << "TcpClient::connect[" << name_ << "] - connecting to "
              << connector_->serverAddress().toIpPort();

    auto weakPtr = std::weak_ptr<TcpClient>(shared_from_this());
    connector_->setNewConnectionCallback([weakPtr](int sockfd) {
        auto ptr = weakPtr.lock();
        if (ptr)
        {
            ptr->newConnection(sockfd);
        }
    });
    connector_->setErrorCallback([weakPtr]() {
        auto ptr = weakPtr.lock();
        if (ptr && ptr->connectionErrorCallback_)
        {
            ptr->connectionErrorCallback_();
        }
    });
    connect_ = true;
    connector_->start();
}

void TcpClient::disconnect()
{
    connect_ = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (connection_)
        {
            connection_->shutdown();
        }
    }
}

void TcpClient::stop()
{
    connect_ = false;
    connector_->stop();
}

void TcpClient::setSockOptCallback(SockOptCallback &&cb)
{
    connector_->setSockOptCallback(std::move(cb));
}

void TcpClient::setSockOptCallback(const SockOptCallback &cb)
{
    connector_->setSockOptCallback(cb);
}

void TcpClient::setConnectTimeout(double seconds)
{
    connector_->setConnectTimeout(seconds);
}

double TcpClient::connectTimeout() const
{
    return connector_->connectTimeoutSeconds();
}

void TcpClient::newConnection(int sockfd)
{
    loop_->assertInLoopThread();
    InetAddress peerAddr(Socket::getPeerAddr(sockfd));
    InetAddress localAddr(Socket::getLocalAddr(sockfd));
    TcpConnectionPtr conn;
    LOG_TRACE << "SSL enabled: " << (tlsPolicyPtr_ ? "true" : "false");
    if (tlsPolicyPtr_)
    {
        assert(sslContextPtr_);
        conn = std::make_shared<TcpConnectionImpl>(
            loop_, sockfd, localAddr, peerAddr, tlsPolicyPtr_, sslContextPtr_);
    }
    else
    {
        conn = std::make_shared<TcpConnectionImpl>(loop_,
                                                   sockfd,
                                                   localAddr,
                                                   peerAddr);
    }
    if (zeroCopyEnabled_)
    {
        static_cast<TcpConnectionImpl *>(conn.get())
            ->setZeroCopyEnabled(true);
    }
    conn->setConnectionCallback(connectionCallback_);
    conn->setRecvMsgCallback(messageCallback_);
    conn->setWriteCompleteCallback(writeCompleteCallback_);

    std::weak_ptr<TcpClient> weakSelf(shared_from_this());
    auto closeCb = std::function<void(const TcpConnectionPtr &)>(
        [weakSelf](const TcpConnectionPtr &c) {
            if (auto self = weakSelf.lock())
            {
                self->removeConnection(c);
            }
            else
            {
                LOG_TRACE << "TcpClient::removeConnection was skipped because "
                             "TcpClient instanced already freed";
                c->getLoop()->queueInLoop([c] { c->connectDestroyed(); });
            }
        });
    conn->setCloseCallback(std::move(closeCb));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        connection_ = conn;
    }
    conn->setSSLErrorCallback([weakSelf = std::move(weakSelf)](SSLError err) {
        auto self = weakSelf.lock();
        if (self && self->sslErrorCallback_)
            self->sslErrorCallback_(err);
    });
    conn->connectEstablished();
}

void TcpClient::removeConnection(const TcpConnectionPtr &conn)
{
    loop_->assertInLoopThread();
    assert(loop_ == conn->getLoop());

    {
        std::lock_guard<std::mutex> lock(mutex_);
        assert(connection_ == conn);
        connection_.reset();
    }

    loop_->queueInLoop([conn]() { conn->connectDestroyed(); });
    if (retry_ && connect_)
    {
        LOG_TRACE << "TcpClient::connect[" << name_ << "] - Reconnecting to "
                  << connector_->serverAddress().toIpPort();
        connector_->restart();
    }
}

void TcpClient::enableSSL(
    bool validateCert,
    std::string hostname,
    const std::vector<std::pair<std::string, std::string>> &sslConfCmds,
    const std::string &certPath,
    const std::string &keyPath,
    const std::string &caPath)
{
    if (!hostname.empty())
    {
        std::transform(hostname.begin(),
                       hostname.end(),
                       hostname.begin(),
                       [](unsigned char c) { return tolower(c); });
    }

    tlsPolicyPtr_ = TLSPolicy::defaultClientPolicy();
    tlsPolicyPtr_->setValidate(validateCert)
        .setConfCmds(sslConfCmds)
        .setCertPath(certPath)
        .setKeyPath(keyPath)
        .setHostname(hostname)
        .setCaPath(caPath);
    sslContextPtr_ = newSSLContext(*tlsPolicyPtr_, false);
    sslContextOverride_ = false;
}

void TcpClient::enableRetry()
{
    retry_ = true;
    connector_->enableRetry();
}

void TcpClient::enableSSL(TLSPolicyPtr policy, SSLContextPtr context)
{
    tlsPolicyPtr_ = std::move(policy);
    if (context)
    {
        sslContextPtr_ = std::move(context);
        sslContextOverride_ = true;
    }
    else if (!sslContextOverride_ && tlsPolicyPtr_)
    {
        sslContextPtr_ = newSSLContext(*tlsPolicyPtr_, false);
    }
    // Otherwise a context installed via setSSLContext() (or a
    // context-taking enableSSL()) is kept and reused as-is.
}

void TcpClient::setSSLContext(SSLContextPtr context)
{
    sslContextPtr_ = std::move(context);
    sslContextOverride_ = sslContextPtr_ != nullptr;
}
