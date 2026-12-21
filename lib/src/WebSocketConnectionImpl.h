#pragma once

// WebSocket binding: the RFC 6455 wire engine is ultrantor::ws
// (WebSocketCodec + WebSocketSession). This class only maps drogon's
// callbacks, keeps the ping schedule and owns permessage-deflate (zlib),
// which the engine deliberately leaves to the binding.

#include "impl_forwards.h"
#include <drogon/JsonValue.h>
#include <drogon/WebSocketConnection.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/websocket/WebSocketSession.h>
#include <zlib.h>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>

namespace drogon
{
class WebSocketConnectionImpl;
using WebSocketConnectionImplPtr = std::shared_ptr<WebSocketConnectionImpl>;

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
        if (session_)
        {
            // The engine decides RSV1 acceptance at construction; recreate
            // the session before any traffic has been exchanged.
            createSession();
        }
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
        if (session_)
        {
            session_->onTransportClosed();
        }
    }

  private:
    void createSession();
    void onWsMessage(std::string &&message, ultrantor::ws::Opcode type);
    void onWsControl(ultrantor::ws::Opcode type, const std::string &payload);
    bool decompressInbound(std::string &payload);

    ultrantor::TcpConnectionPtr tcpConnectionPtr_;
    ultrantor::InetAddress localAddr_;
    ultrantor::InetAddress peerAddr_;
    bool isServer_{true};
    bool closeReceived_{false};
    ultrantor::ws::WebSocketSession::SessionPtr session_;
    ultrantor::TimerId pingTimerId_{ultrantor::InvalidTimerId};
    std::optional<std::chrono::steady_clock::time_point> awaitingPongSince_;
    static constexpr size_t kMinCompressSize = 64;
    bool permessageDeflate_{false};
    std::mutex deflateMutex_;
    std::string deflateScratch_;
    z_stream deflateStream_{};
    bool deflateStreamReady_{false};
    // Inbound permessage-deflate (RSV1 payloads from the engine).
    std::mutex inflateMutex_;
    std::string compressedScratch_;
    z_stream inflateStream_{};
    bool inflateStreamReady_{false};

    std::function<void(std::string &&,
                       const WebSocketConnectionImplPtr &,
                       const WebSocketMessageType &)>
        messageCallback_ = [](std::string &&,
                              const WebSocketConnectionImplPtr &,
                              const WebSocketMessageType &) {};
    std::function<void(const WebSocketConnectionImplPtr &)> closeCallback_ =
        [](const WebSocketConnectionImplPtr &) {};
    bool compressMessage(const char *data, size_t len, std::string &out);
    void disablePingInLoop();
    void setPingMessageInLoop(std::string &&message,
                              const std::chrono::duration<double> &interval);
};

}
