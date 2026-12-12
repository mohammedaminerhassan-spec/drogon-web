#pragma once

#include "impl_forwards.h"
#include <drogon/WebSocketConnection.h>
#include <json/value.h>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string_view>
#include <trantor/utils/NonCopyable.h>
#include <trantor/net/TcpConnection.h>

namespace drogon
{
class WebSocketConnectionImpl;
using WebSocketConnectionImplPtr = std::shared_ptr<WebSocketConnectionImpl>;

class WebSocketMessageParser
{
  public:
    bool parse(trantor::MsgBuffer *buffer, bool isServer = true);

    // RFC 7693 permessage-deflate negotiated state (default off:
    // RSV1 frames are rejected unless negotiated). Set by
    // WebSocketConnectionImpl once the handshake agrees.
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
    std::string message_;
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
      public trantor::NonCopyable
{
  public:
    explicit WebSocketConnectionImpl(const trantor::TcpConnectionPtr &conn,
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
        const Json::Value &json,
        const WebSocketMessageType type = WebSocketMessageType::Text) override;

    const trantor::InetAddress &localAddr() const override;
    const trantor::InetAddress &peerAddr() const override;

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

    // Enable RFC 7693 permessage-deflate for this connection.
    // Must only be called after the handshake negotiated the
    // extension (see HttpControllerBinder/WebSocketClientImpl);
    // default off, and inbound RSV1 frames are rejected while off.
    // No context takeover: every message uses a fresh zlib stream.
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

    void onNewMessage(const trantor::TcpConnectionPtr &connPtr,
                      trantor::MsgBuffer *buffer);

    void onClose()
    {
        if (pingTimerId_ != trantor::InvalidTimerId)
            tcpConnectionPtr_->getLoop()->invalidateTimer(pingTimerId_);
        closeCallback_(shared_from_this());
    }

  private:
    trantor::TcpConnectionPtr tcpConnectionPtr_;
    trantor::InetAddress localAddr_;
    trantor::InetAddress peerAddr_;
    bool isServer_{true};
    bool closeReceived_{false};
    WebSocketMessageParser parser_;
    trantor::TimerId pingTimerId_{trantor::InvalidTimerId};
    std::vector<uint32_t> masks_;
    std::atomic<bool> usingMask_;
    static constexpr size_t kMaxPingsPerWindow = 10;
    static constexpr std::chrono::seconds kPingWindow{1};
    size_t pingCountInWindow_{0};
    std::chrono::steady_clock::time_point pingWindowStart_{};
    std::optional<std::chrono::steady_clock::time_point> awaitingPongSince_;
    // RFC 7693: messages below this size are never compressed
    // (fresh-stream overhead exceeds any gain). Default off overall.
    static constexpr size_t kMinCompressSize = 64;
    bool permessageDeflate_{false};

    std::function<void(std::string &&,
                       const WebSocketConnectionImplPtr &,
                       const WebSocketMessageType &)>
        messageCallback_ = [](std::string &&,
                              const WebSocketConnectionImplPtr &,
                              const WebSocketMessageType &) {};
    std::function<void(const WebSocketConnectionImplPtr &)> closeCallback_ =
        [](const WebSocketConnectionImplPtr &) {};
    void sendWsData(const char *msg, uint64_t len, unsigned char opcode);
    void disablePingInLoop();
    void setPingMessageInLoop(std::string &&message,
                              const std::chrono::duration<double> &interval);
};

}
