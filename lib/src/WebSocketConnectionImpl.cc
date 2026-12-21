#include "WebSocketConnectionImpl.h"

#include "HttpAppFrameworkImpl.h"
#include <drogon/JsonValue.h>
#include <drogon/utils/Utilities.h>
#include <jsonic.h>
#include <zlib.h>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>

using namespace drogon;

namespace
{
// Scratch buffers on a WebSocket connection live as long as the
// connection. Keeping the peak message capacity forever multiplies by the
// number of open connections, so anything above this band is released
// after use.
constexpr std::size_t kScratchRetainBytes = 64 * 1024;
void trimScratch(std::string &scratch)
{
    if (scratch.capacity() > kScratchRetainBytes)
        std::string().swap(scratch);
}

constexpr std::size_t kMaxWsMessageBytes = 16 * 1024 * 1024;
}  // namespace

WebSocketConnectionImpl::WebSocketConnectionImpl(
    const ultrantor::TcpConnectionPtr &conn,
    bool isServer)
    : tcpConnectionPtr_(conn),
      localAddr_(conn->localAddr()),
      peerAddr_(conn->peerAddr()),
      isServer_(isServer)
{
}

WebSocketConnectionImpl::~WebSocketConnectionImpl()
{
    if (deflateStreamReady_)
    {
        deflateEnd(&deflateStream_);
        deflateStreamReady_ = false;
    }
    if (inflateStreamReady_)
    {
        inflateEnd(&inflateStream_);
        inflateStreamReady_ = false;
    }
    shutdown();
}

void WebSocketConnectionImpl::createSession()
{
    // Called after construction (shared_from_this is only valid then).
    std::weak_ptr<WebSocketConnectionImpl> weak = shared_from_this();
    session_ = isServer_ ? ultrantor::ws::WebSocketSession::makeServerSession(
                               tcpConnectionPtr_,
                               kMaxWsMessageBytes,
                               kMaxWsMessageBytes,
                               permessageDeflate_)
                         : ultrantor::ws::WebSocketSession::makeClientSession(
                               tcpConnectionPtr_,
                               kMaxWsMessageBytes,
                               kMaxWsMessageBytes,
                               permessageDeflate_);

    session_->setMessageCallback(
        [weak](std::string &&message,
               ultrantor::ws::Opcode type,
               const ultrantor::ws::WebSocketSession::SessionPtr &) {
            if (auto thisPtr = weak.lock())
                thisPtr->onWsMessage(std::move(message), type);
        });
    session_->setControlCallback(
        [weak](const ultrantor::ws::WebSocketSession::SessionPtr &,
               ultrantor::ws::Opcode type,
               const std::string &payload) {
            if (auto thisPtr = weak.lock())
                thisPtr->onWsControl(type, payload);
        });
    session_->setCloseCallback(
        [weak](const ultrantor::ws::WebSocketSession::SessionPtr &,
               std::uint16_t,
               const std::string &) {
            if (auto thisPtr = weak.lock())
            {
                thisPtr->closeReceived_ = true;
                if (thisPtr->closeCallback_)
                    thisPtr->closeCallback_(thisPtr);
            }
        });
}

void WebSocketConnectionImpl::onWsMessage(std::string &&message,
                                          ultrantor::ws::Opcode type)
{
    WebSocketMessageType drogonType = WebSocketMessageType::Unknown;
    if (type == ultrantor::ws::Opcode::kText)
        drogonType = WebSocketMessageType::Text;
    else if (type == ultrantor::ws::Opcode::kBinary)
        drogonType = WebSocketMessageType::Binary;

    if (permessageDeflate_ && session_ &&
        session_->assembler().messageCompressed())
    {
        if (!decompressInbound(message))
        {
            LOG_ERROR << "WebSocket permessage-deflate decompression failed";
            if (session_)
                session_->forceClose();
            return;
        }
    }
    messageCallback_(std::move(message), shared_from_this(), drogonType);
}

void WebSocketConnectionImpl::onWsControl(ultrantor::ws::Opcode type,
                                          const std::string &payload)
{
    WebSocketMessageType drogonType = WebSocketMessageType::Unknown;
    switch (type)
    {
        case ultrantor::ws::Opcode::kPing:
            drogonType = WebSocketMessageType::Ping;
            break;
        case ultrantor::ws::Opcode::kPong:
            awaitingPongSince_.reset();
            drogonType = WebSocketMessageType::Pong;
            break;
        case ultrantor::ws::Opcode::kClose:
            closeReceived_ = true;
            drogonType = WebSocketMessageType::Close;
            break;
        default:
            return;
    }
    messageCallback_(std::string(payload), shared_from_this(), drogonType);
}

bool WebSocketConnectionImpl::decompressInbound(std::string &payload)
{
    std::lock_guard<std::mutex> lock(inflateMutex_);
    if (payload.size() > (std::numeric_limits<uInt>::max)())
        return false;
    if (!inflateStreamReady_)
    {
        if (inflateInit2(&inflateStream_, -15) != Z_OK)
            return false;
        inflateStreamReady_ = true;
    }
    else if (inflateReset(&inflateStream_) != Z_OK)
    {
        return false;
    }
    compressedScratch_.swap(payload);
    payload.clear();
    static constexpr unsigned char kFlushTail[4] = {0x00, 0x00, 0xFF, 0xFF};
    auto &zs = inflateStream_;
    zs.next_in =
        reinterpret_cast<Bytef *>(const_cast<char *>(compressedScratch_.data()));
    zs.avail_in = static_cast<uInt>(compressedScratch_.size());
    bool tailFed = false;
    char chunk[8192];
    bool ok = false;
    while (true)
    {
        if (zs.avail_in == 0 && !tailFed)
        {
            zs.next_in = const_cast<Bytef *>(kFlushTail);
            zs.avail_in = sizeof(kFlushTail);
            tailFed = true;
        }
        zs.next_out = reinterpret_cast<Bytef *>(chunk);
        zs.avail_out = sizeof(chunk);
        const int ret = inflate(&zs, Z_NO_FLUSH);
        const size_t produced = sizeof(chunk) - zs.avail_out;
        if (produced > 0)
        {
            if (payload.size() + produced > kMaxWsMessageBytes)
            {
                ok = false;
                break;
            }
            payload.append(chunk, produced);
        }
        if (ret == Z_STREAM_END)
        {
            ok = true;
            break;
        }
        if (ret == Z_OK)
        {
            if (zs.avail_in == 0 && tailFed)
            {
                ok = true;
                break;
            }
            if (produced == 0 && zs.avail_in != 0)
                break;
            continue;
        }
        if (ret == Z_BUF_ERROR && zs.avail_in == 0 && !tailFed)
            continue;
        break;
    }
    trimScratch(compressedScratch_);
    return ok;
}

bool WebSocketConnectionImpl::compressMessage(const char *data,
                                              size_t len,
                                              std::string &out)
{
    if (len > (std::numeric_limits<uInt>::max)())
        return false;
    std::lock_guard<std::mutex> lock(deflateMutex_);
    if (!deflateStreamReady_)
    {
        if (deflateInit2(&deflateStream_,
                         Z_BEST_SPEED,
                         Z_DEFLATED,
                         -15,
                         8,
                         Z_DEFAULT_STRATEGY) != Z_OK)
            return false;
        deflateStreamReady_ = true;
    }
    else if (deflateReset(&deflateStream_) != Z_OK)
    {
        deflateEnd(&deflateStream_);
        deflateStreamReady_ = false;
        if (deflateInit2(&deflateStream_,
                         Z_BEST_SPEED,
                         Z_DEFLATED,
                         -15,
                         8,
                         Z_DEFAULT_STRATEGY) != Z_OK)
            return false;
        deflateStreamReady_ = true;
    }
    auto &zs = deflateStream_;
    const uLong bound = deflateBound(&zs, static_cast<uLong>(len));
    if (bound > (std::numeric_limits<uInt>::max)())
    {
        out.clear();
        return false;
    }
    if (deflateScratch_.capacity() < static_cast<size_t>(bound))
    {
        deflateScratch_.reserve(static_cast<size_t>(bound));
        deflateScratch_.resize(deflateScratch_.capacity());
    }
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data));
    zs.avail_in = static_cast<uInt>(len);
    zs.next_out = reinterpret_cast<Bytef *>(deflateScratch_.data());
    zs.avail_out = static_cast<uInt>(bound);
    const int ret = deflate(&zs, Z_SYNC_FLUSH);
    const size_t produced = static_cast<size_t>(zs.total_out);
    if (ret != Z_OK || produced > static_cast<size_t>(bound))
    {
        out.clear();
        return false;
    }
    out.assign(deflateScratch_.data(), produced);
    static constexpr char kFlushTail[4] = {0x00, 0x00, static_cast<char>(0xFF),
                                           static_cast<char>(0xFF)};
    if (produced < 4 ||
        std::memcmp(out.data() + produced - 4, kFlushTail, 4) != 0)
    {
        out.clear();
        return false;
    }
    out.resize(produced - 4);
    trimScratch(deflateScratch_);
    return true;
}

void WebSocketConnectionImpl::send(const char *msg,
                                   uint64_t len,
                                   const WebSocketMessageType type)
{
    if (!session_)
    {
        if (!tcpConnectionPtr_->connected())
            return;
        createSession();
    }
    const std::string_view payload(msg, static_cast<size_t>(len));
    switch (type)
    {
        case WebSocketMessageType::Text:
        case WebSocketMessageType::Binary:
        {
            const ultrantor::ws::Opcode opcode =
                type == WebSocketMessageType::Text
                    ? ultrantor::ws::Opcode::kText
                    : ultrantor::ws::Opcode::kBinary;
            if (permessageDeflate_ && len >= kMinCompressSize &&
                len <= (std::numeric_limits<size_t>::max)())
            {
                std::string compressed;
                if (compressMessage(msg, static_cast<size_t>(len), compressed) &&
                    compressed.size() < len)
                {
                    session_->sendCompressed(opcode, compressed);
                    return;
                }
            }
            if (opcode == ultrantor::ws::Opcode::kText)
                session_->sendText(payload);
            else
                session_->sendBinary(payload);
            break;
        }
        case WebSocketMessageType::Close:
        {
            std::uint16_t code = 1000;
            std::string reason;
            if (len >= 2)
            {
                code = static_cast<std::uint16_t>(
                    (static_cast<std::uint8_t>(msg[0]) << 8) |
                    static_cast<std::uint8_t>(msg[1]));
                reason.assign(msg + 2, static_cast<size_t>(len) - 2);
            }
            session_->sendClose(code, reason);
            break;
        }
        case WebSocketMessageType::Ping:
            session_->sendPing(payload);
            break;
        case WebSocketMessageType::Pong:
            session_->sendPong(payload);
            break;
        default:
            break;
    }
}

void WebSocketConnectionImpl::send(const std::string_view msg,
                                   const WebSocketMessageType type)
{
    send(msg.data(), msg.length(), type);
}

void WebSocketConnectionImpl::sendJson(const JsonValue &json,
                                       const WebSocketMessageType type)
{
    JsonValueWriteOptions options;
    options.emitUTF8 = !app().isUnicodeEscapingUsedInJson();
    const auto &precision = app().getFloatPrecisionInJson();
    if (precision.first != 0)
    {
        options.precision = precision.first;
        options.precisionType =
            precision.second == "decimal"
                ? JsonValueWriteOptions::FloatPrecisionType::DecimalPlaces
                : JsonValueWriteOptions::FloatPrecisionType::SignificantDigits;
    }
    auto msg = json.toJsonString(options);
    send(msg.data(), msg.length(), type);
}

const ultrantor::InetAddress &WebSocketConnectionImpl::localAddr() const
{
    return localAddr_;
}

const ultrantor::InetAddress &WebSocketConnectionImpl::peerAddr() const
{
    return peerAddr_;
}

bool WebSocketConnectionImpl::connected() const
{
    return tcpConnectionPtr_->connected();
}

bool WebSocketConnectionImpl::disconnected() const
{
    return tcpConnectionPtr_->disconnected();
}

void WebSocketConnectionImpl::shutdown(const CloseCode code,
                                       const std::string &reason)
{
    // pingTimerId_ is loop-thread state; off-loop callers (including the
    // destructor when the last reference drops elsewhere) must not touch it.
    auto *loop = tcpConnectionPtr_->getLoop();
    if (loop->isInLoopThread() && pingTimerId_ != ultrantor::InvalidTimerId)
    {
        loop->invalidateTimer(pingTimerId_);
    }
    if (!tcpConnectionPtr_->connected())
        return;
    if (session_)
    {
        session_->sendClose(static_cast<std::uint16_t>(code), reason);
    }
    else
    {
        tcpConnectionPtr_->shutdown();
    }
}

void WebSocketConnectionImpl::forceClose()
{
    if (session_)
        session_->forceClose();
    else
        tcpConnectionPtr_->forceClose();
}

void WebSocketConnectionImpl::setPingMessage(
    const std::string &message,
    const std::chrono::duration<double> &interval)
{
    auto loop = tcpConnectionPtr_->getLoop();
    if (loop->isInLoopThread())
    {
        setPingMessageInLoop(std::string{message}, interval);
    }
    else
    {
        loop->queueInLoop(
            [msg = message, interval, thisPtr = shared_from_this()]() mutable {
                thisPtr->setPingMessageInLoop(std::move(msg), interval);
            });
    }
}

void WebSocketConnectionImpl::disablePing()
{
    auto loop = tcpConnectionPtr_->getLoop();
    if (loop->isInLoopThread())
    {
        disablePingInLoop();
    }
    else
    {
        loop->queueInLoop(
            [thisPtr = shared_from_this()]() { thisPtr->disablePingInLoop(); });
    }
}

void WebSocketConnectionImpl::onNewMessage(
    const ultrantor::TcpConnectionPtr &connPtr,
    ultrantor::MsgBuffer *buffer)
{
    (void)connPtr;
    if (closeReceived_)
    {
        buffer->retrieveAll();
        return;
    }
    if (!session_)
        createSession();
    session_->onNewMessage(buffer);
}

void WebSocketConnectionImpl::disablePingInLoop()
{
    awaitingPongSince_.reset();
    if (pingTimerId_ != ultrantor::InvalidTimerId)
    {
        tcpConnectionPtr_->getLoop()->invalidateTimer(pingTimerId_);
    }
}

void WebSocketConnectionImpl::setPingMessageInLoop(
    std::string &&message,
    const std::chrono::duration<double> &interval)
{
    std::weak_ptr<WebSocketConnectionImpl> weakPtr = shared_from_this();
    disablePingInLoop();
    pingTimerId_ = tcpConnectionPtr_->getLoop()->runEvery(
        interval.count(),
        [weakPtr, message = std::move(message), interval]() {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
                return;
            const auto now = std::chrono::steady_clock::now();
            if (thisPtr->awaitingPongSince_ &&
                now - *thisPtr->awaitingPongSince_ > interval * 2)
            {
                LOG_ERROR << "WebSocket pong deadline exceeded; "
                             "closing connection";
                thisPtr->awaitingPongSince_.reset();
                thisPtr->forceClose();
                return;
            }
            if (!thisPtr->awaitingPongSince_)
                thisPtr->awaitingPongSince_ = now;
            thisPtr->send(message, WebSocketMessageType::Ping);
        });
}
