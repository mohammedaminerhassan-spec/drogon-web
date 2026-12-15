#pragma once
#include <ultrantor/exports.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/net/callbacks.h>
#include <ultrantor/net/Certificate.h>
#include <ultrantor/net/TLSPolicy.h>
#include <ultrantor/net/AsyncStream.h>
#include <cstddef>
#include <memory>
#include <functional>
#include <string>
#include <vector>

namespace ultrantor
{
class TimingWheel;
struct IoSlice
{
    const void *data{nullptr};
    std::size_t size{0};
};

struct SSLContext;
using SSLContextPtr = std::shared_ptr<SSLContext>;
constexpr std::size_t kStreamPending = static_cast<std::size_t>(-1);
class ULTRANTOR_EXPORT TcpConnection
{
  public:
    friend class TcpServer;
    friend class TcpConnectionImpl;
    friend class TcpClient;

    TcpConnection() = default;
    virtual ~TcpConnection()
    {
    }
    virtual void send(const char *msg, size_t len) = 0;
    virtual void send(const void *msg, size_t len) = 0;
    virtual void send(const std::string &msg) = 0;
    virtual void send(std::string &&msg) = 0;
    virtual void send(const MsgBuffer &buffer) = 0;
    virtual void send(MsgBuffer &&buffer) = 0;
    virtual void send(const std::shared_ptr<std::string> &msgPtr) = 0;
    virtual void send(const std::shared_ptr<MsgBuffer> &msgPtr) = 0;
    virtual void sendv(std::vector<IoSlice> &&slices);
    // The slices and the memory they point to are valid only for the
    // duration of this call and are consumed synchronously (on the
    // loop thread they are written or copied into send nodes before
    // returning; off the loop thread their contents are copied
    // before returning). Callers may therefore reuse the slice
    // storage and the backing buffers immediately after the call.
    virtual void sendv(const IoSlice *slices, std::size_t count);
    virtual std::size_t sendPendingBytes() const noexcept;
    void setSendHighWaterMark(std::size_t bytes)
    {
        sendHighWaterMarkBytes_ = bytes;
    }
    std::size_t sendHighWaterMark() const noexcept
    {
        return sendHighWaterMarkBytes_;
    }
    bool sendWatermarkExceeded() const
    {
        return sendHighWaterMarkBytes_ > 0 &&
               sendPendingBytes() > sendHighWaterMarkBytes_;
    }
    virtual void sendFile(const char *fileName,
                          long long offset = 0,
                          long long length = 0) = 0;
    virtual void sendFile(const wchar_t *fileName,
                          long long offset = 0,
                          long long length = 0) = 0;
    virtual void sendStream(std::function<std::size_t(char *, std::size_t)>
                                callback) = 0;
    virtual AsyncStreamPtr sendAsyncStream(bool disableKickoff = false) = 0;
    virtual const InetAddress &localAddr() const = 0;
    virtual const InetAddress &peerAddr() const = 0;
    virtual bool connected() const = 0;
    virtual bool disconnected() const = 0;
    virtual void setHighWaterMarkCallback(const HighWaterMarkCallback &cb,
                                          size_t markLen) = 0;
    virtual void pauseReading()
    {
    }
    virtual void resumeReading()
    {
    }
    virtual size_t readBufferCapacity() const
    {
        return 0;
    }
    virtual size_t tlsBufferCapacity() const
    {
        return 0;
    }
    virtual size_t outputBufferBytesQueued() const
    {
        return 0;
    }
    virtual void setTcpNoDelay(bool on) = 0;
    virtual int socketFd() const
    {
        return -1;
    }
    virtual void shutdown() = 0;
    virtual void forceClose() = 0;
    virtual EventLoop *getLoop() = 0;
    void setContext(const std::shared_ptr<void> &context)
    {
        contextPtr_ = context;
    }
    void setContext(std::shared_ptr<void> &&context)
    {
        contextPtr_ = std::move(context);
    }
    virtual std::string applicationProtocol() const = 0;
    template <typename T>
    std::shared_ptr<T> getContext() const
    {
        return std::static_pointer_cast<T>(contextPtr_);
    }
    bool hasContext() const
    {
        return (bool)contextPtr_;
    }
    void clearContext()
    {
        contextPtr_.reset();
    }
    virtual void keepAlive() = 0;
    virtual bool isKeepAlive() = 0;
    virtual size_t bytesSent() const = 0;
    virtual size_t bytesReceived() const = 0;
    virtual bool isSSLConnection() const = 0;
    virtual MsgBuffer *getRecvBuffer() = 0;
    virtual CertificatePtr peerCertificate() const = 0;
    virtual CertificatePtr localCertificate() const = 0;
    virtual std::string sniName() const = 0;
    virtual void startEncryption(TLSPolicyPtr policy,
                                 bool isServer,
                                 std::function<void(const TcpConnectionPtr &)>
                                     upgradeCallback = nullptr) = 0;
    // Extended form allowing the caller to supply an existing SSL
    // context (for example a cached, fingerprinted one) instead of
    // having a new one created from the policy. A nullptr context
    // selects the default create-new behavior, identical to the
    // three-argument form above. A non-null context must be a valid
    // context created for the same client/server role.
    virtual void startEncryption(
        TLSPolicyPtr policy,
        bool isServer,
        SSLContextPtr context,
        std::function<void(const TcpConnectionPtr &)> upgradeCallback);
    [[deprecated("Use startEncryption(TLSPolicyPtr) instead")]] void
    startClientEncryption(
        std::function<void(const TcpConnectionPtr &)> &&callback,
        bool validateCert = true,
        const std::string &hostname = "",
        const std::vector<std::pair<std::string, std::string>> &sslConfCmds =
            {})
    {
        auto policy = TLSPolicy::defaultClientPolicy();
        policy->setValidate(validateCert)
            .setHostname(hostname)
            .setConfCmds(sslConfCmds);
        startEncryption(std::move(policy), false, std::move(callback));
    }
    void setValidationPolicy(TLSPolicy &&policy)
    {
        tlsPolicyPtr_ = std::make_shared<TLSPolicy>(std::move(policy));
    }
    void setValidationPolicy(TLSPolicyPtr policy)
    {
        tlsPolicyPtr_ = std::move(policy);
    }
    void resetValidationPolicy()
    {
        tlsPolicyPtr_.reset();
    }
    bool hasValidationPolicy() const
    {
        return tlsPolicyPtr_ != nullptr;
    }
    const TLSPolicy &tlsPolicy() const
    {
        if (tlsPolicyPtr_)
            return *tlsPolicyPtr_;
        static const TLSPolicy kDefaultPolicy{};
        return kDefaultPolicy;
    }
    TLSPolicyPtr tlsPolicyPtr() const
    {
        return tlsPolicyPtr_;
    }

    void setRecvMsgCallback(const RecvMessageCallback &cb)
    {
        recvMsgCallback_ = cb;
    }
    void setRecvMsgCallback(RecvMessageCallback &&cb)
    {
        recvMsgCallback_ = std::move(cb);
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
    void setCloseCallback(const CloseCallback &cb)
    {
        closeCallback_ = cb;
    }
    void setCloseCallback(CloseCallback &&cb)
    {
        closeCallback_ = std::move(cb);
    }
    CloseCallback getCloseCallback() const
    {
        return closeCallback_;
    }
    void setSSLErrorCallback(const SSLErrorCallback &cb)
    {
        sslErrorCallback_ = cb;
    }
    void setSSLErrorCallback(SSLErrorCallback &&cb)
    {
        sslErrorCallback_ = std::move(cb);
    }
    virtual void connectEstablished() = 0;
    virtual void connectDestroyed() = 0;
    virtual void enableKickingOff(
        size_t timeout,
        const std::shared_ptr<TimingWheel> &timingWheel) = 0;

    virtual void forwardToTLSBuffer(MsgBuffer *buffer) = 0;

  protected:
    RecvMessageCallback recvMsgCallback_;
    ConnectionCallback connectionCallback_;
    CloseCallback closeCallback_;
    WriteCompleteCallback writeCompleteCallback_;
    HighWaterMarkCallback highWaterMarkCallback_;
    SSLErrorCallback sslErrorCallback_;
    TLSPolicyPtr tlsPolicyPtr_{nullptr};
    std::size_t sendHighWaterMarkBytes_{0};

  private:
    std::shared_ptr<void> contextPtr_;
};
ULTRANTOR_EXPORT SSLContextPtr newSSLContext(const TLSPolicy &policy,
                                           bool server);

}
