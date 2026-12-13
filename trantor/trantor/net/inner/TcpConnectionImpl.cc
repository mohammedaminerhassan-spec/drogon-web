#include "TcpConnectionImpl.h"
#include "Socket.h"
#include "Channel.h"
#include <trantor/utils/Utilities.h>
#include <algorithm>
#include <cstring>
#include <limits>
#ifdef __linux__
#include <sys/sendfile.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#if defined(MSG_ZEROCOPY)
#include <linux/errqueue.h>
#endif
#endif
#include <sys/types.h>
#ifndef _WIN32
#include <unistd.h>
#endif

using namespace trantor;

#ifdef _WIN32
#undef EWOULDBLOCK
#define EWOULDBLOCK WSAEWOULDBLOCK
#undef EPIPE
#define EPIPE WSAENOTCONN
#undef ECONNRESET
#define ECONNRESET WSAECONNRESET
#endif
static inline bool isEAGAIN()
{
    if (errno == EWOULDBLOCK || errno == EAGAIN || errno == 0)
    {
        LOG_TRACE << "write buffer is full";
        return true;
    }
    else if (errno == EPIPE || errno == ECONNRESET)
    {
#ifdef _WIN32
        LOG_TRACE << "WSAENOTCONN or WSAECONNRESET, errno=" << errno;
#else
        LOG_TRACE << "EPIPE or ECONNRESET, errno=" << errno;
#endif
        LOG_TRACE << "send node in loop: return on connection closed";
        return false;
    }
    else
    {
        LOG_SYSERR << "send node in loop: return on unexpected error(" << errno
                   << ")";
        return false;
    }
}
namespace
{
constexpr size_t kMaxPooledMemBufferNodes = 4;
std::vector<BufferNodePtr> &memBufferNodePool()
{
    thread_local std::vector<BufferNodePtr> pool;
    return pool;
}
BufferNodePtr acquireMemBufferNode()
{
    auto &pool = memBufferNodePool();
    if (!pool.empty())
    {
        auto node = std::move(pool.back());
        pool.pop_back();
        return node;
    }
    return BufferNode::newMemBufferNode();
}
void releaseMemBufferNode(BufferNodePtr &&node)
{
    auto &pool = memBufferNodePool();
    if (pool.size() >= kMaxPooledMemBufferNodes)
        return;
    node->retrieve((std::numeric_limits<size_t>::max)());
    node->prepareForReuse();
    pool.push_back(std::move(node));
}
bool isMemBufferNode(const BufferNodePtr &node)
{
    return !node->isFile() && !node->isStream() && !node->isAsync();
}
}

TcpConnectionImpl::TcpConnectionImpl(EventLoop *loop,
                                     int socketfd,
                                     const InetAddress &localAddr,
                                     const InetAddress &peerAddr,
                                     TLSPolicyPtr policy,
                                     SSLContextPtr ctx,
                                     size_t readBufferInitCap)
    : loop_(loop),
      ioChannelPtr_(new Channel(loop, socketfd)),
      socketPtr_(new Socket(socketfd)),
      readBuffer_(readBufferInitCap),
      localAddr_(localAddr),
      peerAddr_(peerAddr)
{
    LOG_TRACE << "new connection:" << peerAddr.toIpPort() << "->"
              << localAddr.toIpPort();
    ioChannelPtr_->setReadCallback([this]() { readCallback(); });
    ioChannelPtr_->setWriteCallback([this]() { writeCallback(); });
    ioChannelPtr_->setCloseCallback([this]() { handleClose(); });
    ioChannelPtr_->setErrorCallback([this]() { handleError(); });
    socketPtr_->setKeepAlive(true);
    if (policy != nullptr)
    {
        tlsHandshakePending_ = true;
        tlsProviderPtr_ =
            newTLSProvider(this, std::move(policy), std::move(ctx));
        tlsProviderPtr_->setWriteCallback(onSslWrite);
        tlsProviderPtr_->setErrorCallback(onSslError);
        tlsProviderPtr_->setHandshakeCallback(onHandshakeFinished);
        tlsProviderPtr_->setMessageCallback(onSslMessage);
        tlsProviderPtr_->setCloseCallback(onSslCloseAlert);
    }
}
TcpConnectionImpl::~TcpConnectionImpl()
{
    std::size_t readableTlsBytes = 0;
    if (tlsProviderPtr_)
    {
        readableTlsBytes = tlsProviderPtr_->getBufferedData().readableBytes();
    }
    if (!writeBufferList_.empty())
    {
        LOG_DEBUG << "write node list size: " << writeBufferList_.size()
                  << " first node is file? "
                  << writeBufferList_.front()->isFile()
                  << " first node is stream? "
                  << writeBufferList_.front()->isStream()
                  << " first node is async? "
                  << writeBufferList_.front()->isAsync() << " first node size: "
                  << writeBufferList_.front()->remainingBytes()
                  << " buffered TLS data size: " << readableTlsBytes;
    }
    else if (readableTlsBytes != 0)
    {
        LOG_DEBUG << "write node list size: 0 buffered TLS data size: "
                  << readableTlsBytes;
    }
    if (tlsProviderPtr_ && status_ == ConnStatus::Connected)
        tlsProviderPtr_->close();
}

void TcpConnectionImpl::readCallback()
{
    loop_->assertInLoopThread();
    int ret = 0;

    ssize_t n = readBuffer_.readFd(socketPtr_->fd(), &ret);
    if (n == 0)
    {
        handleClose();
    }
    else if (n < 0)
    {
        if (errno == EPIPE || errno == ECONNRESET)
        {
#ifdef _WIN32
            LOG_TRACE << "WSAENOTCONN or WSAECONNRESET, errno=" << errno
                      << " fd=" << socketPtr_->fd();
#else
            LOG_TRACE << "EPIPE or ECONNRESET, errno=" << errno
                      << " fd=" << socketPtr_->fd();
#endif
            return;
        }
#ifdef _WIN32
        if (errno == WSAECONNABORTED)
        {
            LOG_TRACE << "WSAECONNABORTED, errno=" << errno;
            handleClose();
            return;
        }
#else
        if (errno == EAGAIN)
        {
            LOG_TRACE << "EAGAIN, errno=" << errno
                      << " fd=" << socketPtr_->fd();
            return;
        }
#endif
        LOG_SYSERR << "read socket error";
        handleClose();
        return;
    }
    extendLife();
    if (n > 0)
    {
        bytesReceived_ += n;
        if (tlsProviderPtr_)
        {
            tlsProviderPtr_->recvData(&readBuffer_);
        }
        else if (encryptionPending_)
        {
        }
        else if (recvMsgCallback_)
        {
            recvMsgCallback_(shared_from_this(), &readBuffer_);
        }
        // Idle footprint: a fully drained receive buffer releases
        // its storage so idle connections cost ~0 buffer RAM (the
        // C10M common case). The callback contract is synchronous
        // consumption, so nothing readable remains here by design.
        if (readBuffer_.readableBytes() == 0)
        {
            readBuffer_.releaseAll();
        }
    }
}
void TcpConnectionImpl::extendLife()
{
    if (idleTimeout_ > 0)
    {
        auto now = Date::date();
        if (now < lastTimingWheelUpdateTime_.after(1.0))
            return;
        lastTimingWheelUpdateTime_ = now;
        auto entry = kickoffEntry_.lock();
        if (entry)
        {
            auto timingWheelPtr = timingWheelWeakPtr_.lock();
            if (timingWheelPtr)
                timingWheelPtr->insertEntry(idleTimeout_, entry);
        }
    }
}
void TcpConnectionImpl::writeCallback()
{
    loop_->assertInLoopThread();
    if (ioChannelPtr_->isWriting())
    {
        if (tlsProviderPtr_)
        {
            bool sentAll = tlsProviderPtr_->sendBufferedData();
            if (!sentAll)
            {
                return;
            }
        }
        if (streamRetryPending_)
        {
            ioChannelPtr_->disableWriting();
            return;
        }
        while (!writeBufferList_.empty())
        {
            auto &nodePtr = writeBufferList_.front();
            if (nodePtr->remainingBytes() == 0)
            {
                if (!nodePtr->isAsync() || !nodePtr->available())
                {
                    auto drained = std::move(writeBufferList_.front());
                    writeBufferList_.pop_front();
                    if (isMemBufferNode(drained) &&
                        zcInFlight_.count(drained.get()) == 0)
                        releaseMemBufferNode(std::move(drained));
                    // Nodes with an in-flight MSG_ZEROCOPY send are
                    // NOT returned to the reusable pool: pool reuse
                    // would overwrite bytes the kernel may still be
                    // reading. zcPending_ holds the owning reference
                    // until the completion (or timeout) releases it.
                }
                else
                {
                    ioChannelPtr_->disableWriting();
                    return;
                }
            }
            else
            {
                auto n = sendNodeInLoop(nodePtr);
                if (nodePtr->remainingBytes() > 0 || n < 0)
                    return;
            }
        }
        assert(writeBufferList_.empty());

        if (readPaused_)
        {
            readPaused_ = false;
            if (status_ == ConnStatus::Connected)
                ioChannelPtr_->enableReading();
        }

        if (encryptionPending_)
        {
            startPendingEncryption();
        }

        if (tlsProviderPtr_ == nullptr ||
            tlsProviderPtr_->getBufferedData().readableBytes() == 0)
        {
            ioChannelPtr_->disableWriting();
            if (status_ == ConnStatus::Disconnecting)
            {
                socketPtr_->closeWrite();
            }
            else if (closeOnEmpty_)
            {
                shutdown();
            }
        }
    }
    else
    {
        LOG_SYSERR << "no writing but write callback called";
    }
}
void TcpConnectionImpl::connectEstablished()
{
    auto thisPtr = shared_from_this();
    loop_->runInLoop([thisPtr]() {
        LOG_TRACE << "connectEstablished";
        assert(thisPtr->status_ == ConnStatus::Connecting);
        thisPtr->ioChannelPtr_->tie(thisPtr);
        thisPtr->ioChannelPtr_->enableReading();
        thisPtr->status_ = ConnStatus::Connected;

        if (thisPtr->tlsProviderPtr_)
        {
            thisPtr->armTlsHandshakeTimer();
            thisPtr->tlsProviderPtr_->startEncryption();
        }
        else if (thisPtr->connectionCallback_)
            thisPtr->connectionCallback_(thisPtr);
    });
}
void TcpConnectionImpl::handleClose()
{
    LOG_TRACE << "connection closed, fd=" << socketPtr_->fd();
    LOG_TRACE << "write buffer size: " << writeBufferList_.size();
    if (!writeBufferList_.empty())
    {
        LOG_TRACE << writeBufferList_.front()->isFile();
        LOG_TRACE << writeBufferList_.front()->isStream();
    }
    loop_->assertInLoopThread();
    disarmTlsHandshakeTimer();
    status_ = ConnStatus::Disconnected;
    // Release zerocopy bookkeeping. Dropping the node references is
    // safe even if the kernel still holds page pins for an
    // in-flight zerocopy send (pins survive userspace free), and
    // the socket is gone so no completion will be consumed.
    zcPending_.clear();
    zcInFlight_.clear();
    ioChannelPtr_->disableAll();
    auto guardThis = shared_from_this();
    if (connectionCallback_)
        connectionCallback_(guardThis);
    if (closeCallback_)
    {
        LOG_TRACE << "to call close callback";
        closeCallback_(guardThis);
    }
}
void TcpConnectionImpl::handleError()
{
    int err = socketPtr_->getSocketError();
    if (err == 0)
        return;
    const std::string name =
        localAddr_.toIpPort() + "--" + peerAddr_.toIpPort();
    if (err == EPIPE ||
#ifndef _WIN32
        err == EBADMSG ||
#endif
        err == ECONNRESET)
    {
        LOG_TRACE << "[" << name << "] - SO_ERROR = " << err << " "
                  << strerror_tl(err);
    }
    else
    {
        LOG_ERROR << "[" << name << "] - SO_ERROR = " << err << " "
                  << strerror_tl(err);
    }
}
void TcpConnectionImpl::pauseReading()
{
    auto thisPtr = shared_from_this();
    loop_->runInLoop([thisPtr]() {
        if (thisPtr->status_ == ConnStatus::Connected &&
            !thisPtr->readPaused_)
        {
            thisPtr->readPaused_ = true;
            thisPtr->ioChannelPtr_->disableReading();
        }
    });
}
void TcpConnectionImpl::resumeReading()
{
    auto thisPtr = shared_from_this();
    loop_->runInLoop([thisPtr]() {
        if (thisPtr->status_ == ConnStatus::Connected &&
            thisPtr->readPaused_)
        {
            thisPtr->readPaused_ = false;
            thisPtr->ioChannelPtr_->enableReading();
        }
    });
}
void TcpConnectionImpl::setTcpNoDelay(bool on)
{
    socketPtr_->setTcpNoDelay(on);
}
void TcpConnectionImpl::connectDestroyed()
{
    loop_->assertInLoopThread();
    disarmTlsHandshakeTimer();
    if (status_ == ConnStatus::Connected)
    {
        status_ = ConnStatus::Disconnected;
        ioChannelPtr_->disableAll();

        connectionCallback_(shared_from_this());
    }
    ioChannelPtr_->remove();
}
void TcpConnectionImpl::shutdown()
{
    auto thisPtr = shared_from_this();
    loop_->runInLoop([thisPtr]() {
        if (thisPtr->status_ == ConnStatus::Connected)
        {
            if (thisPtr->tlsProviderPtr_)
            {
                if (thisPtr->tlsProviderPtr_->getBufferedData()
                            .readableBytes() != 0 ||
                    !thisPtr->writeBufferList_.empty() ||
                    !thisPtr->pendingTlsWriteBufferList_.empty())
                {
                    thisPtr->closeOnEmpty_ = true;
                    return;
                }
                thisPtr->tlsProviderPtr_->close();
            }
            if (thisPtr->tlsProviderPtr_ == nullptr &&
                !thisPtr->writeBufferList_.empty())
            {
                thisPtr->closeOnEmpty_ = true;
                return;
            }
            thisPtr->status_ = ConnStatus::Disconnecting;
            if (!thisPtr->ioChannelPtr_->isWriting())
            {
                thisPtr->socketPtr_->closeWrite();
            }
        }
    });
}

void TcpConnectionImpl::forceClose()
{
    auto thisPtr = shared_from_this();
    loop_->runInLoop([thisPtr]() {
        if (thisPtr->status_ == ConnStatus::Connected ||
            thisPtr->status_ == ConnStatus::Disconnecting)
        {
            thisPtr->status_ = ConnStatus::Disconnecting;
            thisPtr->handleClose();

            if (thisPtr->tlsProviderPtr_)
                thisPtr->tlsProviderPtr_->close();
        }
    });
}

void TcpConnectionImpl::deferForceClose()
{
    if (forceCloseDeferred_)
        return;
    forceCloseDeferred_ = true;
    auto thisPtr = shared_from_this();
    loop_->queueInLoop([thisPtr]() {
        thisPtr->forceCloseDeferred_ = false;
        thisPtr->forceClose();
    });
}
size_t TcpConnectionImpl::queuedMemBytes() const
{
    size_t total = 0;
    const auto addList = [&total](const std::list<BufferNodePtr> &list) {
        for (const auto &node : list)
        {
            if (node->isFile())
                continue;
            if (node->isStream() && !node->isAsync())
                continue;
            const long long remaining = node->remainingBytes();
            if (remaining > 0)
                total += static_cast<size_t>(remaining);
        }
    };
    addList(writeBufferList_);
    addList(pendingTlsWriteBufferList_);
    if (tlsProviderPtr_)
    {
        total += tlsProviderPtr_->getBufferedData().readableBytes();
    }
    return total;
}
size_t TcpConnectionImpl::tlsBufferCapacity() const
{
    if (!tlsProviderPtr_)
        return 0;
    const auto &recv = tlsProviderPtr_->getRecvBuffer();
    const auto &write = tlsProviderPtr_->getBufferedData();
    return recv.readableBytes() + recv.writableBytes() +
           write.readableBytes() + write.writableBytes();
}
bool TcpConnectionImpl::checkQueuedWriteHardCap()
{
    if (!highWaterMarkCallback_)
        return false;
    const size_t queued = queuedMemBytes();
    if (queued > highWaterMarkLen_)
    {
        highWaterMarkCallback_(shared_from_this(), queued);
    }
    if (highWaterMarkLen_ > 0 && queued > kMaxQueuedMemWriteBytes)
    {
        LOG_ERROR << "queued write bytes exceed hard cap, force close";
        deferForceClose();
        return true;
    }
    return false;
}
#ifndef _WIN32
void TcpConnectionImpl::sendInLoop(const void *buffer, size_t length)
#else
void TcpConnectionImpl::sendInLoop(const char *buffer, size_t length)
#endif
{
    loop_->assertInLoopThread();
    if (status_ != ConnStatus::Connected)
    {
        LOG_DEBUG << "Connection is not connected,give up sending";
        return;
    }
    if (encryptionPending_ || tlsHandshakePending_)
    {
        if (pendingTlsWriteBufferList_.empty() ||
            pendingTlsWriteBufferList_.back()->isFile() ||
            pendingTlsWriteBufferList_.back()->isStream())
        {
            pendingTlsWriteBufferList_.push_back(acquireMemBufferNode());
        }
        pendingTlsWriteBufferList_.back()->append(static_cast<const char *>(
                                                      buffer),
                                                  length);
        checkQueuedWriteHardCap();
        return;
    }
    ssize_t sendLen = 0;
    if (!ioChannelPtr_->isWriting() && writeBufferList_.empty())
    {
        sendLen = writeInLoop(buffer, length);
        if (sendLen < 0)
        {
            LOG_TRACE << "write error";
            return;
        }
        length -= sendLen;
    }
    if (length > 0 && status_ == ConnStatus::Connected)
    {
        // A node with an in-flight MSG_ZEROCOPY chunk must not be
        // appended to: MsgBuffer growth/compaction would rewrite
        // bytes the kernel may still be reading from pinned pages.
        // Queue behind a fresh node instead. (zcInFlight_ is
        // always empty when zerocopy is off, so this is inert
        // then.)
        if (writeBufferList_.empty() || writeBufferList_.back()->isFile() ||
            writeBufferList_.back()->isStream() ||
            zcInFlight_.count(writeBufferList_.back().get()) != 0)
        {
            writeBufferList_.push_back(acquireMemBufferNode());
        }
        writeBufferList_.back()->append(static_cast<const char *>(buffer) +
                                            sendLen,
                                        length);
        if (checkQueuedWriteHardCap())
            return;
    }
}
void TcpConnectionImpl::send(const std::shared_ptr<std::string> &msgPtr)
{
    if (loop_->isInLoopThread())
    {
        sendInLoop(msgPtr->data(), msgPtr->length());
    }
    else
    {
        loop_->queueInLoop([thisPtr = shared_from_this(), msgPtr]() {
            thisPtr->sendInLoop(msgPtr->data(), msgPtr->length());
        });
    }
}
void TcpConnectionImpl::send(const std::shared_ptr<MsgBuffer> &msgPtr)
{
    if (loop_->isInLoopThread())
    {
        sendInLoop(msgPtr->peek(), msgPtr->readableBytes());
    }
    else
    {
        loop_->queueInLoop([thisPtr = shared_from_this(), msgPtr]() {
            thisPtr->sendInLoop(msgPtr->peek(), msgPtr->readableBytes());
        });
    }
}
void TcpConnectionImpl::send(const char *msg, size_t len)
{
    if (loop_->isInLoopThread())
    {
        sendInLoop(msg, len);
    }
    else
    {
        auto buffer = std::make_shared<std::string>(msg, len);
        loop_->queueInLoop(
            [thisPtr = shared_from_this(), buffer = std::move(buffer)]() {
                thisPtr->sendInLoop(buffer->data(), buffer->length());
            });
    }
}
void TcpConnectionImpl::send(const void *msg, size_t len)
{
    if (loop_->isInLoopThread())
    {
#ifndef _WIN32
        sendInLoop(msg, len);
#else
        sendInLoop(static_cast<const char *>(msg), len);
#endif
    }
    else
    {
        auto buffer =
            std::make_shared<std::string>(static_cast<const char *>(msg), len);
        loop_->queueInLoop(
            [thisPtr = shared_from_this(), buffer = std::move(buffer)]() {
                thisPtr->sendInLoop(buffer->data(), buffer->length());
            });
    }
}
void TcpConnectionImpl::send(const std::string &msg)
{
    if (loop_->isInLoopThread())
    {
        sendInLoop(msg.data(), msg.length());
    }
    else
    {
        loop_->queueInLoop([thisPtr = shared_from_this(), msg]() {
            thisPtr->sendInLoop(msg.data(), msg.length());
        });
    }
}
void TcpConnectionImpl::send(std::string &&msg)
{
    if (loop_->isInLoopThread())
    {
        sendInLoop(msg.data(), msg.length());
    }
    else
    {
        loop_->queueInLoop(
            [thisPtr = shared_from_this(), msg = std::move(msg)]() {
                thisPtr->sendInLoop(msg.data(), msg.length());
            });
    }
}

void TcpConnectionImpl::send(const MsgBuffer &buffer)
{
    if (loop_->isInLoopThread())
    {
        sendInLoop(buffer.peek(), buffer.readableBytes());
    }
    else
    {
        loop_->queueInLoop([thisPtr = shared_from_this(), buffer]() {
            thisPtr->sendInLoop(buffer.peek(), buffer.readableBytes());
        });
    }
}

void TcpConnectionImpl::send(MsgBuffer &&buffer)
{
    if (loop_->isInLoopThread())
    {
        sendInLoop(buffer.peek(), buffer.readableBytes());
    }
    else
    {
        loop_->queueInLoop(
            [thisPtr = shared_from_this(), buffer = std::move(buffer)]() {
                thisPtr->sendInLoop(buffer.peek(), buffer.readableBytes());
            });
    }
}
void TcpConnectionImpl::sendFile(const char *fileName,
                                 long long offset,
                                 long long length)
{
    assert(fileName);
#ifdef _WIN32
    sendFile(utils::toWidePath(fileName).c_str(), offset, length);
#else
    auto fileNode = BufferNode::newFileBufferNode(fileName, offset, length);

    if (!fileNode->available())
    {
        LOG_SYSERR << fileName << " open error";
        return;
    }

    sendFile(std::move(fileNode));
#endif
}

void TcpConnectionImpl::sendFile(const wchar_t *fileName,
                                 long long offset,
                                 long long length)
{
    assert(fileName);
#ifndef _WIN32
    sendFile(utils::toNativePath(fileName).c_str(), offset, length);
#else
    auto fileNode = BufferNode::newFileBufferNode(fileName, offset, length);
    if (!fileNode->available())
    {
        LOG_SYSERR << fileName << " open error";
        return;
    }
    sendFile(std::move(fileNode));
#endif
}

void TcpConnectionImpl::sendFile(BufferNodePtr &&fileNode)
{
    assert(fileNode->isFile() && fileNode->remainingBytes() > 0);
    if (loop_->isInLoopThread())
    {
        if (encryptionPending_ || tlsHandshakePending_)
        {
            pendingTlsWriteBufferList_.push_back(std::move(fileNode));
            return;
        }
        if (writeBufferList_.empty())
        {
            auto n = sendNodeInLoop(fileNode);
            if (fileNode->remainingBytes() > 0 && n >= 0)
                writeBufferList_.push_back(std::move(fileNode));
            return;
        }
        else
        {
            writeBufferList_.push_back(std::move(fileNode));
        }
    }
    else
    {
        loop_->queueInLoop([thisPtr = shared_from_this(),
                            node = std::move(fileNode)]() mutable {
            if (thisPtr->encryptionPending_ || thisPtr->tlsHandshakePending_)
            {
                thisPtr->pendingTlsWriteBufferList_.push_back(std::move(node));
                return;
            }
            if (thisPtr->writeBufferList_.empty())
            {
                auto n = thisPtr->sendNodeInLoop(node);
                if (node->remainingBytes() > 0 && n >= 0)
                    thisPtr->writeBufferList_.push_back(std::move(node));
            }
            else
            {
                thisPtr->writeBufferList_.push_back(std::move(node));
            }
        });
    }
}

void TcpConnectionImpl::sendStream(
    std::function<std::size_t(char *, std::size_t)> callback)
{
    auto node = BufferNode::newStreamBufferNode(std::move(callback));
    if (loop_->isInLoopThread())
    {
        if (encryptionPending_ || tlsHandshakePending_)
        {
            pendingTlsWriteBufferList_.push_back(std::move(node));
            return;
        }
        if (writeBufferList_.empty())
        {
            auto n = sendNodeInLoop(node);
            if (node->remainingBytes() > 0 && n >= 0)
                writeBufferList_.push_back(std::move(node));
            return;
        }
        else
        {
            writeBufferList_.push_back(std::move(node));
        }
    }
    else
    {
        loop_->queueInLoop([thisPtr = shared_from_this(),
                            node = std::move(node)]() mutable {
            LOG_TRACE << "Push send stream to list";
            if (thisPtr->encryptionPending_ || thisPtr->tlsHandshakePending_)
            {
                thisPtr->pendingTlsWriteBufferList_.push_back(std::move(node));
                return;
            }
            if (thisPtr->writeBufferList_.empty())
            {
                auto n = thisPtr->sendNodeInLoop(node);
                if (node->remainingBytes() > 0 && n >= 0)
                    thisPtr->writeBufferList_.push_back(std::move(node));
            }
            else
            {
                thisPtr->writeBufferList_.push_back(std::move(node));
            }
        });
    }
}
static constexpr ssize_t kMaxStreamBytesPerLoopTurn = 64 * 1024;
static constexpr double kStreamPendingRetryDelay = 0.01;

ssize_t TcpConnectionImpl::sendNodeInLoop(const BufferNodePtr &nodePtr)
{
    loop_->assertInLoopThread();
    drainZeroCopyCompletions();
#ifdef __linux__
    if (nodePtr->isFile() && !tlsProviderPtr_)
    {
        static const long long kMaxSendBytes = 0x7ffff000;
        LOG_TRACE << "send file in loop using linux kernel sendfile()";
        auto toSend = nodePtr->remainingBytes();
        if (toSend <= 0)
        {
            LOG_ERROR << "0 or negative bytes to send";
            return -1;
        }
        auto bytesSent =
            sendfile(socketPtr_->fd(),
                     nodePtr->getFd(),
                     nullptr,
                     static_cast<size_t>(
                         toSend < kMaxSendBytes ? toSend : kMaxSendBytes));
        if (bytesSent > 0)
        {
            nodePtr->retrieve(bytesSent);
            bytesSent_ += bytesSent;
        }
        else if (!isEAGAIN())
            return -1;
        extendLife();
        if (bytesSent < toSend)
        {
            LOG_TRACE << "bytesSent = " << bytesSent << " toSend = " << toSend;
            if (!ioChannelPtr_->isWriting())
                ioChannelPtr_->enableWriting();
        }
        return bytesSent;
    }
#endif
    LOG_TRACE << "send node in loop";
    const char *data;
    size_t len;
    ssize_t hasSent = 0;
    while ((nodePtr->remainingBytes() > 0))
    {
        if (hasSent >= kMaxStreamBytesPerLoopTurn)
        {
            if (!ioChannelPtr_->isWriting())
                ioChannelPtr_->enableWriting();
            break;
        }
        nodePtr->getData(data, len);
        if (len == 0)
        {
            if (nodePtr->isPending())
            {
                streamRetryPending_ = true;
                if (ioChannelPtr_->isWriting() &&
                    (!tlsProviderPtr_ ||
                     tlsProviderPtr_->getBufferedData().readableBytes() == 0))
                    ioChannelPtr_->disableWriting();
                std::weak_ptr<TcpConnectionImpl> weakPtr = shared_from_this();
                loop_->runAfter(kStreamPendingRetryDelay, [weakPtr]() {
                    auto thisPtr = weakPtr.lock();
                    if (thisPtr && thisPtr->status_ == ConnStatus::Connected)
                    {
                        thisPtr->streamRetryPending_ = false;
                        if (!thisPtr->ioChannelPtr_->isWriting())
                            thisPtr->ioChannelPtr_->enableWriting();
                    }
                });
                break;
            }
            nodePtr->done();
            break;
        }
        ssize_t nWritten;
        bool sentViaZeroCopy = false;
        if (zeroCopyEnabled_ && !zeroCopyFailed_ && !tlsProviderPtr_ &&
            len >= kZeroCopyMinBytes && !nodePtr->isStream() &&
            !nodePtr->isAsync())
        {
            nWritten = sendZeroCopyInLoop(data, len);
            if (nWritten >= 0)
            {
                // A 0 return is the EAGAIN path: nothing was
                // handed to the kernel, so no completion will
                // ever arrive for this chunk and registering it
                // would stall the node until the timeout.
                sentViaZeroCopy = nWritten > 0;
            }
            else if (nWritten == -2)
            {
                nWritten = writeInLoop(data, len);
            }
        }
        else
        {
            nWritten = writeInLoop(data, len);
        }
        if (nWritten >= 0)
        {
            if (sentViaZeroCopy)
            {
                // Kernel holds page pins on this range until the
                // zerocopy completion arrives; keep the node alive
                // and out of the reuse pool until then (see
                // drainZeroCopyCompletions). retrieve() below only
                // advances the read offset and never mutates the
                // pinned bytes; sendInLoop also refuses to append
                // to an in-flight node (see the guard there).
                zcPending_.push_back(ZeroCopyPending{
                    nodePtr, std::chrono::steady_clock::now()});
                ++zcInFlight_[nodePtr.get()];
                ensureZeroCopyTimer();
            }
            hasSent += nWritten;
            nodePtr->retrieve(nWritten);
            if (static_cast<std::size_t>(nWritten) < len)
            {
                if (sentViaZeroCopy && !ioChannelPtr_->isWriting())
                    ioChannelPtr_->enableWriting();
                break;
            }
            continue;
        }
        else
        {
            LOG_TRACE << "error(" << errno << ") on send Node in loop";
            return -1;
        }
    }
    return hasSent;
}
#ifndef _WIN32
ssize_t TcpConnectionImpl::writeRaw(const void *buffer, size_t length)
#else
ssize_t TcpConnectionImpl::writeRaw(const char *buffer, size_t length)
#endif
{
#ifndef _WIN32
    int nWritten = write(socketPtr_->fd(), buffer, length);
#else
    int nWritten =
        ::send(socketPtr_->fd(), buffer, static_cast<int>(length), 0);
    errno = (nWritten < 0) ? ::WSAGetLastError() : 0;
#endif
    if (nWritten > 0)
        bytesSent_ += nWritten;
    else if (!isEAGAIN())
        return nWritten;
    if (nWritten < 0)
    {
        nWritten = 0;
    }
    if (nWritten < static_cast<int>(length))
    {
        LOG_TRACE << "nWritten = " << nWritten << " length = " << length;
        if (!ioChannelPtr_->isWriting())
            ioChannelPtr_->enableWriting();
    }
    extendLife();
    return nWritten;
}

#ifndef _WIN32
ssize_t TcpConnectionImpl::writeInLoop(const void *buffer, size_t length)
#else
ssize_t TcpConnectionImpl::writeInLoop(const char *buffer, size_t length)
#endif
{
    if (tlsProviderPtr_)
        return tlsProviderPtr_->sendData((const char *)buffer, length);
    else
        return writeRaw(buffer, length);
}

void TcpConnectionImpl::setZeroCopyEnabled(bool enabled)
{
    if (!enabled)
    {
        zeroCopyEnabled_ = false;
        return;
    }
    if (socketPtr_->setZeroCopy(true))
    {
        zeroCopyEnabled_ = true;
    }
    else
    {
        LOG_WARN << "SO_ZEROCOPY unavailable on this socket; "
                    "MSG_ZEROCOPY stays disabled for this connection";
    }
}

ssize_t TcpConnectionImpl::sendZeroCopyInLoop(const char *data, size_t length)
{
#if defined(__linux__) && defined(MSG_ZEROCOPY)
    struct iovec iov;
    iov.iov_base = const_cast<char *>(data);
    iov.iov_len = length;
    struct msghdr msg;
    std::memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    const ssize_t n =
        ::sendmsg(socketPtr_->fd(), &msg, static_cast<int>(MSG_ZEROCOPY));
    if (n >= 0)
    {
        bytesSent_ += static_cast<size_t>(n);
        extendLife();
        return n;
    }
    if (isEAGAIN())
    {
        return 0;
    }
    if (errno == EINVAL || errno == ENOBUFS || errno == ENOMEM ||
        errno == EOPNOTSUPP)
    {
        // Kernel/sockopt does not support zerocopy here: disable
        // permanently for this connection and let the caller fall
        // back to a plain write of the same data (nothing was sent).
        if (!zeroCopyFailed_)
        {
            zeroCopyFailed_ = true;
            zeroCopyEnabled_ = false;
            LOG_WARN << "MSG_ZEROCOPY send failed (" << std::strerror(errno)
                     << "); falling back to plain sends";
        }
        return -2;
    }
    return -1;
#else
    (void)data;
    (void)length;
    return -2;
#endif
}

void TcpConnectionImpl::ensureZeroCopyTimer()
{
    if (zeroCopyTimerArmed_ || zcPending_.empty())
        return;
    zeroCopyTimerArmed_ = true;
    std::weak_ptr<TcpConnectionImpl> weakPtr = shared_from_this();
    loop_->runAfter(0.001, [weakPtr]() {
        auto thisPtr = weakPtr.lock();
        if (!thisPtr)
            return;
        thisPtr->zeroCopyTimerArmed_ = false;
        thisPtr->drainZeroCopyCompletions();
        if (!thisPtr->zcPending_.empty())
            thisPtr->ensureZeroCopyTimer();
    });
}

void TcpConnectionImpl::drainZeroCopyCompletions()
{
    if (zcPending_.empty())
        return;
    const auto releaseOneInFlight = [this](BufferNode *node) {
        auto it = zcInFlight_.find(node);
        if (it != zcInFlight_.end() && --it->second == 0)
            zcInFlight_.erase(it);
    };
#if defined(__linux__) && defined(MSG_ZEROCOPY)
    // Harvest zerocopy completions from the socket error queue.
    // Completions arrive in send order, one per sendmsg skb, so
    // each SO_EE_ORIGIN_ZEROCOPY control message releases the
    // oldest pending node.
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(sock_extended_err))];
    char payload[64];
    for (;;)
    {
        struct iovec iov;
        iov.iov_base = payload;
        iov.iov_len = sizeof(payload);
        struct msghdr msg;
        std::memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        const ssize_t n = ::recvmsg(socketPtr_->fd(),
                                    &msg,
                                    static_cast<int>(MSG_ERRQUEUE | MSG_DONTWAIT));
        if (n < 0)
            break;  // EAGAIN: no (more) completions right now
        bool completed = false;
        for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
             cmsg = CMSG_NXTHDR(&msg, cmsg))
        {
            if (cmsg->cmsg_level == SOL_IP &&
                cmsg->cmsg_type == IP_RECVERR &&
                cmsg->cmsg_len >= CMSG_LEN(sizeof(sock_extended_err)))
            {
                const auto *err = reinterpret_cast<const sock_extended_err *>(
                    CMSG_DATA(cmsg));
                if (err->ee_origin == SO_EE_ORIGIN_ZEROCOPY)
                    completed = true;
            }
        }
        if (!completed)
            break;
        if (!zcPending_.empty())
        {
            releaseOneInFlight(zcPending_.front().node.get());
            zcPending_.pop_front();
        }
    }
#endif
    // Timeout force-complete: the kernel may drop zerocopy
    // notifications under memory pressure; never stall the write
    // queue forever waiting for one. (Freeing is safe regardless:
    // the kernel pins the pages until transmission finishes, so
    // releasing our reference cannot corrupt the in-flight data —
    // what matters is only that reuse no longer mutates in place,
    // which the pool gate in the write loop enforces separately.)
    const auto now = std::chrono::steady_clock::now();
    while (!zcPending_.empty() &&
           now - zcPending_.front().sentAt >
               std::chrono::milliseconds(250))
    {
        LOG_TRACE << "zerocopy completion timeout; force-completing";
        releaseOneInFlight(zcPending_.front().node.get());
        zcPending_.pop_front();
    }
    if (!zcPending_.empty())
        ensureZeroCopyTimer();
}

#if !(defined(USE_OPENSSL) || defined(USE_BOTAN))
SSLContextPtr trantor::newSSLContext(const TLSPolicy &policy, bool isServer)
{
    (void)policy;
    (void)isServer;
    throw std::runtime_error("SSL is not supported");
}

std::shared_ptr<TLSProvider> trantor::newTLSProvider(TcpConnection *conn,
                                                     TLSPolicyPtr policy,
                                                     SSLContextPtr sslContext)
{
    (void)conn;
    (void)policy;
    (void)sslContext;
    throw std::runtime_error("SSL is not supported");
}
#endif

void TcpConnectionImpl::startEncryption(
    TLSPolicyPtr policy,
    bool isServer,
    std::function<void(const TcpConnectionPtr &)> upgradeCallback)
{
    if (!loop_->isInLoopThread())
    {
        loop_->queueInLoop(
            [thisPtr = shared_from_this(),
             policy = std::move(policy),
             isServer,
             upgradeCallback = std::move(upgradeCallback)]() mutable {
                thisPtr->startEncryption(std::move(policy),
                                         isServer,
                                         std::move(upgradeCallback));
            });
        return;
    }

    if (tlsProviderPtr_ || encryptionPending_)
    {
        LOG_ERROR << "TLS is already started";
        return;
    }

    pendingTlsPolicy_ = std::move(policy);
    pendingTlsIsServer_ = isServer;
    pendingUpgradeCallback_ = std::move(upgradeCallback);
    encryptionPending_ = true;
    if (writeBufferList_.empty())
        startPendingEncryption();
}

void TcpConnectionImpl::startPendingEncryption()
{
    loop_->assertInLoopThread();
    assert(encryptionPending_);
    assert(!tlsProviderPtr_);
    assert(writeBufferList_.empty());
    assert(pendingTlsPolicy_);

    auto policy = std::move(pendingTlsPolicy_);
    auto upgradeCallback = std::move(pendingUpgradeCallback_);
    const bool isServer = pendingTlsIsServer_;
    encryptionPending_ = false;
    tlsHandshakePending_ = true;

    auto sslContextPtr = newSSLContext(*policy, isServer);
    tlsProviderPtr_ =
        newTLSProvider(this, std::move(policy), std::move(sslContextPtr));
    tlsProviderPtr_->setWriteCallback(onSslWrite);
    tlsProviderPtr_->setErrorCallback(onSslError);
    tlsProviderPtr_->setHandshakeCallback(onHandshakeFinished);
    tlsProviderPtr_->setMessageCallback(onSslMessage);
    tlsProviderPtr_->setCloseCallback(onSslCloseAlert);
    upgradeCallback_ = std::move(upgradeCallback);
    armTlsHandshakeTimer();
    tlsProviderPtr_->startEncryption();

    if (readBuffer_.readableBytes() != 0)
        tlsProviderPtr_->recvData(&readBuffer_);
}

void TcpConnectionImpl::armTlsHandshakeTimer()
{
    if (tlsHandshakeTimeout_ == 0 || tlsHandshakeTimerArmed_ || !loop_)
        return;
    const uint64_t generation = ++tlsHandshakeGeneration_;
    std::weak_ptr<TcpConnectionImpl> weakPtr = shared_from_this();
    tlsHandshakeTimer_ =
        loop_->runAfter(static_cast<double>(tlsHandshakeTimeout_),
                        [weakPtr, generation]() mutable {
                            auto self = weakPtr.lock();
                            if (!self ||
                                self->tlsHandshakeGeneration_ != generation ||
                                !self->tlsHandshakeTimerArmed_)
                            {
                                return;
                            }
                            self->tlsHandshakeTimerArmed_ = false;
                            self->tlsHandshakeTimer_ = 0;
                            LOG_WARN << "TLS handshake timeout, "
                                        "close connection";
                            self->deferForceClose();
                        });
    tlsHandshakeTimerArmed_ = true;
}
void TcpConnectionImpl::disarmTlsHandshakeTimer()
{
    ++tlsHandshakeGeneration_;
    if (tlsHandshakeTimerArmed_)
    {
        loop_->invalidateTimer(tlsHandshakeTimer_);
        tlsHandshakeTimerArmed_ = false;
        tlsHandshakeTimer_ = 0;
    }
}

void TcpConnectionImpl::finishEncryptionHandshake()
{
    if (!tlsHandshakePending_)
        return;
    disarmTlsHandshakeTimer();
    tlsHandshakePending_ = false;
    writeBufferList_.splice(writeBufferList_.end(), pendingTlsWriteBufferList_);
    if (!writeBufferList_.empty() && !ioChannelPtr_->isWriting())
        ioChannelPtr_->enableWriting();
}

void TcpConnectionImpl::onSslError(TcpConnection *self, SSLError err)
{
    if (self->sslErrorCallback_)
        self->sslErrorCallback_(err);
    static_cast<TcpConnectionImpl *>(self)->deferForceClose();
}
void TcpConnectionImpl::onHandshakeFinished(TcpConnection *self)
{
    auto connPtr = ((TcpConnectionImpl *)self)->shared_from_this();
    connPtr->finishEncryptionHandshake();
    if (connPtr->upgradeCallback_)
    {
        connPtr->upgradeCallback_(connPtr);
        connPtr->upgradeCallback_ = nullptr;
    }
    else if (self->connectionCallback_)
        self->connectionCallback_(connPtr);
}
void TcpConnectionImpl::onSslMessage(TcpConnection *self, MsgBuffer *buffer)
{
    if (self->recvMsgCallback_)
        self->recvMsgCallback_(((TcpConnectionImpl *)self)->shared_from_this(),
                               buffer);
}
ssize_t TcpConnectionImpl::onSslWrite(TcpConnection *self,
                                      const void *data,
                                      size_t len)
{
    auto connPtr = (TcpConnectionImpl *)self;
    return connPtr->writeRaw((const char *)data, len);
}
void TcpConnectionImpl::onSslCloseAlert(TcpConnection *self)
{
    self->shutdown();
}
class AsyncStreamImpl : public AsyncStream
{
  public:
    explicit AsyncStreamImpl(std::function<bool(const char *, size_t)> callback)
        : callback_(std::move(callback))
    {
    }
    AsyncStreamImpl() = delete;
    bool send(const char *data, size_t len) override
    {
        return callback_(data, len);
    }
    void close() override
    {
        callback_(nullptr, 0);
        callback_ = nullptr;
    }
    ~AsyncStreamImpl() override
    {
        if (callback_)
            callback_(nullptr, 0);
    }

  private:
    std::function<bool(const char *, size_t)> callback_;
};
AsyncStreamPtr TcpConnectionImpl::sendAsyncStream(bool disableKickoff)
{
    auto asyncStreamNode = BufferNode::newAsyncStreamBufferNode();
    std::weak_ptr<TcpConnectionImpl> weakPtr = shared_from_this();
    auto asyncStream = std::make_unique<AsyncStreamImpl>(
        [asyncStreamNode, weakPtr = std::move(weakPtr)](const char *data,
                                                        size_t len) -> bool {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                LOG_DEBUG << "Connection is closed,give up sending";
                return false;
            }
            if (thisPtr->status_ != ConnStatus::Connected)
            {
                LOG_DEBUG << "Connection is not connected,give up sending";
                return false;
            }
            if (thisPtr->loop_->isInLoopThread())
            {
                thisPtr->sendAsyncDataInLoop(asyncStreamNode, data, len);
            }
            else
            {
                if (data)
                {
                    std::string buffer(data, len);
                    thisPtr->loop_->queueInLoop([thisPtr,
                                                 asyncStreamNode,
                                                 buffer = std::move(buffer)]() {
                        thisPtr->sendAsyncDataInLoop(asyncStreamNode,
                                                     buffer.data(),
                                                     buffer.length());
                    });
                }
                else
                {
                    thisPtr->loop_->queueInLoop([thisPtr, asyncStreamNode]() {
                        thisPtr->sendAsyncDataInLoop(asyncStreamNode,
                                                     nullptr,
                                                     0);
                    });
                }
            }
            return true;
        });
    if (loop_->isInLoopThread())
    {
        if (disableKickoff)
        {
            auto entry = kickoffEntry_.lock();
            if (entry)
            {
                entry->reset();
                kickoffEntry_.reset();
            }
            idleTimeoutBackup_ = idleTimeout_;
            idleTimeout_ = 0;
        }

        if (encryptionPending_ || tlsHandshakePending_)
            pendingTlsWriteBufferList_.push_back(asyncStreamNode);
        else
            writeBufferList_.push_back(asyncStreamNode);
    }
    else
    {
        loop_->queueInLoop([this,
                            thisPtr = shared_from_this(),
                            node = std::move(asyncStreamNode),
                            disableKickoff]() mutable {
            if (disableKickoff)
            {
                auto entry = kickoffEntry_.lock();
                if (entry)
                {
                    entry->reset();
                    kickoffEntry_.reset();
                }
                idleTimeoutBackup_ = idleTimeout_;
                idleTimeout_ = 0;
            }

            if (thisPtr->encryptionPending_ || thisPtr->tlsHandshakePending_)
            {
                thisPtr->pendingTlsWriteBufferList_.push_back(std::move(node));
            }
            else if (thisPtr->writeBufferList_.empty() &&
                     node->remainingBytes() > 0)
            {
                auto n = thisPtr->sendNodeInLoop(node);
                if (n >= 0 && (node->remainingBytes() > 0 || node->available()))
                    thisPtr->writeBufferList_.push_back(std::move(node));
            }
            else
            {
                thisPtr->writeBufferList_.push_back(std::move(node));
            }
        });
    }
    return asyncStream;
}
void TcpConnectionImpl::sendAsyncDataInLoop(const BufferNodePtr &node,
                                            const char *data,
                                            size_t len)
{
    loop_->assertInLoopThread();
    const bool isPendingTlsNode =
        std::find(pendingTlsWriteBufferList_.begin(),
                  pendingTlsWriteBufferList_.end(),
                  node) != pendingTlsWriteBufferList_.end();
    if (data)
    {
        if (len > 0)
        {
            if (!isPendingTlsNode && !writeBufferList_.empty() &&
                node == writeBufferList_.front() && node->remainingBytes() == 0)
            {
                auto nWritten = writeInLoop(data, len);
                if (nWritten < 0)
                {
                    LOG_TRACE << "write error";
                    return;
                }
                if (static_cast<size_t>(nWritten) < len)
                {
                    node->append(data + nWritten, len - nWritten);
                    checkQueuedWriteHardCap();
                }
            }
            else
            {
                node->append(data, len);
                checkQueuedWriteHardCap();
            }
        }
    }
    else
    {
        node->done();
        if (!isPendingTlsNode && !writeBufferList_.empty() &&
            node == writeBufferList_.front() && !ioChannelPtr_->isWriting())
            ioChannelPtr_->enableWriting();

        if (idleTimeoutBackup_ > 0)
        {
            auto timingWheel = timingWheelWeakPtr_.lock();
            if (timingWheel)
            {
                auto entry = std::make_shared<KickoffEntry>(shared_from_this());
                kickoffEntry_ = entry;
                idleTimeout_ = idleTimeoutBackup_;
                idleTimeoutBackup_ = 0;
                timingWheel->insertEntry(idleTimeout_, std::move(entry));
            }
        }
    }
}
