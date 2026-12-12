#pragma once
#ifdef USE_HTTP3

#include "../impl_forwards.h"
#include <trantor/net/Channel.h>
#include <trantor/net/EventLoop.h>
#include <trantor/net/InetAddress.h>
#include <trantor/utils/NonCopyable.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

namespace drogon
{
class Http3Server : public trantor::NonCopyable
{
  public:
    struct Config
    {
        std::string certFile;
        std::string keyFile;
        std::size_t maxConnections{0};
        std::chrono::seconds idleTimeout{60};
        bool enableZeroRtt{false};
    };

    Http3Server(trantor::EventLoop *loop,
                const trantor::InetAddress &listenAddr,
                std::string name,
                Config config);
    ~Http3Server();

    void start();
    void stop();

    const trantor::InetAddress &address() const
    {
        return listenAddr_;
    }

    bool listening() const
    {
        return started_;
    }

    void setBeforeListenSockOptCallback(std::function<void(int)> cb)
    {
        beforeListenSetSockOptCallback_ = std::move(cb);
    }
    static std::string altSvcHeaderValue(uint16_t udpPort,
                                         uint64_t maxAgeSeconds);

  private:
    struct QuicConnection;
    void onUdpReadable();
    void onUdpWritable();
    bool pumpConnection(QuicConnection &conn);
    void sendPendingDatagrams(QuicConnection &conn);
    void scheduleExpiry(QuicConnection &conn);
    void dispatchRequest(int64_t streamId, const HttpRequestImplPtr &req);
    void sendResponse(int64_t streamId, const HttpResponsePtr &resp);

    trantor::EventLoop *loop_;
    trantor::InetAddress listenAddr_;
    std::string name_;
    Config config_;

    int udpFd_{-1};
    std::unique_ptr<trantor::Channel> udpChannel_;
    std::unordered_map<std::string, std::unique_ptr<QuicConnection>>
        connsByDcid_;
    std::function<void(int)> beforeListenSetSockOptCallback_;
    bool started_{false};
};

}

#endif
