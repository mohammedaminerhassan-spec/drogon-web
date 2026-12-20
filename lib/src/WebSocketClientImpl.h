#pragma once

#include "impl_forwards.h"
#include <drogon/WebSocketClient.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/TcpClient.h>
#include <ultrantor/utils/NonCopyable.h>

#include <memory>
#include <atomic>
#include <string>

namespace drogon
{
class WebSocketClientImpl
    : public WebSocketClient,
      public std::enable_shared_from_this<WebSocketClientImpl>
{
  public:
    WebSocketConnectionPtr getConnection() override;

    void setMessageHandler(
        const std::function<void(std::string &&message,
                                 const WebSocketClientPtr &,
                                 const WebSocketMessageType &)> &callback)
        override
    {
        messageCallback_ = callback;
    }

    void setConnectionClosedHandler(
        const std::function<void(const WebSocketClientPtr &)> &callback)
        override
    {
        connectionClosedCallback_ = callback;
    }

    void connectToServer(const HttpRequestPtr &request,
                         const WebSocketRequestCallback &callback) override;

    void setCertPath(const std::string &cert, const std::string &key) override;

    void addSSLConfigs(const std::vector<std::pair<std::string, std::string>>
                           &sslConfCmds) override;

    ultrantor::EventLoop *getLoop() override
    {
        return loop_;
    }

    WebSocketClientImpl(ultrantor::EventLoop *loop,
                        const ultrantor::InetAddress &addr,
                        bool useSSL = false,
                        bool validateCert = true);

    WebSocketClientImpl(ultrantor::EventLoop *loop,
                        const std::string &hostString,
                        bool validateCert = true);

    void stop() override;

    ~WebSocketClientImpl() override;

  private:
    std::shared_ptr<ultrantor::TcpClient> tcpClientPtr_;
    ultrantor::EventLoop *loop_;
    ultrantor::InetAddress serverAddr_;
    std::string domain_;
    bool useSSL_{false};
    bool validateCert_{true};
    bool upgraded_{false};
    // True once serverAddr_ holds a DNS-resolved IP; cleared on reconnect so
    // the domain is re-resolved (DNS changes take effect on reconnect).
    bool dnsResolved_{false};
    std::atomic<bool> stop_{false};
    std::atomic<size_t> reconnectAttempt_{0};
    std::atomic<bool> reconnectScheduled_{false};
    std::string wsKey_;
    std::string wsAccept_;
    std::string clientCertPath_;
    std::string clientKeyPath_;
    std::vector<std::pair<std::string, std::string>> sslConfCmds_;

    HttpRequestPtr upgradeRequest_;
    std::function<void(std::string &&,
                       const WebSocketClientPtr &,
                       const WebSocketMessageType &)>
        messageCallback_ = [](std::string &&,
                              const WebSocketClientPtr &,
                              const WebSocketMessageType &) {};
    std::function<void(const WebSocketClientPtr &)> connectionClosedCallback_ =
        [](const WebSocketClientPtr &) {};
    WebSocketRequestCallback requestCallback_;
    WebSocketConnectionImplPtr websockConnPtr_;

    void connectToServerInLoop();
    void stopInLoop();
    void sendReq(const ultrantor::TcpConnectionPtr &connPtr);
    void onRecvMessage(const ultrantor::TcpConnectionPtr &, ultrantor::MsgBuffer *);
    void onRecvWsMessage(const ultrantor::TcpConnectionPtr &,
                         ultrantor::MsgBuffer *);
    void reconnect();
    void scheduleReconnect();
    double reconnectDelaySeconds();
    void createTcpClient();
    std::shared_ptr<ultrantor::Resolver> resolver_;
};

}
