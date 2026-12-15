#pragma once
#ifdef USE_HTTP3

#include "../impl_forwards.h"
#include <ultrantor/net/Channel.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>
#include <ultrantor/utils/NonCopyable.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include <utility>

namespace drogon
{
class Http3Server : public ultrantor::NonCopyable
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

    Http3Server(ultrantor::EventLoop *loop,
                const ultrantor::InetAddress &listenAddr,
                std::string name,
                Config config);
    ~Http3Server();

    void start();
    void stop();

    const ultrantor::InetAddress &address() const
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
    struct QuicConnection;
    struct Http3StreamState;
    void requestFlush(QuicConnection &conn);
    void finishStream(QuicConnection &conn,
                      const std::shared_ptr<Http3StreamState> &state);
    void respondError(QuicConnection &conn,
                      const std::shared_ptr<Http3StreamState> &state);
    void armStreamDeadline(QuicConnection &conn,
                           const std::shared_ptr<Http3StreamState> &state);
    void disarmStreamDeadline(const std::shared_ptr<Http3StreamState> &state);

  private:
    void onUdpReadable();
    void onUdpWritable();
    bool pumpConnection(QuicConnection &conn);
    void sendPendingDatagrams(QuicConnection &conn);
    void scheduleExpiry(QuicConnection &conn);
    void dispatchRequest(QuicConnection &conn,
                         const std::shared_ptr<Http3StreamState> &state,
                         const HttpRequestImplPtr &req);
    void sendResponse(QuicConnection &conn,
                      const std::shared_ptr<Http3StreamState> &state,
                      const HttpResponsePtr &resp);
    void destroyConnection(const std::shared_ptr<QuicConnection> &conn);
    void onExpiry(const std::shared_ptr<QuicConnection> &conn,
                  uint64_t generation);
    bool handleIncomingDatagram(const unsigned char *senderAddr,
                                unsigned int senderAddrLen,
                                uint32_t ecn,
                                const unsigned char *data,
                                std::size_t datalen);
    std::shared_ptr<QuicConnection> createConnection(
        const unsigned char *senderAddr,
        unsigned int senderAddrLen,
        const unsigned char *pkt,
        std::size_t pktlen);
    void onStreamDeadline(const std::shared_ptr<QuicConnection> &conn,
                          int64_t streamId,
                          uint64_t generation);
    bool writeConnectionClose(QuicConnection &conn, int libErr);
    int sendOrQueueDatagram(QuicConnection &conn,
                            const unsigned char *data,
                            std::size_t datalen,
                            uint32_t ecn);

    ultrantor::EventLoop *loop_;
    ultrantor::InetAddress listenAddr_;
    std::string name_;
    Config config_;

    int udpFd_{-1};
    std::unique_ptr<ultrantor::Channel> udpChannel_;
    std::unordered_map<std::string, std::shared_ptr<QuicConnection>>
        connsByScid_;
    std::unordered_map<std::string, std::weak_ptr<QuicConnection>>
        connsByClientDcid_;
    std::vector<unsigned char> recvBuf_;
    unsigned char localAddrBuf_[128]{};
    unsigned int localAddrLen_{0};
    void *tlsCredentials_{nullptr};
    std::size_t totalPendingBytes_{0};
    std::function<void(int)> beforeListenSetSockOptCallback_;
    bool started_{false};
};

}

#endif
