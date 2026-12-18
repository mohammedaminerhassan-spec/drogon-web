#pragma once

#include "impl_forwards.h"
#include <drogon/WebSocketConnection.h>
#include <drogon/JsonValue.h>
#include <zlib.h>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <string_view>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/net/TcpConnection.h>

namespace drogon
{
class WebSocketConnectionImpl;
using WebSocketConnectionImplPtr = std::shared_ptr<WebSocketConnectionImpl>;

class WebSocketMessageParser
{
  public:
    WebSocketMessageParser() = default;
    ~WebSocketMessageParser();
    bool parse(ultrantor::MsgBuffer *buffer, bool isServer = true);
    void setPermessageDeflateEnabled(bool enabled)
    {
        permessageDeflate_ = enabled;
    }

    bool gotAll(std::string &message, WebSocketMessageType &type)
    {
        assert(message.empty());
        if (!gotAll_)
            return false;
        message.swap(completedMessage_);
        type = completedType_;
        return true;
    }

  private:
    bool decompressMessage(size_t maxOutput);

    std::string message_;
    std::string compressedScratch_;
    z_stream inflateStream_{};
    bool inflateStreamReady_{false};
    WebSocketMessageType type_{WebSocketMessageType::Unknown};
    bool fragmented_{false};
    std::string completedMessage_;
    WebSocketMessageType completedType_{WebSocketMessageType::Unknown};
    bool gotAll_{false};
    bool permessageDeflate_{false};
    bool compressedMessage_{false};
};

class WebSocketConnectionImpl final
    : public WebSocketConnection,
      public std::enable_shared_from_this<WebSocketConnectionImpl>,
      public ultrantor::NonCopyable
{
  public:
    explicit WebSocketConnectionImpl(const ultrantor::TcpConnectionPtr &conn,
                                     bool isServer = true);

    ~WebSocketConnectionImpl() override;
    void send(
        const char *msg,
        uint64_t len,
        const WebSocketMessageType type = WebSocketMessageType::Text) override;
    void send(
        std::string_view msg,
        const WebSocketMessageType type = WebSocketMessageType::Text) override;
    void sendJson(
        const JsonValue &json,
        const WebSocketMessageType type = WebSocketMessageType::Text) override;

    const ultrantor::InetAddress &localAddr() const override;
    const ultrantor::InetAddress &peerAddr() const override;

    bool connected() const override;
    bool disconnected() const override;

    void shutdown(const CloseCode code = CloseCode::kNormalClosure,
                  const std::string &reason = "") override;
    void forceClose() override;

    void setPingMessage(const std::string &message,
                        const std::chrono::duration<double> &interval) override;

    void disablePing() override;

    void setMessageCallback(
        const std::function<void(std::string &&,
                                 const WebSocketConnectionImplPtr &,
                                 const WebSocketMessageType &)> &callback)
    {
        messageCallback_ = callback;
    }
    void setPermessageDeflateEnabled(bool enabled)
    {
        permessageDeflate_ = enabled;
        parser_.setPermessageDeflateEnabled(enabled);
    }

    void setCloseCallback(
        const std::function<void(const WebSocketConnectionImplPtr &)> &callback)
    {
        closeCallback_ = callback;
    }

    void onNewMessage(const ultrantor::TcpConnectionPtr &connPtr,
                      ultrantor::MsgBuffer *buffer);

    void onClose()
    {
        if (pingTimerId_ != ultrantor::InvalidTimerId)
            tcpConnectionPtr_->getLoop()->invalidateTimer(pingTimerId_);
        closeCallback_(shared_from_this());
    }

  private:
    ultrantor::TcpConnectionPtr tcpConnectionPtr_;
    ultrantor::InetAddress localAddr_;
    ultrantor::InetAddress peerAddr_;
    bool isServer_{true};
    bool closeReceived_{false};
    WebSocketMessageParser parser_;
    ultrantor::TimerId pingTimerId_{ultrantor::InvalidTimerId};
    static constexpr size_t kMaxPingsPerWindow = 10;
    static constexpr std::chrono::seconds kPingWindow{1};
    size_t pingCountInWindow_{0};
    std::chrono::steady_clock::time_point pingWindowStart_{};
    std::optional<std::chrono::steady_clock::time_point> awaitingPongSince_;
    std::mutex maskMutex_;
    std::vector<uint32_t> masks_;
    static constexpr size_t kMinCompressSize = 64;
    bool permessageDeflate_{false};
    std::mutex deflateMutex_;
    std::string deflateScratch_;
    z_stream deflateStream_{};
    bool deflateStreamReady_{false};
    std::recursive_mutex maskedScratchMutex_;
    std::string maskedScratch_;

    std::function<void(std::string &&,
                       const WebSocketConnectionImplPtr &,
                       const WebSocketMessageType &)>
        messageCallback_ = [](std::string &&,
                              const WebSocketConnectionImplPtr &,
                              const WebSocketMessageType &) {};
    std::function<void(const WebSocketConnectionImplPtr &)> closeCallback_ =
        [](const WebSocketConnectionImplPtr &) {};
    bool compressMessage(const char *data, size_t len, std::string &out);
    void sendWsData(const char *msg, uint64_t len, unsigned char opcode);
    void disablePingInLoop();
    void setPingMessageInLoop(std::string &&message,
                              const std::chrono::duration<double> &interval);
};

}
