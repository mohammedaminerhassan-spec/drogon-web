#pragma once

// ---------------------------------------------------------------------------
// ultrantor::ws::WebSocketSession - complete RFC 6455 session engine:
// handshake helpers, masked frame I/O over a TcpConnection, fragmentation
// reassembly (WebSocketMessageAssembler), ping/pong with rate limiting,
// and the closing handshake. This is the sole WebSocket wire engine of
// drogon-web; the drogon layer binds callbacks and owns connection
// lifecycle timers (ping scheduling, idle timeouts).
//
// Compression (permessage-deflate) stays out of the engine: a binding
// with zlib decompresses payloads flagged by messageCompressed() and
// sends pre-compressed payloads via sendCompressed().
//
// Header-only by design (built on WebSocketCodec's compiled core), so no
// build-system change is needed. One session per TcpConnection, driven
// from the connection's loop thread: wire onNewMessage() into the
// connection's message callback and onTransportClosed() into its
// disconnect notification. Sessions must be shared_ptr-managed (the
// factories below return them that way).
// ---------------------------------------------------------------------------

#include <ultrantor/exports.h>
#include <ultrantor/net/TcpConnection.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/Utilities.h>
#include <ultrantor/websocket/WebSocketCodec.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace ultrantor
{
namespace ws
{

namespace
{
inline std::string wsBase64Encode(const unsigned char *data,
                                  std::size_t len)
{
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (std::size_t i = 0; i < len; i += 3)
    {
        const std::size_t rem = len - i;
        const auto b0 = static_cast<unsigned int>(data[i]);
        const auto b1 = rem > 1 ? static_cast<unsigned int>(data[i + 1]) : 0;
        const auto b2 = rem > 2 ? static_cast<unsigned int>(data[i + 2]) : 0;
        out.push_back(kAlphabet[(b0 >> 2) & 0x3F]);
        out.push_back(kAlphabet[((b0 & 0x03) << 4) | (b1 >> 4)]);
        out.push_back(rem > 1 ? kAlphabet[((b1 & 0x0F) << 2) | (b2 >> 6)]
                              : '=');
        out.push_back(rem > 2 ? kAlphabet[b2 & 0x3F] : '=');
    }
    return out;
}

// Strips CR/LF so handshake field values cannot inject headers.
inline void appendHeaderFieldSafe(std::string &out, std::string_view value)
{
    for (const char c : value)
    {
        if (c != '\r' && c != '\n')
            out.push_back(c);
    }
}
} // namespace

enum class WsSessionState : std::uint8_t
{
    kOpen = 0,
    kClosing,
    kClosed
};

class ULTRANTOR_EXPORT WebSocketSession
    : public std::enable_shared_from_this<WebSocketSession>
{
  public:
    using SessionPtr = std::shared_ptr<WebSocketSession>;
    // Complete text/binary message. The Opcode is kText or kBinary. When
    // messageCompressed() was true the payload is still compressed; the
    // binding decompresses before delivery if it negotiated deflate.
    using MessageCallback =
        std::function<void(std::string &&message,
                           Opcode type,
                           const SessionPtr &session)>;
    // Ping/pong/close notification; payload is the raw control payload
    // (for close: 2-byte code + reason). Ping is auto-ponged before this
    // fires; close echo + shutdown happen around it (see onNewMessage).
    using ControlCallback =
        std::function<void(const SessionPtr &session,
                           Opcode type,
                           const std::string &payload)>;
    // Fired exactly once when the session reaches Closed. code 1006 is
    // synthesized for transport loss without a close frame.
    using CloseCallback = std::function<void(const SessionPtr &session,
                                             std::uint16_t code,
                                             const std::string &reason)>;

    static SessionPtr makeServerSession(
        const TcpConnectionPtr &conn,
        std::size_t maxMessageBytes = 16 * 1024 * 1024,
        std::size_t maxFramePayloadBytes = 16 * 1024 * 1024,
        bool allowRsv1 = false)
    {
        return SessionPtr(new WebSocketSession(conn,
                                               true,
                                               maxMessageBytes,
                                               maxFramePayloadBytes,
                                               allowRsv1));
    }

    static SessionPtr makeClientSession(
        const TcpConnectionPtr &conn,
        std::size_t maxMessageBytes = 16 * 1024 * 1024,
        std::size_t maxFramePayloadBytes = 16 * 1024 * 1024,
        bool allowRsv1 = false)
    {
        return SessionPtr(new WebSocketSession(conn,
                                               false,
                                               maxMessageBytes,
                                               maxFramePayloadBytes,
                                               allowRsv1));
    }

    // ----- Handshake (wire-format) helpers ---------------------------------
    static bool makeClientKey(std::string &outKey)
    {
        unsigned char raw[16];
        if (!utils::secureRandomBytes(raw, sizeof(raw)))
            return false;
        outKey = wsBase64Encode(raw, sizeof(raw));
        return true;
    }

    static bool acceptKeyFor(std::string_view clientKey, std::string &outKey)
    {
        static constexpr std::string_view kGuid =
            "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        std::string concat(clientKey);
        concat.append(kGuid);
        const utils::Hash160 digest =
            utils::sha1(concat.data(), concat.size());
        outKey = wsBase64Encode(digest.bytes, sizeof(digest.bytes));
        return true;
    }

    static bool validateServerHandshake(std::string_view acceptHeaderValue,
                                        std::string_view clientKey)
    {
        std::string expected;
        return acceptKeyFor(clientKey, expected) &&
               acceptHeaderValue == expected;
    }

    static std::string buildServerHandshakeResponse(
        std::string_view clientKey,
        std::string_view protocol = {})
    {
        std::string accept;
        if (!acceptKeyFor(clientKey, accept))
            return {};
        std::string out =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: ";
        out.append(accept);
        out.append("\r\n");
        if (!protocol.empty())
        {
            out.append("Sec-WebSocket-Protocol: ");
            appendHeaderFieldSafe(out, protocol);
            out.append("\r\n");
        }
        out.append("\r\n");
        return out;
    }

    static std::string buildClientHandshakeRequest(
        std::string_view host,
        std::string_view path,
        std::string_view clientKey,
        std::string_view protocol = {})
    {
        std::string out = "GET ";
        appendHeaderFieldSafe(out, path.empty() ? "/" : path);
        out.append(" HTTP/1.1\r\nHost: ");
        appendHeaderFieldSafe(out, host);
        out.append("\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                   "Sec-WebSocket-Key: ");
        appendHeaderFieldSafe(out, clientKey);
        out.append("\r\nSec-WebSocket-Version: 13\r\n");
        if (!protocol.empty())
        {
            out.append("Sec-WebSocket-Protocol: ");
            appendHeaderFieldSafe(out, protocol);
            out.append("\r\n");
        }
        out.append("\r\n");
        return out;
    }

    // ----- Wiring ------------------------------------------------------------
    // Call from the TcpConnection message callback for every recv buffer.
    void onNewMessage(MsgBuffer *buffer);
    // Call when the transport disconnects for any reason other than a
    // completed close handshake (fires the close callback with 1006).
    void onTransportClosed();

    void setMessageCallback(MessageCallback callback)
    {
        messageCallback_ = std::move(callback);
    }
    void setControlCallback(ControlCallback callback)
    {
        controlCallback_ = std::move(callback);
    }
    void setCloseCallback(CloseCallback callback)
    {
        closeCallback_ = std::move(callback);
    }

    // ----- Sending -----------------------------------------------------------
    bool sendText(std::string_view payload)
    {
        return sendFrame(Opcode::kText, payload);
    }
    bool sendBinary(std::string_view payload)
    {
        return sendFrame(Opcode::kBinary, payload);
    }
    // Sends an already-compressed payload with RSV1 set (the binding owns
    // permessage-deflate). type must be kText or kBinary.
    bool sendCompressed(Opcode type, std::string_view payload)
    {
        if (type != Opcode::kText && type != Opcode::kBinary)
            return false;
        return sendFrame(type, payload, true);
    }
    bool sendPing(std::string_view payload = {})
    {
        if (!sendFrame(Opcode::kPing, payload))
            return false;
        awaitingPong_ = true;
        lastPingSentAt_ = std::chrono::steady_clock::now();
        return true;
    }
    bool sendPong(std::string_view payload = {})
    {
        return sendFrame(Opcode::kPong, payload);
    }
    // Starts the closing handshake: sends the close frame and shuts down
    // the write side. The peer's close reply (if any) still arrives via
    // onNewMessage; the session reaches kClosed on reply or transport
    // loss. Returns false if a close was already sent or the code/reason
    // is invalid.
    bool sendClose(std::uint16_t code = 1000, std::string_view reason = {});

    bool connected() const
    {
        return conn_ != nullptr && conn_->connected() &&
               state_ != WsSessionState::kClosed;
    }
    WsSessionState state() const noexcept
    {
        return state_;
    }
    bool isServerSide() const noexcept
    {
        return isServer_;
    }
    bool awaitingPong() const noexcept
    {
        return awaitingPong_;
    }
    bool pongOverdue(std::chrono::steady_clock::duration timeout) const
    {
        return awaitingPong_ &&
               (std::chrono::steady_clock::now() - lastPingSentAt_ > timeout);
    }

    void forceClose()
    {
        state_ = WsSessionState::kClosed;
        if (conn_)
            conn_->forceClose();
    }

    WebSocketCodec &codec() noexcept
    {
        return codec_;
    }
    const WebSocketMessageAssembler &assembler() const noexcept
    {
        return assembler_;
    }
    const TcpConnectionPtr &connection() const noexcept
    {
        return conn_;
    }

  private:
    WebSocketSession(TcpConnectionPtr conn,
                     bool isServer,
                     std::size_t maxMessageBytes,
                     std::size_t maxFramePayloadBytes,
                     bool allowRsv1)
        : conn_(std::move(conn)),
          isServer_(isServer),
          codec_(isServer, maxFramePayloadBytes, allowRsv1),
          assembler_(maxMessageBytes)
    {
    }

    bool sendFrame(Opcode opcode, std::string_view payload, bool rsv1 = false);
    void fireCloseCallback(std::uint16_t code, const std::string &reason);
    void failAndClose();

    TcpConnectionPtr conn_;
    bool isServer_{true};
    WebSocketCodec codec_;
    WebSocketMessageAssembler assembler_;
    MessageCallback messageCallback_;
    ControlCallback controlCallback_;
    CloseCallback closeCallback_;
    WsSessionState state_{WsSessionState::kOpen};
    bool closeSent_{false};
    bool closeFired_{false};
    bool awaitingPong_{false};
    std::chrono::steady_clock::time_point lastPingSentAt_{};
    std::chrono::steady_clock::time_point pingWindowStart_{};
    std::size_t pingCountInWindow_{0};
};

inline bool WebSocketSession::sendFrame(Opcode opcode,
                                        std::string_view payload,
                                        bool rsv1)
{
    if (!conn_ || state_ == WsSessionState::kClosed)
        return false;
    MsgBuffer out;
    std::uint32_t maskKey = 0;
    const bool forceMask = !isServer_;
    if (forceMask && !WebSocketCodec::generateMaskKey(maskKey))
        return false;
    WebSocketCodec::encodeFrame(out,
                                opcode,
                                payload,
                                true,
                                maskKey,
                                forceMask,
                                rsv1);
    if (out.readableBytes() > 0)
        conn_->send(out.peek(), out.readableBytes());
    return true;
}

inline bool WebSocketSession::sendClose(std::uint16_t code,
                                        std::string_view reason)
{
    if (closeSent_ || state_ == WsSessionState::kClosed)
        return false;
    MsgBuffer out;
    std::uint32_t maskKey = 0;
    const bool forceMask = !isServer_;
    if (forceMask && !WebSocketCodec::generateMaskKey(maskKey))
        return false;
    if (!WebSocketCodec::encodeClose(out, code, reason, maskKey, forceMask))
        return false;
    closeSent_ = true;
    state_ = WsSessionState::kClosing;
    if (conn_)
    {
        if (out.readableBytes() > 0)
            conn_->send(out.peek(), out.readableBytes());
        conn_->shutdown();
    }
    return true;
}

inline void WebSocketSession::fireCloseCallback(std::uint16_t code,
                                                const std::string &reason)
{
    if (closeFired_)
        return;
    closeFired_ = true;
    state_ = WsSessionState::kClosed;
    if (closeCallback_)
        closeCallback_(shared_from_this(), code, reason);
}

inline void WebSocketSession::failAndClose()
{
    state_ = WsSessionState::kClosed;
    if (conn_)
        conn_->forceClose();
    fireCloseCallback(1006, "");
}

inline void WebSocketSession::onTransportClosed()
{
    if (state_ == WsSessionState::kClosed)
        return;
    fireCloseCallback(1006, "");
}

inline void WebSocketSession::onNewMessage(MsgBuffer *buffer)
{
    if (buffer == nullptr || state_ == WsSessionState::kClosed)
    {
        if (buffer != nullptr)
            buffer->retrieveAll();
        return;
    }
    const SessionPtr self = shared_from_this();
    WebSocketFrame frame;
    while (buffer->readableBytes() > 0)
    {
        const FrameParseStatus st = codec_.parseFrame(*buffer, frame);
        if (st == FrameParseStatus::kIncomplete)
            break;
        if (st == FrameParseStatus::kError)
        {
            failAndClose();
            return;
        }
        const MessageEvent event = assembler_.feed(frame);
        if (event == MessageEvent::kError)
        {
            failAndClose();
            return;
        }
        if (event == MessageEvent::kIncomplete)
            continue;
        if (event == MessageEvent::kMessage)
        {
            if (messageCallback_)
            {
                std::string msg = assembler_.message();
                messageCallback_(std::move(msg),
                                 assembler_.messageOpcode(),
                                 self);
            }
            continue;
        }
        // kControl: ping / pong / close, delivered immediately even when
        // a fragmented message is outstanding (assembler retains it).
        const Opcode control = assembler_.controlOpcode();
        const std::string &payload = assembler_.controlPayload();
        if (control == Opcode::kPing)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - pingWindowStart_ >= std::chrono::seconds(1))
            {
                pingWindowStart_ = now;
                pingCountInWindow_ = 0;
            }
            if (++pingCountInWindow_ > 10)
            {
                // Ping flood (drogon parity): drop the connection.
                failAndClose();
                return;
            }
            (void)sendPong(payload);
            if (controlCallback_)
                controlCallback_(self, control, payload);
            continue;
        }
        if (control == Opcode::kPong)
        {
            awaitingPong_ = false;
            if (controlCallback_)
                controlCallback_(self, control, payload);
            continue;
        }
        // Close: echo once if we did not initiate, then shut down.
        std::uint16_t code = 1005;
        std::string_view reasonView;
        const bool parsed =
            WebSocketCodec::parseClosePayload(payload, code, reasonView);
        const std::string reason =
            parsed ? std::string(reasonView) : std::string{};
        if (!closeSent_)
        {
            if (parsed && code != 1005)
            {
                (void)sendClose(code, reason);
            }
            else if (conn_)
            {
                (void)sendFrame(Opcode::kClose, {});
                closeSent_ = true;
                conn_->shutdown();
            }
        }
        if (controlCallback_)
            controlCallback_(self, control, payload);
        buffer->retrieveAll();
        fireCloseCallback(parsed ? code : 1005, reason);
        return;
    }
}

} // namespace ws
} // namespace ultrantor
