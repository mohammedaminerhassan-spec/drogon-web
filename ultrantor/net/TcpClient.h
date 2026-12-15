#pragma once
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/exports.h>
#include <functional>
#include <thread>
#include <atomic>
#include <signal.h>
namespace ultrantor
{
class Connector;
using ConnectorPtr = std::shared_ptr<Connector>;
class ULTRANTOR_EXPORT TcpClient : NonCopyable,
                                 public std::enable_shared_from_this<TcpClient>
{
  public:
    TcpClient(EventLoop *loop,
              const InetAddress &serverAddr,
              const std::string &nameArg);
    ~TcpClient();
    void connect();
    void disconnect();
    void stop();
    TcpConnectionPtr connection() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return connection_;
    }
    EventLoop *getLoop() const
    {
        return loop_;
    }
    bool retry() const
    {
        return retry_;
    }
    void enableRetry();
    const std::string &name() const
    {
        return name_;
    }
    void setConnectionCallback(const ConnectionCallback &cb)
    {
        connectionCallback_ = cb;
    }
    void setConnectionCallback(ConnectionCallback &&cb)
    {
        connectionCallback_ = std::move(cb);
    }
    void setConnectionErrorCallback(const ConnectionErrorCallback &cb)
    {
        connectionErrorCallback_ = cb;
    }
    void setMessageCallback(const RecvMessageCallback &cb)
    {
        messageCallback_ = cb;
    }
    void setMessageCallback(RecvMessageCallback &&cb)
    {
        messageCallback_ = std::move(cb);
    }
    void setWriteCompleteCallback(const WriteCompleteCallback &cb)
    {
        writeCompleteCallback_ = cb;
    }
    void setWriteCompleteCallback(WriteCompleteCallback &&cb)
    {
        writeCompleteCallback_ = std::move(cb);
    }
    void setSSLErrorCallback(const SSLErrorCallback &cb)
    {
        sslErrorCallback_ = cb;
    }
    void setSSLErrorCallback(SSLErrorCallback &&cb)
    {
        sslErrorCallback_ = std::move(cb);
    }
    void setSockOptCallback(const SockOptCallback &cb);
    void setSockOptCallback(SockOptCallback &&cb);
    void setConnectTimeout(double seconds);
    double connectTimeout() const;
    void setZeroCopyEnabled(bool enabled)
    {
        zeroCopyEnabled_ = enabled;
    }
    bool isZeroCopyEnabled() const
    {
        return zeroCopyEnabled_;
    }
    [[deprecated("Use enableSSL(TLSPolicyPtr policy) instead")]] void enableSSL(
        bool validateCert = true,
        std::string hostname = "",
        const std::vector<std::pair<std::string, std::string>> &sslConfCmds =
            {},
        const std::string &certPath = "",
        const std::string &keyPath = "",
        const std::string &caPath = "");
    // With a non-null context, the context is stored and reused
    // without creating a new one. With a null context, a new
    // context is created from the policy unless setSSLContext()
    // previously installed an override context, which is kept.
    void enableSSL(TLSPolicyPtr policy, SSLContextPtr context);
    // Install (or, with nullptr, clear) the context override used
    // by later enableSSL() calls.
    void setSSLContext(SSLContextPtr context);
    void enableSSL(TLSPolicyPtr policy)
    {
        enableSSL(std::move(policy), nullptr);
    }

  private:
    void newConnection(int sockfd);
    void removeConnection(const TcpConnectionPtr &conn);

    EventLoop *loop_;
    ConnectorPtr connector_;
    const std::string name_;
    ConnectionCallback connectionCallback_;
    ConnectionErrorCallback connectionErrorCallback_;
    RecvMessageCallback messageCallback_;
    WriteCompleteCallback writeCompleteCallback_;
    SSLErrorCallback sslErrorCallback_;
    std::atomic_bool retry_;
    std::atomic_bool connect_;
    mutable std::mutex mutex_;
    TcpConnectionPtr connection_;
    TLSPolicyPtr tlsPolicyPtr_;
    SSLContextPtr sslContextPtr_;
    bool sslContextOverride_{false};
    bool validateCert_{false};
    bool zeroCopyEnabled_{false};

#ifndef _WIN32
    class IgnoreSigPipe
    {
      public:
        IgnoreSigPipe()
        {
            ::signal(SIGPIPE, SIG_IGN);
        }
    };

    static IgnoreSigPipe initObj;
#endif
};

}
