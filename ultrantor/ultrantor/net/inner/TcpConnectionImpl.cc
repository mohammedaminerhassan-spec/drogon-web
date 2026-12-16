#include "TcpConnectionImpl.h"
#include "Socket.h"
#include "Channel.h"
#include "Poller.h"
#include <ultrantor/utils/Utilities.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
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

using namespace ultrantor;

int TcpConnectionImpl::socketFd() const
{
    return socketPtr_ ? socketPtr_->fd() : -1;
}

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
    if (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR ||
        errno == 0)
    {
        LOG_TRACE << "transient write error";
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
constexpr size_t kMaxPooledMemBufferNodes = 64;
constexpr size_t kMaxPooledNodeBytes = 64 * 1024;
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
    if (node->capacityBytes() > kMaxPooledNodeBytes)
        return;
    node->retrieve((std::numeric_limits<size_t>::max)());
    node->prepareForReuse();
    pool.push_back(std::move(node));
}
bool isMemBufferNode(const BufferNodePtr &node)
{
    return !node->isFile() && !node->isStream() && !node->isAsync();
}
bool ioUringSendRequestedByEnvironment()
{
    static const bool requested = []() {
        const char *value = std::getenv("ULTRANTOR_IO_URING_SEND_ZC");
        if (value == nullptr)
            return false;
        return std::strcmp(value, "1") == 0 ||
               std::strcmp(value, "true") == 0 ||
               std::strcmp(value, "TRUE") == 0 ||
               std::strcmp(value, "on") == 0 ||
               std::strcmp(value, "ON") == 0 ||
               std::strcmp(value, "yes") == 0 ||
               std::strcmp(value, "YES") == 0;
    }();
    return requested;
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
    socketPtr_->setTcpNoDelay(true);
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

bool TcpConnectionImpl::drainMultishotStaged()
{
    auto *poller = loop_->poller();
    if (poller == nullptr || ioChannelPtr_ == nullptr)
        return false;
    Channel *channel = ioChannelPtr_.get();
    if (!poller->channelUsesMultishotRecv(channel))
        return false;
    std::size_t total = 0;
    for (;;)
    {
        const std::size_t pending = poller->stagedRecvBytes(channel);
        if (pending == 0)
            break;
        readBuffer_.ensureWritableBytes(pending);
        std::size_t outLen = 0;
        if (!poller->takeStagedRecv(
                channel, readBuffer_.beginWrite(), pending, &outLen) ||
            outLen == 0)
            break;
        readBuffer_.hasWritten(outLen);
        total += outLen;
    }
    if (total > 0)
    {
        bytesReceived_ += total;
        noteReadBufferPeak();
    }
    return total > 0;
}

void TcpConnectionImpl::disarmMultishotRecv()
{
    if (loop_ == nullptr || ioChannelPtr_ == nullptr)
        return;
    auto *poller = loop_->poller();
    if (poller != nullptr)
        poller->disarmMultishotRecv(ioChannelPtr_.get());
}

void TcpConnectionImpl::readCallback()
{
    loop_->assertInLoopThread();
    {
        const bool staged = drainMultishotStaged();
        bool multishotArmed = staged;
        if (!multishotArmed && loop_->poller() != nullptr &&
            ioChannelPtr_ != nullptr)
        {
            multishotArmed =
                loop_->poller()->channelUsesMultishotRecv(ioChannelPtr_.get());
        }
        if (staged)
        {
            extendLife();
            if (tlsProviderPtr_)
            {
                tlsProviderPtr_->recvData(&readBuffer_);
                if (readBuffer_.readableBytes() == 0)
                    releaseReadBufferIfOversized();
                return;
            }
            if (encryptionPending_)
            {
                return;
            }
            if (recvMsgCallback_)
                recvMsgCallback_(shared_from_this(), &readBuffer_);
            if (loop_->poller() != nullptr && ioChannelPtr_ != nullptr &&
                loop_->poller()->takeMultishotEof(ioChannelPtr_.get()))
            {
                for (int i = 0; i < 8 && readBuffer_.readableBytes() > 0 &&
                     recvMsgCallback_;
                     ++i)
                {
                    const std::size_t before = readBuffer_.readableBytes();
                    recvMsgCallback_(shared_from_this(), &readBuffer_);
                    if (readBuffer_.readableBytes() >= before)
                        break;
                }
                if (readBuffer_.readableBytes() == 0)
                    releaseReadBufferIfOversized();
                handleClose();
                return;
            }
            if (status_ != ConnStatus::Connected || readPaused_ ||
                tlsProviderPtr_ || encryptionPending_)
            {
                extendLife();
                if (status_ == ConnStatus::Connected &&
                    readBuffer_.readableBytes() == 0)
                    releaseReadBufferIfOversized();
                return;
            }
            if (multishotArmed)
            {
                if (readBuffer_.readableBytes() == 0)
                    releaseReadBufferIfOversized();
                return;
            }
        }
        else if (multishotArmed)
        {
            return;
        }
    }
    if (tlsProviderPtr_ || encryptionPending_)
    {
        if (tlsProviderPtr_ && tlsProviderPtr_->pullsFromSocket())
        {
            extendLife();
            tlsProviderPtr_->recvData(&readBuffer_);
            return;
        }
        // Memory-BIO TLS (and pre-TLS buffering): decrypt-read in a
        // bounded loop like the plain path below, instead of one
        // read per readiness event (which re-enters poll/epoll_wait
        // per chunk on large TLS transfers).
        static constexpr int kMaxTlsReadsPerEvent = 8;
        size_t tlsTotalReceived = 0;
        for (int i = 0; i < kMaxTlsReadsPerEvent; ++i)
        {
            int ret = 0;
            ssize_t n = readBuffer_.readFd(socketPtr_->fd(), &ret);
            if (n == 0)
            {
                handleClose();
                return;
            }
            if (n < 0)
            {
                if (errno == EINTR || errno == EWOULDBLOCK
#ifndef _WIN32
                    || errno == EAGAIN
#endif
                )
                {
                    if (tlsTotalReceived > 0)
                        extendLife();
                    if (readBuffer_.readableBytes() == 0)
                        releaseReadBufferIfOversized();
                    return;
                }
                if (errno == EPIPE || errno == ECONNRESET)
                {
                    handleClose();
                    return;
                }
#ifdef _WIN32
                if (errno == WSAECONNABORTED)
                {
                    handleClose();
                    return;
                }
#endif
                LOG_SYSERR << "read socket error";
                handleClose();
                return;
            }
            tlsTotalReceived += static_cast<size_t>(n);
            extendLife();
            bytesReceived_ += n;
            noteReadBufferPeak();
            if (tlsProviderPtr_)
            {
                tlsProviderPtr_->recvData(&readBuffer_);
            }
            if (status_ != ConnStatus::Connected || readPaused_)
                break;
        }
        if (tlsTotalReceived > 0)
            extendLife();
        if (readBuffer_.readableBytes() == 0)
        {
            releaseReadBufferIfOversized();
        }
        return;
    }
    static constexpr int kMaxReadsPerEvent = 8;
    size_t totalReceived = 0;
    for (int i = 0; i < kMaxReadsPerEvent; ++i)
    {
        int ret = 0;
        ssize_t n = readBuffer_.readFd(socketPtr_->fd(), &ret);
        if (n == 0)
        {
            handleClose();
            return;
        }
        if (n < 0)
        {
            if (errno == EINTR || errno == EWOULDBLOCK
#ifndef _WIN32
                || errno == EAGAIN
#endif
            )
            {
                if (totalReceived > 0)
                    extendLife();
                if (readBuffer_.readableBytes() == 0)
                    releaseReadBufferIfOversized();
                return;
            }
            if (errno == EPIPE || errno == ECONNRESET)
            {
                handleClose();
                return;
            }
#ifdef _WIN32
            if (errno == WSAECONNABORTED)
            {
                handleClose();
                return;
            }
#endif
            LOG_SYSERR << "read socket error";
            handleClose();
            return;
        }
        totalReceived += static_cast<size_t>(n);
        bytesReceived_ += n;
        noteReadBufferPeak();
        if (recvMsgCallback_)
        {
            recvMsgCallback_(shared_from_this(), &readBuffer_);
        }
        if (status_ != ConnStatus::Connected || readPaused_ ||
            tlsProviderPtr_ || encryptionPending_)
        {
            extendLife();
            if (status_ == ConnStatus::Connected &&
                readBuffer_.readableBytes() == 0)
                releaseReadBufferIfOversized();
            return;
        }
    }
    extendLife();
    if (readBuffer_.readableBytes() == 0)
    {
        releaseReadBufferIfOversized();
    }
}
void TcpConnectionImpl::noteReadBufferPeak()
{
    const size_t readable = readBuffer_.readableBytes();
    if (readable > readBufferHighWater_)
        readBufferHighWater_ = readable;
}
void TcpConnectionImpl::releaseReadBufferIfOversized()
{
    // Slow-decay retention: release only when capacity exceeds
    // max(64KiB, 4x the last observed high-water of readable
    // bytes). While retaining, halve the remembered high-water on
    // each drained check so an oversized buffer eventually decays
    // back into the release band instead of being kept forever,
    // and a steadily large stream does not free/regrow each cycle.
    const size_t capacity = readBuffer_.capacityBytes();
    const size_t band = (std::max)(static_cast<size_t>(64 * 1024),
                                   readBufferHighWater_ * 4);
    if (capacity > band)
    {
        readBuffer_.releaseAll();
        readBufferHighWater_ = 0;
    }
    else
    {
        readBuffer_.retrieveAll();
        if (capacity > 64 * 1024)
            readBufferHighWater_ /= 2;
    }
}

void TcpConnectionImpl::extendLife()
{
    if (idleTimeout_ > 0)
    {
        auto now = loop_->now();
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
        drainZeroCopyCompletions();
        while (!writeBufferList_.empty())
        {
            BufferNodePtr nodePtr = writeBufferList_.front();
            if (nodePtr->remainingBytes() == 0)
            {
                if (!nodePtr->isAsync() || !nodePtr->available())
                {
                    auto drained = std::move(writeBufferList_.front());
                    writeBufferList_.pop_front();
                    if (isMemBufferNode(drained) &&
                        zcInFlightCount(drained.get()) == 0)
                        releaseMemBufferNode(std::move(drained));
                }
                else
                {
                    ioChannelPtr_->disableWriting();
                    return;
                }
            }
            else
            {
#ifndef _WIN32
                if (!tlsProviderPtr_)
                {
                    struct iovec iovs[32];
                    size_t iovcnt = 0;
                    for (const auto &candidate : writeBufferList_)
                    {
                        if (iovcnt >= 32)
                            break;
                        if (!isMemBufferNode(candidate))
                            break;
                        if (zcInFlightCount(candidate.get()) != 0)
                            break;
                        if (uringSendInFlight(candidate.get()))
                            break;
                        // One iovec per slab slice, bounded by the
                        // 32-iovec cap. A node holding a
                        // zerocopy-eligible slice stops the gather
                        // here and is sent via sendNodeInLoop()
                        // below, exactly as a large single-span
                        // node did before multi-slice support.
                        // writev() copies synchronously before
                        // returning, so gathered slices need no
                        // in-flight pin; retrieve() below may unlink
                        // consumed slabs immediately.
                        IoSlice candSlices[32];
                        const size_t candCount = candidate->fillSlices(
                            candSlices, 32 - iovcnt);
                        if (candCount == 0)
                            break;
                        if (zeroCopyEnabled_ && !zeroCopyFailed_)
                        {
                            bool hasLargeSlice = false;
                            for (size_t si = 0; si < candCount; ++si)
                            {
                                if (candSlices[si].size >= kZeroCopyMinBytes)
                                {
                                    hasLargeSlice = true;
                                    break;
                                }
                            }
                            if (hasLargeSlice)
                                break;
                        }
                        for (size_t si = 0; si < candCount; ++si)
                        {
                            const IoSlice &slice = candSlices[si];
                            if (slice.data == nullptr || slice.size == 0)
                                continue;
                            iovs[iovcnt].iov_base =
                                const_cast<void *>(slice.data);
                            iovs[iovcnt].iov_len = slice.size;
                            ++iovcnt;
                        }
                    }
                    if (iovcnt >= 2)
                    {
                        ssize_t nWritten = ::writev(socketPtr_->fd(),
                                                    iovs,
                                                    static_cast<int>(iovcnt));
                        if (nWritten > 0)
                        {
                            bytesSent_ += static_cast<size_t>(nWritten);
                            extendLife();
                            size_t remainingWrite =
                                static_cast<size_t>(nWritten);
                            bool partialNode = false;
                            while (remainingWrite > 0 &&
                                   !writeBufferList_.empty())
                            {
                                BufferNodePtr frontNode =
                                    writeBufferList_.front();
                                // Total across all of the node
                                // slices covers the same accounting
                                // the single-span length did.
                                const size_t len =
                                    frontNode->remainingBytes() > 0
                                        ? static_cast<size_t>(
                                              frontNode->remainingBytes())
                                        : 0;
                                if (remainingWrite >= len)
                                {
                                    remainingWrite -= len;
                                    // Account the whole-node drain in
                                    // the cached counter (no retrieve()
                                    // happened on this path before).
                                    retrieveQueued(frontNode.get(), len);
                                    auto drained =
                                        std::move(writeBufferList_.front());
                                    writeBufferList_.pop_front();
                                    if (isMemBufferNode(drained) &&
                                        zcInFlightCount(drained.get()) == 0)
                                        releaseMemBufferNode(
                                            std::move(drained));
                                }
                                else
                                {
                                    retrieveQueued(frontNode.get(),
                                                     remainingWrite);
                                    remainingWrite = 0;
                                    partialNode = true;
                                }
                            }
                            if (partialNode)
                            {
                                if (!ioChannelPtr_->isWriting())
                                    ioChannelPtr_->enableWriting();
                                return;
                            }
                            continue;
                        }
                        if (!ioChannelPtr_->isWriting())
                            ioChannelPtr_->enableWriting();
                        return;
                    }
                }
#endif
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
            else if (writeCompleteCallback_)
            {
                writeCompleteCallback_(shared_from_this());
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
            thisPtr->disarmMultishotRecv();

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
    if (status_ == ConnStatus::Disconnected)
        return;
    disarmTlsHandshakeTimer();
    status_ = ConnStatus::Disconnected;
    zcPending_.clear();
    zcInFlight_.clear();
    uringSendPending_.clear();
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
    bool fatal = err == EPIPE || err == ECONNRESET || err == ECONNABORTED;
#ifndef _WIN32
    fatal = fatal || err == EBADMSG;
#endif
    if (fatal)
    {
        LOG_TRACE << "[" << name << "] - SO_ERROR = " << err << " "
                  << strerror_tl(err);
        handleClose();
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
            if (thisPtr->highWaterMarkLen_ > 0 &&
                thisPtr->queuedMemBytes() <= thisPtr->highWaterMarkLen_)
                return;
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
namespace
{
bool countsTowardQueuedMemBytes(const BufferNode *node)
{
    if (node->isFile())
        return false;
    if (node->isStream() && !node->isAsync())
        return false;
    return true;
}
} // namespace
void TcpConnectionImpl::appendQueued(BufferNode *node,
                                     const char *data,
                                     size_t len)
{
    const long long before =
        countsTowardQueuedMemBytes(node) ? node->remainingBytes() : 0;
    node->append(data, len);
    if (countsTowardQueuedMemBytes(node))
    {
        const long long after = node->remainingBytes();
        if (after > before)
            queuedMemBytesCache_ += static_cast<size_t>(after - before);
    }
}
void TcpConnectionImpl::retrieveQueued(BufferNode *node, size_t len)
{
    const bool counting = countsTowardQueuedMemBytes(node);
    const long long before = counting ? node->remainingBytes() : 0;
    node->retrieve(len);
    if (counting)
    {
        const long long after = node->remainingBytes();
        if (before > after)
        {
            const size_t delta = static_cast<size_t>(before - after);
            queuedMemBytesCache_ =
                delta >= queuedMemBytesCache_
                    ? 0
                    : queuedMemBytesCache_ - delta;
        }
    }
}
size_t TcpConnectionImpl::queuedMemBytes() const
{
    // O(1): node-list bytes come from the maintained cache; the TLS
    // provider's buffered bytes are a single readableBytes() call.
    size_t total = queuedMemBytesCache_;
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
size_t TcpConnectionImpl::zcInFlightCount(BufferNode *node) const
{
    for (const auto &entry : zcInFlight_)
    {
        if (entry.first == node)
            return entry.second;
    }
    return 0;
}
void TcpConnectionImpl::zcInFlightInc(BufferNode *node)
{
    for (auto &entry : zcInFlight_)
    {
        if (entry.first == node)
        {
            ++entry.second;
            return;
        }
    }
    zcInFlight_.push_back(std::make_pair(node, size_t{1}));
}
void TcpConnectionImpl::zcInFlightDec(BufferNode *node)
{
    for (size_t i = 0; i < zcInFlight_.size(); ++i)
    {
        if (zcInFlight_[i].first == node)
        {
            if (--zcInFlight_[i].second == 0)
            {
                zcInFlight_[i] = zcInFlight_.back();
                zcInFlight_.pop_back();
            }
            return;
        }
    }
}
bool TcpConnectionImpl::uringSendInFlight(BufferNode *node) const
{
    for (const auto &pending : uringSendPending_)
    {
        if (pending.node.get() == node)
            return true;
    }
    return false;
}
bool TcpConnectionImpl::checkQueuedWriteHardCap()
{
    const size_t queued = queuedMemBytes();
    // High-water notification stays opt-in (callback installed). The
    // hard cap is NOT opt-in: gating it on highWaterMarkCallback_ left
    // applications that never install the callback (highWaterMarkLen_
    // defaults to 0) with unbounded writeBufferList_ growth against a
    // slow peer. kMaxQueuedMemWriteBytes is the DoS safety net and
    // counts memory nodes only — file nodes stream via sendfile and
    // are not buffered in RAM.
    if (highWaterMarkCallback_ && queued > highWaterMarkLen_)
    {
        highWaterMarkCallback_(shared_from_this(), queued);
    }
    if (queued > kMaxQueuedMemWriteBytes)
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
        appendQueued(pendingTlsWriteBufferList_.back().get(),
                     static_cast<const char *>(buffer),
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
        if (writeBufferList_.empty() || writeBufferList_.back()->isFile() ||
            writeBufferList_.back()->isStream() ||
            zcInFlightCount(writeBufferList_.back().get()) != 0 ||
            uringSendInFlight(writeBufferList_.back().get()))
        {
            writeBufferList_.push_back(acquireMemBufferNode());
        }
        appendQueued(writeBufferList_.back().get(),
                     static_cast<const char *>(buffer) + sendLen,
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
void TcpConnectionImpl::queueSlicesInLoop(const IoSlice *slices,
                                          std::size_t count,
                                          std::size_t skipBytes)
{
    loop_->assertInLoopThread();
    std::size_t skipped = skipBytes;
    for (std::size_t i = 0; i < count; ++i)
    {
        const void *data = slices[i].data;
        std::size_t len = slices[i].size;
        if (data == nullptr || len == 0)
            continue;
        if (skipped >= len)
        {
            skipped -= len;
            continue;
        }
        if (skipped > 0)
        {
            data = static_cast<const char *>(data) + skipped;
            len -= skipped;
            skipped = 0;
        }
        if (encryptionPending_ || tlsHandshakePending_)
        {
            if (pendingTlsWriteBufferList_.empty() ||
                pendingTlsWriteBufferList_.back()->isFile() ||
                pendingTlsWriteBufferList_.back()->isStream())
            {
                pendingTlsWriteBufferList_.push_back(acquireMemBufferNode());
            }
            appendQueued(pendingTlsWriteBufferList_.back().get(),
                         static_cast<const char *>(data),
                         len);
        }
        else
        {
            if (writeBufferList_.empty() ||
                writeBufferList_.back()->isFile() ||
                writeBufferList_.back()->isStream() ||
                writeBufferList_.back()->isAsync() ||
                zcInFlightCount(writeBufferList_.back().get()) != 0 ||
                uringSendInFlight(writeBufferList_.back().get()))
            {
                writeBufferList_.push_back(acquireMemBufferNode());
            }
            appendQueued(writeBufferList_.back().get(),
                         static_cast<const char *>(data),
                         len);
        }
    }
    checkQueuedWriteHardCap();
}

void TcpConnectionImpl::sendvInLoop(const IoSlice *slices, std::size_t count)
{
    loop_->assertInLoopThread();
    if (status_ != ConnStatus::Connected)
    {
        LOG_DEBUG << "Connection is not connected,give up sending";
        return;
    }
    std::size_t total = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        if (slices[i].data != nullptr)
            total += slices[i].size;
    }
    if (total == 0)
        return;
    if (encryptionPending_ || tlsHandshakePending_)
    {
        queueSlicesInLoop(slices, count, 0);
        return;
    }
    if (tlsProviderPtr_)
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            if (slices[i].data == nullptr || slices[i].size == 0)
                continue;
            sendInLoop(static_cast<const char *>(slices[i].data),
                       slices[i].size);
            if (status_ != ConnStatus::Connected)
                return;
        }
        return;
    }
    if (!ioChannelPtr_->isWriting() && writeBufferList_.empty())
    {
#ifndef _WIN32
        struct iovec iovs[32];
        std::size_t iovcnt = 0;
        // Immediate gather via writev(). (A previous placeholder
        // io_uring branch here did nothing; io_uring sends for
        // large slices happen in sendNodeInLoop() when the slices
        // are queued into memory nodes.)
        for (std::size_t i = 0; i < count && iovcnt < 32; ++i)
        {
            const void *data = slices[i].data;
            const std::size_t len = slices[i].size;
            if (data == nullptr || len == 0)
                continue;
            if (zeroCopyEnabled_ && !zeroCopyFailed_ &&
                len >= kZeroCopyMinBytes)
                break;
            iovs[iovcnt].iov_base = const_cast<void *>(data);
            iovs[iovcnt].iov_len = len;
            ++iovcnt;
        }
        if (iovcnt > 0)
        {
            const ssize_t nWritten =
                ::writev(socketPtr_->fd(),
                         iovs,
                         static_cast<int>(iovcnt));
            if (nWritten > 0)
            {
                bytesSent_ += static_cast<std::size_t>(nWritten);
                extendLife();
                if (static_cast<std::size_t>(nWritten) < total)
                {
                    queueSlicesInLoop(
                        slices, count, static_cast<std::size_t>(nWritten));
                    if (!ioChannelPtr_->isWriting())
                        ioChannelPtr_->enableWriting();
                }
                return;
            }
            if (nWritten < 0 && !isEAGAIN())
            {
                LOG_TRACE << "writev error in sendvInLoop";
                return;
            }
        }
#endif
    }
    queueSlicesInLoop(slices, count, 0);
    if (!writeBufferList_.empty() && !ioChannelPtr_->isWriting())
        ioChannelPtr_->enableWriting();
}

void TcpConnectionImpl::sendv(std::vector<IoSlice> &&slices)
{
    sendv(slices.data(), slices.size());
}

void TcpConnectionImpl::sendv(const IoSlice *slices, std::size_t count)
{
    if (slices == nullptr || count == 0)
        return;
    if (loop_->isInLoopThread())
    {
        // Consumed synchronously by sendvInLoop: the slices are
        // written out or copied into send nodes before returning.
        sendvInLoop(slices, count);
        return;
    }
    // Off the loop thread the slices are not valid after this call
    // returns, so their contents are copied exactly once, directly
    // into an owning slab node on this thread. The node is not
    // shared with anyone until it is handed to the loop thread
    // below, so filling it here needs no loop-thread confinement.
    // (Previously the slices were coalesced into a string -- copy
    // one -- and sendvInLoop() then slab-copied that string again
    // when the send queued -- copy two.)
    auto node = acquireMemBufferNode();
    for (std::size_t i = 0; i < count; ++i)
    {
        if (slices[i].data == nullptr || slices[i].size == 0)
            continue;
        node->append(static_cast<const char *>(slices[i].data),
                     slices[i].size);
    }
    if (node->remainingBytes() == 0)
        return;
    loop_->queueInLoop([thisPtr = shared_from_this(),
                        node = std::move(node)]() mutable {
        if (thisPtr->status_ != ConnStatus::Connected)
            return;
        if (thisPtr->encryptionPending_ || thisPtr->tlsHandshakePending_)
        {
            thisPtr->queuedMemBytesCache_ +=
                static_cast<size_t>(node->remainingBytes());
            thisPtr->pendingTlsWriteBufferList_.push_back(std::move(node));
            thisPtr->checkQueuedWriteHardCap();
            return;
        }
        if (thisPtr->writeBufferList_.empty() &&
            !thisPtr->ioChannelPtr_->isWriting())
        {
            auto n = thisPtr->sendNodeInLoop(node);
            if (node->remainingBytes() > 0 && n >= 0)
            {
                thisPtr->queuedMemBytesCache_ +=
                    static_cast<size_t>(node->remainingBytes());
                thisPtr->writeBufferList_.push_back(std::move(node));
                thisPtr->checkQueuedWriteHardCap();
            }
            return;
        }
        thisPtr->queuedMemBytesCache_ +=
            static_cast<size_t>(node->remainingBytes());
        thisPtr->writeBufferList_.push_back(std::move(node));
        thisPtr->checkQueuedWriteHardCap();
        if (!thisPtr->ioChannelPtr_->isWriting())
            thisPtr->ioChannelPtr_->enableWriting();
    });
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
    if (nodePtr->isFile() && tlsProviderPtr_)
    {
        const auto toSend = nodePtr->remainingBytes();
        if (toSend > 0)
        {
            const ssize_t n = tlsProviderPtr_->sendFileData(
                nodePtr->getFd(), static_cast<std::size_t>(toSend));
            if (n > 0)
            {
                retrieveQueued(nodePtr.get(), static_cast<std::size_t>(n));
                bytesSent_ += static_cast<std::size_t>(n);
                extendLife();
                if (n < toSend && !ioChannelPtr_->isWriting())
                    ioChannelPtr_->enableWriting();
                return n;
            }
            if (n == 0)
            {
                if (!ioChannelPtr_->isWriting())
                    ioChannelPtr_->enableWriting();
                return 0;
            }
        }
    }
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
        const auto sendCount = static_cast<size_t>(
            toSend < kMaxSendBytes ? toSend : kMaxSendBytes);
        // Pass the file offset explicitly instead of relying on the
        // implicit file position. The file node caches the offset
        // of the next byte to send and advances it in retrieve()
        // below, so partial-send retries continue exactly where
        // the previous chunk stopped.
        const long long nodeOffset = nodePtr->currentOffset();
        ssize_t bytesSent;
        if (nodeOffset >= 0)
        {
            loff_t explicitOffset = static_cast<loff_t>(nodeOffset);
            bytesSent = sendfile(socketPtr_->fd(),
                                 nodePtr->getFd(),
                                 &explicitOffset,
                                 sendCount);
        }
        else
        {
            bytesSent = sendfile(socketPtr_->fd(),
                                 nodePtr->getFd(),
                                 nullptr,
                                 sendCount);
        }
        if (bytesSent > 0)
        {
            retrieveQueued(nodePtr.get(), static_cast<size_t>(bytesSent));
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
        // On EAGAIN/EINTR (isEAGAIN covers both) the memory path's
        // writeRaw returns 0, and both sendFile() call sites re-queue
        // the node only when n >= 0 with bytes remaining. Returning the
        // raw -1 here silently dropped the file node: the remainder of
        // the file was never sent and EPOLLOUT was armed for nothing
        // (static-file serving to a slow client hit this on the very
        // first sendfile whenever the socket buffer was full).
        // Normalize the transient case to 0 so the node survives for
        // the next write callback; genuine fatal errors still return -1
        // via the branch above.
        return bytesSent > 0 ? bytesSent : 0;
    }
#endif
    LOG_TRACE << "send node in loop";
    ssize_t hasSent = 0;
    while ((nodePtr->remainingBytes() > 0))
    {
        if (hasSent >= kMaxStreamBytesPerLoopTurn)
        {
            if (!ioChannelPtr_->isWriting())
                ioChannelPtr_->enableWriting();
            break;
        }
        // Multi-slice consumption into a stack array (no heap
        // allocation): memory nodes expose one slice per slab;
        // every other node type exposes its single getData() span
        // through the default fillSlices(), so stream, async and
        // file (read path) behavior is unchanged. TLS providers
        // consume per slice through writeInLoop(), whose
        // partial-consumption return retrieve() below already
        // handles, so no TLS API change is needed. Synchronous
        // sends (writeInLoop) copy before returning and do not pin;
        // the asynchronous MSG_ZEROCOPY and io_uring paths pin the
        // slice until completion (below).
        IoSlice slices[128];
        const size_t sliceCount = nodePtr->fillSlices(slices, 128);
        if (sliceCount == 0)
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
        bool stopAfterSlices = false;
        for (size_t sliceIdx = 0; sliceIdx < sliceCount; ++sliceIdx)
        {
            const IoSlice &slice = slices[sliceIdx];
            const char *data = static_cast<const char *>(slice.data);
            const size_t len = slice.size;
            if (data == nullptr || len == 0)
                continue;
            ssize_t nWritten;
            bool sentViaZeroCopy = false;
            if (uringSendInFlight(nodePtr.get()))
            {
                // An io_uring send for this node is still
                // outstanding and the kernel may still be reading
                // its buffer. Neither resubmit the same buffer nor
                // fall back to a synchronous send of it here; the
                // completion callback re-enters writeCallback()
                // once the CQE arrives.
                if (!ioChannelPtr_->isWriting())
                    ioChannelPtr_->enableWriting();
                stopAfterSlices = true;
                break;
            }
            if (!tlsProviderPtr_ && len >= kZeroCopyMinBytes &&
                isMemBufferNode(nodePtr) && !uringSendFailed_)
            {
                if (!uringSendChecked_)
                {
                    uringSendChecked_ = true;
                    uringSendEnabled_ = ioUringSendRequestedByEnvironment();
                }
                auto *poller = loop_->poller();
                const bool useZc = poller != nullptr &&
                                   poller->supportsIoUringSendZc();
                const bool canUring =
                    uringSendEnabled_ && poller != nullptr &&
                    (useZc || poller->supportsIoUringSend());
                if (canUring)
                {
                    auto nodeCopy = nodePtr;
                    std::weak_ptr<TcpConnectionImpl> weakSelf =
                        shared_from_this();
                    const auto submitResult = poller->prepareIoUringSend(
                        socketPtr_->fd(),
                        data,
                        len,
                        useZc,
                        [weakSelf, nodeCopy](std::int64_t res) {
                            auto self = weakSelf.lock();
                            if (self)
                                self->onUringSendComplete(nodeCopy, res);
                        });
                    if (submitResult == Poller::IoUringSendStatus::kSubmitted)
                    {
                        // Kernel reads this slice asynchronously
                        // until the CQE; pin its slab until
                        // onUringSendComplete() unpins it. No
                        // retrieve()/unlink can interleave on this
                        // thread before the pin lands.
                        IoSlice pinned{data, len};
                        nodePtr->pinSlices(&pinned, 1);
                        uringSendPending_.push_back(
                            UringSendPending{nodePtr, len, data, len});
                        if (!ioChannelPtr_->isWriting())
                            ioChannelPtr_->enableWriting();
                        stopAfterSlices = true;
                        break;
                    }
                    if (submitResult ==
                        Poller::IoUringSendStatus::kDuplicatePending)
                    {
                        // The poller already owns this exact buffer
                        // for an outstanding SQE; wait for its
                        // completion instead of sending a copy
                        // synchronously.
                        if (!ioChannelPtr_->isWriting())
                            ioChannelPtr_->enableWriting();
                        stopAfterSlices = true;
                        break;
                    }
                    // kUnsupported / kInvalidArgument / kUnavailable:
                    // nothing was submitted, fall through to the
                    // synchronous paths below.
                }
            }
            // At most one MSG_ZEROCOPY send per connection may be
            // outstanding: while zcPending_ is non-empty the previous
            // completion ERR has not been drained yet, so further
            // chunks and nodes take the plain send path below
            // instead of queueing more zerocopy sends behind it.
            if (zeroCopyEnabled_ && !zeroCopyFailed_ && !tlsProviderPtr_ &&
                zcPending_.empty() && len >= kZeroCopyMinBytes &&
                !nodePtr->isStream() && !nodePtr->isAsync())
            {
                nWritten = sendZeroCopyInLoop(data, len);
                if (nWritten >= 0)
                {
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
            if (nWritten < 0)
            {
                LOG_TRACE << "error(" << errno << ") on send Node in loop";
                return -1;
            }
            if (sentViaZeroCopy)
            {
                // MSG_ZEROCOPY reads asynchronously until the
                // errqueue completion; pin before retrieve() so a
                // just-consumed slab cannot be unlinked early.
                IoSlice pinned{data, len};
                nodePtr->pinSlices(&pinned, 1);
                zcPending_.push_back(ZeroCopyPending{
                    nodePtr, std::chrono::steady_clock::now(), data, len});
                zcInFlightInc(nodePtr.get());
                ensureZeroCopyTimer();
            }
            hasSent += nWritten;
            retrieveQueued(nodePtr.get(), static_cast<size_t>(nWritten));
            if (static_cast<size_t>(nWritten) < len)
            {
                if (sentViaZeroCopy && !ioChannelPtr_->isWriting())
                    ioChannelPtr_->enableWriting();
                stopAfterSlices = true;
                break;
            }
        }
        if (stopAfterSlices)
            break;
        // Slices fully consumed: loop again. Memory nodes now
        // report no remaining bytes and exit; stream/file nodes
        // refill through fillSlices() on the next turn.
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
#if defined(__linux__) && defined(SO_ZEROCOPY)
    static std::atomic<bool> kernelSupportMissing{false};
    if (kernelSupportMissing.load(std::memory_order_relaxed))
        return;
    if (socketPtr_->setZeroCopy(true))
    {
        zeroCopyEnabled_ = true;
    }
    else
    {
        const int err = errno;
        if (err == ENOPROTOOPT || err == EINVAL || err == EOPNOTSUPP)
        {
            if (!kernelSupportMissing.exchange(true,
                                                std::memory_order_relaxed))
            {
                LOG_WARN << "SO_ZEROCOPY unavailable in this "
                            "kernel/container; MSG_ZEROCOPY disabled";
            }
            return;
        }
        LOG_WARN << "SO_ZEROCOPY unavailable on this socket; "
                    "MSG_ZEROCOPY stays disabled for this connection";
    }
#else
    if (socketPtr_->setZeroCopy(true))
    {
        zeroCopyEnabled_ = true;
    }
    else
    {
        LOG_WARN << "SO_ZEROCOPY unavailable on this socket; "
                    "MSG_ZEROCOPY stays disabled for this connection";
    }
#endif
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
    const auto releaseOneInFlight = [this](const ZeroCopyPending &pending) {
        // Kernel is done reading the pinned slice (errqueue
        // completion, or force-complete timeout). Unpin first so
        // consumed prefix slabs can unlink, then drop the
        // node-level in-flight count used by the node pool.
        if (pending.node && pending.data != nullptr && pending.len > 0)
        {
            IoSlice done{pending.data, pending.len};
            pending.node->unpinSlices(&done, 1);
        }
        zcInFlightDec(pending.node.get());
    };
#if defined(__linux__) && defined(MSG_ZEROCOPY)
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
            break;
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
            releaseOneInFlight(zcPending_.front());
            zcPending_.pop_front();
        }
    }
#endif
    const auto now = std::chrono::steady_clock::now();
    while (!zcPending_.empty() &&
           now - zcPending_.front().sentAt >
               std::chrono::milliseconds(250))
    {
        LOG_TRACE << "zerocopy completion timeout; force-completing";
        releaseOneInFlight(zcPending_.front());
        zcPending_.pop_front();
    }
    if (!zcPending_.empty())
        ensureZeroCopyTimer();
}

void TcpConnectionImpl::onUringSendComplete(BufferNodePtr node,
                                             std::int64_t res)
{
    loop_->assertInLoopThread();
    for (std::size_t i = 0; i < uringSendPending_.size(); ++i)
    {
        auto &pending = (*(uringSendPending_.begin() +
                         static_cast<std::ptrdiff_t>(i)));
        if (pending.node.get() == node.get())
        {
            // CQE received: kernel no longer reads the pinned
            // slice on either success or error completion.
            if (pending.data != nullptr && pending.len > 0)
            {
                IoSlice done{pending.data, pending.len};
                pending.node->unpinSlices(&done, 1);
            }
            uringSendPending_.eraseAt(i);
            break;
        }
    }
    if (res > 0)
    {
        const std::size_t confirmed = static_cast<std::size_t>(res);
        const std::size_t remaining =
            node->remainingBytes() > 0
                ? static_cast<std::size_t>(node->remainingBytes())
                : 0;
        const std::size_t take = (std::min)(confirmed, remaining);
        if (take > 0)
        {
            retrieveQueued(node.get(), take);
            bytesSent_ += take;
            extendLife();
        }
    }
    else if (res < 0)
    {
        const auto err = static_cast<int>(-res);
        if (err != EAGAIN && err != EINTR && err != EWOULDBLOCK)
        {
            if (!uringSendFailed_)
            {
                uringSendFailed_ = true;
                LOG_WARN << "io_uring send failed (" << std::strerror(err)
                         << "); falling back to synchronous sends";
            }
        }
    }
    std::weak_ptr<TcpConnectionImpl> weakSelf = shared_from_this();
    loop_->queueInLoop([weakSelf]() {
        auto self = weakSelf.lock();
        if (!self || self->status_ != ConnStatus::Connected)
            return;
        if (!self->ioChannelPtr_->isWriting() &&
            !self->writeBufferList_.empty())
            self->ioChannelPtr_->enableWriting();
        else if (self->ioChannelPtr_->isWriting())
            self->writeCallback();
    });
}

#if !(defined(USE_OPENSSL) || defined(USE_BOTAN))
SSLContextPtr ultrantor::newSSLContext(const TLSPolicy &policy, bool isServer)
{
    (void)policy;
    (void)isServer;
    throw std::runtime_error("SSL is not supported");
}

std::shared_ptr<TLSProvider> ultrantor::newTLSProvider(TcpConnection *conn,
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
    startEncryption(std::move(policy),
                    isServer,
                    nullptr,
                    std::move(upgradeCallback));
}

void TcpConnectionImpl::startEncryption(
    TLSPolicyPtr policy,
    bool isServer,
    SSLContextPtr context,
    std::function<void(const TcpConnectionPtr &)> upgradeCallback)
{
    if (!loop_->isInLoopThread())
    {
        loop_->queueInLoop(
            [thisPtr = shared_from_this(),
             policy = std::move(policy),
             isServer,
             context = std::move(context),
             upgradeCallback = std::move(upgradeCallback)]() mutable {
                thisPtr->startEncryption(std::move(policy),
                                         isServer,
                                         std::move(context),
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
    pendingTlsContext_ = std::move(context);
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

    disarmMultishotRecv();
    auto policy = std::move(pendingTlsPolicy_);
    auto suppliedContext = std::move(pendingTlsContext_);
    auto upgradeCallback = std::move(pendingUpgradeCallback_);
    const bool isServer = pendingTlsIsServer_;
    encryptionPending_ = false;
    tlsHandshakePending_ = true;

    // A caller-supplied context (SPEC-B) is used as-is; providers
    // dereference it unconditionally. Without one, create a new
    // context from the policy exactly as before.
    auto sslContextPtr = suppliedContext
                             ? std::move(suppliedContext)
                             : newSSLContext(*policy, isServer);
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
    writeBufferList_.appendAll(pendingTlsWriteBufferList_);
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
    AsyncStreamImpl(std::function<bool(const char *, size_t)> callback,
                    std::function<std::size_t()> pendingCallback)
        : callback_(std::move(callback)),
          pendingCallback_(std::move(pendingCallback))
    {
    }
    AsyncStreamImpl() = delete;
    bool send(const char *data, size_t len) override
    {
        // Guard against use after close(): close() nulls the
        // callback below, and invoking an empty std::function
        // would throw std::bad_function_call into the caller.
        if (!callback_)
            return false;
        return callback_(data, len);
    }
    std::size_t pendingBytes() const override
    {
        return pendingCallback_ ? pendingCallback_() : 0;
    }
    void close() override
    {
        if (!callback_)
            return;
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
    std::function<std::size_t()> pendingCallback_;
};
AsyncStreamPtr TcpConnectionImpl::sendAsyncStream(bool disableKickoff)
{
    auto asyncStreamNode = BufferNode::newAsyncStreamBufferNode();
    std::weak_ptr<TcpConnectionImpl> weakPtr = shared_from_this();
    std::weak_ptr<TcpConnectionImpl> pendingWeakPtr = weakPtr;
    auto pendingCallback =
        [pendingWeakPtr]() -> std::size_t {
        auto self = pendingWeakPtr.lock();
        return self ? self->sendPendingBytes() : 0;
    };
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
        },
        std::move(pendingCallback));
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
                    appendQueued(node.get(), data + nWritten, len - nWritten);
                    checkQueuedWriteHardCap();
                }
            }
            else
            {
                appendQueued(node.get(), data, len);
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
