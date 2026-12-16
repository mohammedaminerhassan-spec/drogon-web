#pragma once

#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/utils/TimingWheel.h>
#include <ultrantor/net/inner/TLSProvider.h>
#include <ultrantor/net/inner/BufferNode.h>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>
#include <utility>
#include <cassert>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <thread>
#include <array>

namespace ultrantor
{
class Channel;
class Socket;
class TcpServer;
class TcpConnectionImpl : public TcpConnection,
                          public NonCopyable,
                          public std::enable_shared_from_this<TcpConnectionImpl>
{
    friend class TcpServer;
    friend class TcpClient;

  private:
    template <typename T>
    class NodeQueue
    {
      public:
        using iterator = typename std::vector<T>::iterator;
        using const_iterator = typename std::vector<T>::const_iterator;
        bool empty() const
        {
            return head_ >= storage_.size();
        }
        size_t size() const
        {
            return storage_.size() - head_;
        }
        T &front()
        {
            assert(!empty());
            return storage_[head_];
        }
        const T &front() const
        {
            assert(!empty());
            return storage_[head_];
        }
        T &back()
        {
            assert(!empty());
            return storage_.back();
        }
        const T &back() const
        {
            assert(!empty());
            return storage_.back();
        }
        void push_back(T &&value)
        {
            preparePush();
            storage_.push_back(std::move(value));
        }
        void push_back(const T &value)
        {
            preparePush();
            storage_.push_back(value);
        }
        void pop_front()
        {
            assert(!empty());
            storage_[head_] = T{};
            ++head_;
            if (head_ == storage_.size())
                releaseIfOversized();
        }
        void clear()
        {
            releaseIfOversized();
        }
        bool eraseAt(size_t index)
        {
            if (index >= size())
                return false;
            const size_t pos = head_ + index;
            for (size_t i = pos; i + 1 < storage_.size(); ++i)
                storage_[i] = std::move(storage_[i + 1]);
            storage_.pop_back();
            if (empty())
                releaseIfOversized();
            return true;
        }
        iterator begin()
        {
            return storage_.begin() + static_cast<std::ptrdiff_t>(head_);
        }
        const_iterator begin() const
        {
            return storage_.begin() + static_cast<std::ptrdiff_t>(head_);
        }
        iterator end()
        {
            return storage_.end();
        }
        const_iterator end() const
        {
            return storage_.end();
        }
        void appendAll(NodeQueue &other)
        {
            if (this == &other)
                return;
            for (auto &item : other)
                push_back(std::move(item));
            other.clear();
        }

      private:
        void preparePush()
        {
            if (head_ > 0 && storage_.size() == storage_.capacity())
            {
                const size_t count = storage_.size() - head_;
                for (size_t i = 0; i < count; ++i)
                    storage_[i] = std::move(storage_[head_ + i]);
                storage_.resize(count);
                head_ = 0;
            }
            if (storage_.capacity() == 0)
                storage_.reserve(8);
        }
        // Retain drained storage up to a small slot count so a
        // burst/quiet cycle does not free and regrow the vector;
        // only oversized capacities are returned to the allocator.
        void releaseIfOversized()
        {
            if (storage_.capacity() > kRetainSlots)
            {
                std::vector<T>().swap(storage_);
            }
            else
            {
                storage_.clear();
            }
            head_ = 0;
        }
        static constexpr size_t kRetainSlots = 64;
        std::vector<T> storage_;
        size_t head_{0};
    };

  public:
    class KickoffEntry
    {
      public:
        explicit KickoffEntry(const std::weak_ptr<TcpConnection> &conn)
            : conn_(conn)
        {
        }
        void reset()
        {
            conn_.reset();
        }
        ~KickoffEntry()
        {
            auto conn = conn_.lock();
            if (conn)
            {
                conn->forceClose();
            }
        }

      private:
        std::weak_ptr<TcpConnection> conn_;
    };

    TcpConnectionImpl(EventLoop *loop,
                      int socketfd,
                      const InetAddress &localAddr,
                      const InetAddress &peerAddr,
                      TLSPolicyPtr policy = nullptr,
                      SSLContextPtr ctx = nullptr,
                      size_t readBufferInitCap = 8192);
    ~TcpConnectionImpl() override;
    void sendv(std::vector<IoSlice> &&slices) override;
    void sendv(const IoSlice *slices, std::size_t count) override;
    std::size_t sendPendingBytes() const noexcept override
    {
        return queuedMemBytes();
    }
    void send(const char *msg, size_t len) override;
    void send(const void *msg, size_t len) override;
    void send(const std::string &msg) override;
    void send(std::string &&msg) override;
    void send(const MsgBuffer &buffer) override;
    void send(MsgBuffer &&buffer) override;
    void send(const std::shared_ptr<std::string> &msgPtr) override;
    void send(const std::shared_ptr<MsgBuffer> &msgPtr) override;
    void sendFile(const char *fileName,
                  long long offset,
                  long long length) override;
    void sendFile(const wchar_t *fileName,
                  long long offset,
                  long long length) override;
    void sendStream(
        std::function<std::size_t(char *, std::size_t)> callback) override;

    const InetAddress &localAddr() const override
    {
        return localAddr_;
    }
    const InetAddress &peerAddr() const override
    {
        return peerAddr_;
    }

    bool connected() const override
    {
        return status_ == ConnStatus::Connected;
    }
    bool disconnected() const override
    {
        return status_ == ConnStatus::Disconnected;
    }
    void setHighWaterMarkCallback(const HighWaterMarkCallback &cb,
                                  size_t markLen) override
    {
        highWaterMarkCallback_ = cb;
        highWaterMarkLen_ = markLen;
    }

    void keepAlive() override
    {
        idleTimeout_ = 0;
        auto entry = kickoffEntry_.lock();
        if (entry)
        {
            entry->reset();
        }
    }
    bool isKeepAlive() override
    {
        return idleTimeout_ == 0;
    }
    void pauseReading() override;
    void resumeReading() override;
    void setTcpNoDelay(bool on) override;
    int socketFd() const override;
    void shutdown() override;
    void forceClose() override;
    EventLoop *getLoop() override
    {
        return loop_;
    }

    size_t bytesSent() const override
    {
        return bytesSent_;
    }
    size_t bytesReceived() const override
    {
        return bytesReceived_;
    }
    size_t readBufferCapacity() const override
    {
        return readBuffer_.readableBytes() + readBuffer_.writableBytes();
    }
    size_t tlsBufferCapacity() const override;
    size_t outputBufferBytesQueued() const override
    {
        return queuedMemBytes();
    }

    bool isSSLConnection() const override
    {
        return tlsProviderPtr_ != nullptr;
    }
    void connectEstablished() override;
    void connectDestroyed() override;

    MsgBuffer *getRecvBuffer() override
    {
        if (tlsProviderPtr_)
            return &tlsProviderPtr_->getRecvBuffer();
        return &readBuffer_;
    }

    std::string applicationProtocol() const override
    {
        if (tlsProviderPtr_)
            return tlsProviderPtr_->applicationProtocol();
        return "";
    }

    CertificatePtr peerCertificate() const override
    {
        if (tlsProviderPtr_)
            return tlsProviderPtr_->peerCertificate();
        return nullptr;
    }

    CertificatePtr localCertificate() const override
    {
        if (tlsProviderPtr_)
            return tlsProviderPtr_->localCertificate();
        return nullptr;
    }

    std::string sniName() const override
    {
        if (tlsProviderPtr_)
            return tlsProviderPtr_->sniName();
        return "";
    }

    void startEncryption(
        TLSPolicyPtr policy,
        bool isServer,
        std::function<void(const TcpConnectionPtr &)> upgradeCallback) override;
    void startEncryption(
        TLSPolicyPtr policy,
        bool isServer,
        SSLContextPtr context,
        std::function<void(const TcpConnectionPtr &)> upgradeCallback) override;
    AsyncStreamPtr sendAsyncStream(bool disableKickoff) override;

    void enableKickingOff(
        size_t timeout,
        const std::shared_ptr<TimingWheel> &timingWheel) override
    {
        assert(timingWheel);
        assert(timingWheel->getLoop() == loop_);
        assert(timeout > 0);
        auto entry = std::make_shared<KickoffEntry>(shared_from_this());
        kickoffEntry_ = entry;
        timingWheelWeakPtr_ = timingWheel;
        idleTimeout_ = timeout;
        timingWheel->insertEntry(timeout, entry);
    }

    void forwardToTLSBuffer(MsgBuffer *buffer) override
    {
        if (tlsProviderPtr_)
            tlsProviderPtr_->recvData(buffer);
    }
    void setTlsHandshakeTimeout(size_t timeoutSeconds)
    {
        tlsHandshakeTimeout_ = timeoutSeconds;
    }
    void setZeroCopyEnabled(bool enabled);
    bool isZeroCopyEnabled() const
    {
        return zeroCopyEnabled_;
    }

  private:
    void extendLife();
    void releaseReadBufferIfOversized();
    // Peak readableBytes() observed between release checks; drives
    // slow-decay read-buffer retention (see .cc).
    void noteReadBufferPeak();
    size_t readBufferHighWater_{0};
    // Cached sum of remainingBytes() over counting nodes in both
    // write lists, maintained by appendQueued()/retrieveQueued().
    // The TLS provider buffered bytes are added at query time (O(1)).
    size_t queuedMemBytesCache_{0};
    void appendQueued(BufferNode *node, const char *data, size_t len);
    void retrieveQueued(BufferNode *node, size_t len);
    void sendFile(BufferNodePtr &&fileNode);
    size_t zcInFlightCount(BufferNode *node) const;
    void zcInFlightInc(BufferNode *node);
    void zcInFlightDec(BufferNode *node);
    bool uringSendInFlight(BufferNode *node) const;

  protected:
    enum class ConnStatus
    {
        Disconnected,
        Connecting,
        Connected,
        Disconnecting
    };
    EventLoop *loop_;
    std::unique_ptr<Channel> ioChannelPtr_;
    std::unique_ptr<Socket> socketPtr_;
    MsgBuffer readBuffer_;
    NodeQueue<BufferNodePtr> writeBufferList_;
    ConnStatus status_{ConnStatus::Connecting};
    size_t bytesSent_{0};
    size_t bytesReceived_{0};
    size_t highWaterMarkLen_{0};
    bool readPaused_{false};
    bool closeOnEmpty_{false};
    bool streamRetryPending_{false};
    bool forceCloseDeferred_{false};
    bool zeroCopyEnabled_{false};
    bool zeroCopyFailed_{false};
    bool zeroCopyTimerArmed_{false};
    struct ZeroCopyPending
    {
        BufferNodePtr node;
        std::chrono::steady_clock::time_point sentAt;
        // Slice handed to MSG_ZEROCOPY; pinned on the node until the
        // errqueue completion (or force-complete timeout) releases it.
        const char *data{nullptr};
        std::size_t len{0};
    };
    static constexpr size_t kZeroCopyMinBytes = 64 * 1024;
    NodeQueue<ZeroCopyPending> zcPending_;
    std::vector<std::pair<BufferNode *, size_t>> zcInFlight_;
    InetAddress localAddr_, peerAddr_;
    std::shared_ptr<TLSProvider> tlsProviderPtr_;
    std::function<void(const TcpConnectionPtr &)> upgradeCallback_;
    NodeQueue<BufferNodePtr> pendingTlsWriteBufferList_;
    TLSPolicyPtr pendingTlsPolicy_;
    SSLContextPtr pendingTlsContext_;
    std::function<void(const TcpConnectionPtr &)> pendingUpgradeCallback_;
    size_t tlsHandshakeTimeout_{0};
    uint64_t tlsHandshakeGeneration_{0};
    TimerId tlsHandshakeTimer_{0};
    bool pendingTlsIsServer_{false};
    bool encryptionPending_{false};
    bool tlsHandshakePending_{false};
    bool tlsHandshakeTimerArmed_{false};
    static constexpr size_t kMaxQueuedMemWriteBytes = 16 * 1024 * 1024;
    void sendvInLoop(const IoSlice *slices, std::size_t count);
    void queueSlicesInLoop(const IoSlice *slices,
                           std::size_t count,
                           std::size_t skipBytes);
    bool drainMultishotStaged();
    void disarmMultishotRecv();
    struct UringSendPending
    {
        BufferNodePtr node;
        std::size_t submittedLen{0};
        // Slice handed to io_uring SEND/SEND_ZC; pinned on the node
        // until its CQE completion releases it.
        const char *data{nullptr};
        std::size_t len{0};
    };
    NodeQueue<UringSendPending> uringSendPending_;
    bool uringSendEnabled_{false};
    bool uringSendChecked_{false};
    bool uringSendFailed_{false};
    void onUringSendComplete(BufferNodePtr node, std::int64_t res);
    void readCallback();
    void writeCallback();
    void startPendingEncryption();
    void finishEncryptionHandshake();
    void armTlsHandshakeTimer();
    void disarmTlsHandshakeTimer();
    void handleClose();
    void handleError();
    void sendAsyncDataInLoop(const BufferNodePtr &node,
                             const char *data,
                             size_t len);
    ssize_t sendNodeInLoop(const BufferNodePtr &node);
    ssize_t sendZeroCopyInLoop(const char *data, size_t length);
    void drainZeroCopyCompletions();
    void ensureZeroCopyTimer();
    size_t queuedMemBytes() const;
    bool checkQueuedWriteHardCap();
    void deferForceClose();
#ifndef _WIN32
    void sendInLoop(const void *buffer, size_t length);
    ssize_t writeRaw(const void *buffer, size_t length);
    ssize_t writeInLoop(const void *buffer, size_t length);
#else
    void sendInLoop(const char *buffer, size_t length);
    ssize_t writeRaw(const char *buffer, size_t length);
    ssize_t writeInLoop(const char *buffer, size_t length);
#endif

    static void onSslError(TcpConnection *self, SSLError err);
    static void onHandshakeFinished(TcpConnection *self);
    static void onSslMessage(TcpConnection *self, MsgBuffer *buffer);
    static ssize_t onSslWrite(TcpConnection *self,
                              const void *data,
                              size_t len);
    static void onSslCloseAlert(TcpConnection *self);

  private:
    std::weak_ptr<KickoffEntry> kickoffEntry_;
    std::weak_ptr<TimingWheel> timingWheelWeakPtr_;
    size_t idleTimeout_{0};
    size_t idleTimeoutBackup_{0};
    Date lastTimingWheelUpdateTime_;
};

using TcpConnectionImplPtr = std::shared_ptr<TcpConnectionImpl>;

}
