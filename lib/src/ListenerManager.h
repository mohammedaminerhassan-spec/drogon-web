#pragma once

#include <ultrantor/net/EventLoopThreadPool.h>
#include <ultrantor/net/callbacks.h>
#include <ultrantor/utils/NonCopyable.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "impl_forwards.h"

namespace ultrantor
{
class InetAddress;
}

namespace drogon
{
class ListenerManager : public ultrantor::NonCopyable
{
  public:
    ~ListenerManager() = default;
    void addListener(const std::string &ip,
                     uint16_t port,
                     bool useSSL = false,
                     const std::string &certFile = "",
                     const std::string &keyFile = "",
                     const std::vector<std::pair<std::string, std::string>>
                         &sslConfCmds = {});
    std::vector<ultrantor::InetAddress> getListeners() const;
    void createListeners(
        const std::string &globalCertFile,
        const std::string &globalKeyFile,
        const std::vector<std::pair<std::string, std::string>> &sslConfCmds,
        const std::vector<ultrantor::EventLoop *> &ioLoops);
    void startListening();
    void stopListening(const std::vector<ultrantor::EventLoop *> &ioLoops);

    void setBeforeListenSockOptCallback(std::function<void(int)> cb)
    {
        beforeListenSetSockOptCallback_ = std::move(cb);
    }

    void setAfterAcceptSockOptCallback(std::function<void(int)> cb)
    {
        afterAcceptSetSockOptCallback_ = std::move(cb);
    }

    void setConnectionCallback(
        std::function<void(const ultrantor::TcpConnectionPtr &)> cb)
    {
        connectionCallback_ = std::move(cb);
    }

    void reloadSSLFiles();

  private:
    struct ListenerInfo
    {
        ListenerInfo(
            std::string ip,
            uint16_t port,
            bool useSSL,
            std::string certFile,
            std::string keyFile,
            std::vector<std::pair<std::string, std::string>> sslConfCmds)
            : ip_(std::move(ip)),
              port_(port),
              useSSL_(useSSL),
              certFile_(std::move(certFile)),
              keyFile_(std::move(keyFile)),
              sslConfCmds_(std::move(sslConfCmds))
        {
        }

        std::string ip_;
        uint16_t port_;
        bool useSSL_;
        std::string certFile_;
        std::string keyFile_;
        std::vector<std::pair<std::string, std::string>> sslConfCmds_;
    };

    std::vector<ListenerInfo> listeners_;
    std::vector<std::shared_ptr<HttpServer>> servers_;
    std::vector<ultrantor::InetAddress> addresses_;
    std::unique_ptr<ultrantor::EventLoopThread> listeningThread_;
    std::function<void(int)> beforeListenSetSockOptCallback_;
    std::function<void(int)> afterAcceptSetSockOptCallback_;
    std::function<void(const ultrantor::TcpConnectionPtr &)> connectionCallback_;
};

}
