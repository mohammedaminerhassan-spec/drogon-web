#pragma once

#include <trantor/net/TcpConnection.h>
#include <trantor/utils/TimingWheel.h>
#include <trantor/net/inner/TLSProvider.h>
#include <trantor/net/inner/BufferNode.h>
#include <chrono>
#include <list>
#include <mutex>
#include <unordered_map>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <thread>
#include <array>

namespace trantor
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
                      size_t readBufferInitCap = 512);
    ~TcpConnectionImpl() override;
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

    // Opt-in Linux MSG_ZEROCOPY for large memory-node sends (see
    // sendZeroCopyInLoop). Off by default; enabling requires the
    // SO_ZEROCOPY socket option to succeed.
    void setZeroCopyEnabled(bool enabled);
    bool isZeroCopyEnabled() const
    {
        return zeroCopyEnabled_;
    }

  private:
    std::weak_ptr<KickoffEntry> kickoffEntry_;
    std::weak_ptr<TimingWheel> timingWheelWeakPtr_;
    size_t idleTimeout_{0};
    size_t idleTimeoutBackup_{0};
    Date lastTimingWheelUpdateTime_;
    void extendLife();
    void sendFile(BufferNodePtr &&fileNode);
    bool streamRetryPending_{false};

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
    std::list<BufferNodePtr> writeBufferList_;
    // MSG_ZEROCOPY bookkeeping (loop thread only). Nodes whose
    // buffers were handed to the kernel with MSG_ZEROCOPY stay
    // alive here until the error-queue completion arrives (or a
    // timeout force-completes them); while listed in zcInFlight_
    // they are never returned to the reusable node pool, so their
    // storage cannot be mutated under the in-flight kernel reads.
    struct ZeroCopyPending
    {
        BufferNodePtr node;
        std::chrono::steady_clock::time_point sentAt;
    };
    static constexpr size_t kZeroCopyMinBytes = 64 * 1024;
    bool zeroCopyEnabled_{false};
    bool zeroCopyFailed_{false};
    bool zeroCopyTimerArmed_{false};
    std::list<ZeroCopyPending> zcPending_;
    // Node pointer -> number of its sendmsg chunks still awaiting
    // a zerocopy completion. A single node can hold several
    // pending entries (one per chunk), so a plain set would drop
    // the pool gate on the first completion while later chunks
    // are still pinned by the kernel.
    std::unordered_map<BufferNode *, size_t> zcInFlight_;
    void readCallback();
    void writeCallback();
    void startPendingEncryption();
    void finishEncryptionHandshake();
    void armTlsHandshakeTimer();
    void disarmTlsHandshakeTimer();
    InetAddress localAddr_, peerAddr_;
    ConnStatus status_{ConnStatus::Connecting};
    void handleClose();
    void handleError();
    void sendAsyncDataInLoop(const BufferNodePtr &node,
                             const char *data,
                             size_t len);
    ssize_t sendNodeInLoop(const BufferNodePtr &node);
    // Returns bytes sent via MSG_ZEROCOPY, -1 on hard error, or -2
    // when zerocopy is unavailable for this send (caller falls back
    // to writeInLoop with the same data, nothing sent yet).
    ssize_t sendZeroCopyInLoop(const char *data, size_t length);
    void drainZeroCopyCompletions();
    void ensureZeroCopyTimer();
    size_t queuedMemBytes() const;
    bool checkQueuedWriteHardCap();
    void deferForceClose();
    bool forceCloseDeferred_{false};
#ifndef _WIN32
    void sendInLoop(const void *buffer, size_t length);
    ssize_t writeRaw(const void *buffer, size_t length);
    ssize_t writeInLoop(const void *buffer, size_t length);
#else
    void sendInLoop(const char *buffer, size_t length);
    ssize_t writeRaw(const char *buffer, size_t length);
    ssize_t writeInLoop(const char *buffer, size_t length);
#endif
    size_t highWaterMarkLen_{0};
    bool readPaused_{false};
    static constexpr size_t kMaxQueuedMemWriteBytes = 16 * 1024 * 1024;

    // Byte counters on their own cache lines: written on the loop
    // thread for every read/write, read from monitoring threads via
    // bytesSent()/bytesReceived() — separate lines avoid false
    // sharing with each other and with adjacent hot state.
    alignas(64) size_t bytesSent_{0};
    alignas(64) size_t bytesReceived_{0};
    std::shared_ptr<TLSProvider> tlsProviderPtr_;
    std::function<void(const TcpConnectionPtr &)> upgradeCallback_;
    std::list<BufferNodePtr> pendingTlsWriteBufferList_;
    TLSPolicyPtr pendingTlsPolicy_;
    std::function<void(const TcpConnectionPtr &)> pendingUpgradeCallback_;
    bool pendingTlsIsServer_{false};
    bool encryptionPending_{false};
    bool tlsHandshakePending_{false};
    size_t tlsHandshakeTimeout_{0};
    uint64_t tlsHandshakeGeneration_{0};
    bool tlsHandshakeTimerArmed_{false};
    TimerId tlsHandshakeTimer_{0};

    bool closeOnEmpty_{false};

    static void onSslError(TcpConnection *self, SSLError err);
    static void onHandshakeFinished(TcpConnection *self);
    static void onSslMessage(TcpConnection *self, MsgBuffer *buffer);
    static ssize_t onSslWrite(TcpConnection *self,
                              const void *data,
                              size_t len);
    static void onSslCloseAlert(TcpConnection *self);
};

using TcpConnectionImplPtr = std::shared_ptr<TcpConnectionImpl>;

}
