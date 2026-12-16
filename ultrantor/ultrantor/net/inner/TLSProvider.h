#pragma once

#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/net/callbacks.h>
#include <ultrantor/net/TcpConnection.h>

#include <cerrno>
#include <cstddef>
#include <memory>

namespace ultrantor
{
struct TLSProvider : public std::enable_shared_from_this<TLSProvider>
{
    TLSProvider(TcpConnection* conn, TLSPolicyPtr policy, SSLContextPtr ctx)
        : conn_(conn),
          policyPtr_(std::move(policy)),
          contextPtr_(std::move(ctx)),
          loop_(conn_->getLoop())
    {
    }
    virtual ~TLSProvider() = default;
    using WriteCallback = ssize_t (*)(TcpConnection*,
                                      const void* data,
                                      size_t len);
    using ErrorCallback = void (*)(TcpConnection*, SSLError err);
    using HandshakeCallback = void (*)(TcpConnection*);
    using MessageCallback = void (*)(TcpConnection*, MsgBuffer* buffer);
    using CloseCallback = void (*)(TcpConnection*);
    virtual void recvData(MsgBuffer* buffer) = 0;
    virtual ssize_t sendData(const char* ptr, size_t size) = 0;
    virtual void close() = 0;
    virtual bool pullsFromSocket() const
    {
        return false;
    }
    virtual ssize_t sendFileData(int fd, std::size_t size, long long offset)
    {
        (void)fd;
        (void)size;
        (void)offset;
        errno = ENOSYS;
        return -1;
    }

    virtual void startEncryption() = 0;

    virtual bool sendBufferedData()
    {
        if (writeBuffer_.readableBytes() == 0)
            return true;

        auto n = writeCallback_(conn_,
                                writeBuffer_.peek(),
                                writeBuffer_.readableBytes());
        if (n == -1)
        {
            LOG_ERROR << "Failed to send buffered TLS data. Error: "
                      << strerror(errno);
            conn_->forceClose();
            return false;
        }
        else if ((size_t)n != writeBuffer_.readableBytes())
        {
            writeBuffer_.retrieve(n);
            return false;
        }

        writeBuffer_.retrieveAll();
        return true;
    }

    MsgBuffer& getBufferedData()
    {
        return writeBuffer_;
    }

    void appendToWriteBuffer(const char* ptr, size_t size)
    {
        writeBuffer_.ensureWritableBytes(size);
        writeBuffer_.append(ptr, size);
    }
    void setWriteCallback(WriteCallback cb)
    {
        writeCallback_ = cb;
    }

    void setErrorCallback(ErrorCallback cb)
    {
        errorCallback_ = cb;
    }

    void setHandshakeCallback(HandshakeCallback cb)
    {
        handshakeCallback_ = cb;
    }

    void setMessageCallback(MessageCallback cb)
    {
        messageCallback_ = cb;
    }
    void setCloseCallback(CloseCallback cb)
    {
        closeCallback_ = cb;
    }

    MsgBuffer& getRecvBuffer()
    {
        return recvBuffer_;
    }

    const CertificatePtr& peerCertificate() const
    {
        return peerCertificate_;
    }

    const CertificatePtr& localCertificate() const
    {
        return localCertificate_;
    }

    const std::string& applicationProtocol() const
    {
        return applicationProtocol_;
    }

    const std::string& sniName() const
    {
        return sniName_;
    }

  protected:
    void setPeerCertificate(CertificatePtr cert)
    {
        peerCertificate_ = std::move(cert);
    }

    void setLocalCertificate(CertificatePtr cert)
    {
        localCertificate_ = std::move(cert);
    }

    void setApplicationProtocol(std::string protocol)
    {
        applicationProtocol_ = std::move(protocol);
    }

    void setSniName(std::string name)
    {
        sniName_ = std::move(name);
    }

    WriteCallback writeCallback_ = nullptr;
    ErrorCallback errorCallback_ = nullptr;
    HandshakeCallback handshakeCallback_ = nullptr;
    MessageCallback messageCallback_ = nullptr;
    CloseCallback closeCallback_ = nullptr;
    TcpConnection* conn_ = nullptr;
    const TLSPolicyPtr policyPtr_;
    const SSLContextPtr contextPtr_;
    MsgBuffer recvBuffer_{512};
    EventLoop* loop_ = nullptr;
    CertificatePtr peerCertificate_;
    CertificatePtr localCertificate_;
    std::string applicationProtocol_;
    std::string sniName_;
    MsgBuffer writeBuffer_{512};
};

std::shared_ptr<TLSProvider> newTLSProvider(TcpConnection* conn,
                                            TLSPolicyPtr policy,
                                            SSLContextPtr ctx);
}
