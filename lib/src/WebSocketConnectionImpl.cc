#include "WebSocketConnectionImpl.h"
#include "HttpAppFrameworkImpl.h"
#include <drogon/utils/Utilities.h>
#include <json/value.h>
#include <json/writer.h>
#include <zlib.h>
#include <cstring>
#include <thread>
#include <limits>

using namespace drogon;

namespace
{
// Unaligned-safe 32-bit load/store for word-wise masking.
inline uint32_t load32(const char *p)
{
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
inline void store32(char *p, uint32_t v)
{
    std::memcpy(p, &v, sizeof(v));
}

// RFC 7693 permessage-deflate compression of one message with a
// fresh raw-deflate stream (no context takeover): Z_SYNC_FLUSH,
// then strip the trailing 00 00 FF FF empty-block marker. Level 1
// (best speed): per-message stream setup dominates for typical
// sizes, and this extension is opt-in (default off) — see header.
bool compressPermessage(const char *data, size_t len, std::string &out)
{
    if (len > (std::numeric_limits<uInt>::max)())
        return false;
    z_stream zs{};
    if (deflateInit2(&zs,
                     Z_BEST_SPEED,
                     Z_DEFLATED,
                     -15,
                     8,
                     Z_DEFAULT_STRATEGY) != Z_OK)
        return false;
    const uLong bound = deflateBound(&zs, static_cast<uLong>(len));
    if (bound > (std::numeric_limits<uInt>::max)())
    {
        deflateEnd(&zs);
        return false;
    }
    out.resize(static_cast<size_t>(bound));
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data));
    zs.avail_in = static_cast<uInt>(len);
    zs.next_out = reinterpret_cast<Bytef *>(out.data());
    zs.avail_out = static_cast<uInt>(bound);
    const int ret = deflate(&zs, Z_SYNC_FLUSH);
    const size_t produced = static_cast<size_t>(zs.total_out);
    deflateEnd(&zs);
    if (ret != Z_OK)
    {
        out.clear();
        return false;
    }
    out.resize(produced);
    static constexpr char kFlushTail[4] = {0x00, 0x00, static_cast<char>(0xFF),
                                           static_cast<char>(0xFF)};
    if (produced < 4 || std::memcmp(out.data() + produced - 4, kFlushTail, 4) != 0)
    {
        out.clear();
        return false;
    }
    out.resize(produced - 4);
    return true;
}

// Inverse of compressPermessage: re-append the stripped flush
// marker and inflate raw. Output is capped at maxOutput (the same
// configured message-size cap as the wire-side B7 limit) so a
// zip-bomb payload cannot expand without bound.
bool decompressPermessage(const std::string &compressed,
                          std::string &out,
                          size_t maxOutput)
{
    if (compressed.size() > (std::numeric_limits<uInt>::max)() - 4)
        return false;
    std::string input = compressed;
    input.append("\x00\x00\xFF\xFF", 4);
    z_stream zs{};
    if (inflateInit2(&zs, -15) != Z_OK)
        return false;
    zs.next_in = reinterpret_cast<Bytef *>(input.data());
    zs.avail_in = static_cast<uInt>(input.size());
    char chunk[8192];
    bool ok = false;
    while (true)
    {
        zs.next_out = reinterpret_cast<Bytef *>(chunk);
        zs.avail_out = sizeof(chunk);
        const int ret = inflate(&zs, Z_NO_FLUSH);
        const size_t produced = sizeof(chunk) - zs.avail_out;
        if (produced > 0)
        {
            // Invariant out.size() <= maxOutput is maintained by this
            // check, so the remaining-budget subtraction cannot
            // underflow.
            if (produced > maxOutput - out.size())
            {
                ok = false;
                break;
            }
            out.append(chunk, produced);
        }
        if (ret == Z_STREAM_END || zs.avail_in == 0)
        {
            ok = true;
            break;
        }
        if (ret != Z_OK || produced == 0)
        {
            ok = false;
            break;
        }
    }
    inflateEnd(&zs);
    return ok;
}
}  // namespace

WebSocketConnectionImpl::WebSocketConnectionImpl(
    const trantor::TcpConnectionPtr &conn,
    bool isServer)
    : tcpConnectionPtr_(conn),
      localAddr_(conn->localAddr()),
      peerAddr_(conn->peerAddr()),
      isServer_(isServer),
      usingMask_(false)
{
}

WebSocketConnectionImpl::~WebSocketConnectionImpl()
{
    shutdown();
}

void WebSocketConnectionImpl::send(const char *msg,
                                   uint64_t len,
                                   const WebSocketMessageType type)
{
    unsigned char opcode;
    if (type == WebSocketMessageType::Text)
        opcode = 1;
    else if (type == WebSocketMessageType::Binary)
        opcode = 2;
    else if (type == WebSocketMessageType::Close)
    {
        assert(len <= 125);
        opcode = 8;
    }
    else if (type == WebSocketMessageType::Ping)
    {
        assert(len <= 125);
        opcode = 9;
    }
    else if (type == WebSocketMessageType::Pong)
    {
        assert(len <= 125);
        opcode = 10;
    }
    else
    {
        opcode = 0;
        assert(0);
    }
    sendWsData(msg, len, opcode);
}

void WebSocketConnectionImpl::sendWsData(const char *msg,
                                         uint64_t len,
                                         unsigned char opcode)
{
    LOG_TRACE << "send " << len << " bytes";

    // Permessage-deflate (RFC 7693), only when negotiated: fresh
    // stream per message, no context takeover; fall back to plain
    // framing when compression does not shrink the payload.
    std::string compressed;
    const char *payload = msg;
    uint64_t payloadLen = len;
    bool rsv1 = false;
    if (permessageDeflate_ && (opcode == 1 || opcode == 2) &&
        len >= kMinCompressSize &&
        len <= (std::numeric_limits<size_t>::max)())
    {
        if (compressPermessage(msg, static_cast<size_t>(len), compressed) &&
            compressed.size() < len)
        {
            payload = compressed.data();
            payloadLen = compressed.size();
            rsv1 = true;
        }
    }

    const bool masked = !isServer_;
    const size_t headerLen =
        payloadLen <= 125 ? 2 : (payloadLen <= 65535 ? 4 : 10);
    const size_t total =
        headerLen + (masked ? 4 : 0) + static_cast<size_t>(payloadLen);

    const auto nextMask = [this]() -> uint32_t {
        uint32_t random = 0;
        if (!usingMask_.exchange(true, std::memory_order_acq_rel))
        {
            if (masks_.empty())
            {
                masks_.resize(16);
                bool status =
                    utils::secureRandomBytes(masks_.data(),
                                             masks_.size() * sizeof(uint32_t));
                if (status == false)
                {
                    LOG_ERROR << "Failed to generate random numbers for "
                                 "WebSocket mask";
                    abort();
                }
            }
            random = masks_.back();
            masks_.pop_back();
            usingMask_.store(false, std::memory_order_release);
        }
        else
        {
            bool status = utils::secureRandomBytes(&random, sizeof(random));
            if (status == false)
            {
                LOG_ERROR
                    << "Failed to generate random numbers for WebSocket mask";
                abort();
            }
        }
        return random;
    };

    // Frame prefix: [FIN|RSV1|opcode][len][ext len][mask].
    char prefix[14];
    size_t prefixLen = 0;
    prefix[prefixLen++] =
        static_cast<char>(0x80 | (rsv1 ? 0x40 : 0) | (opcode & 0x0f));
    const unsigned char maskBit = masked ? 0x80 : 0;
    if (payloadLen <= 125)
    {
        prefix[prefixLen++] = static_cast<char>(maskBit | payloadLen);
    }
    else if (payloadLen <= 65535)
    {
        prefix[prefixLen++] = static_cast<char>(maskBit | 126);
        prefix[prefixLen++] = static_cast<char>((payloadLen >> 8) & 255);
        prefix[prefixLen++] = static_cast<char>(payloadLen & 255);
    }
    else
    {
        prefix[prefixLen++] = static_cast<char>(maskBit | 127);
        for (int shift = 56; shift >= 0; shift -= 8)
            prefix[prefixLen++] =
                static_cast<char>((payloadLen >> shift) & 255);
    }
    uint32_t maskWord = 0;
    if (masked)
    {
        maskWord = nextMask();
        std::memcpy(prefix + prefixLen, &maskWord, sizeof(maskWord));
        prefixLen += sizeof(maskWord);
    }

    if (total <= 512)
    {
        // Small-frame fast path (control frames, typical small
        // messages): build on the stack, no heap allocation and no
        // zero-filling beyond the frame itself.
        char stackBuf[512];
        std::memcpy(stackBuf, prefix, prefixLen);
        char *out = stackBuf + prefixLen;
        if (masked)
        {
            size_t i = 0;
            for (; i + 4 <= payloadLen; i += 4)
                store32(out + i, load32(payload + i) ^ maskWord);
            for (; i < payloadLen; ++i)
                out[i] = static_cast<char>(payload[i] ^ prefix[prefixLen - 4 + (i % 4)]);
        }
        else if (payloadLen > 0)
        {
            std::memcpy(out, payload, static_cast<size_t>(payloadLen));
        }
        tcpConnectionPtr_->send(stackBuf, total);
        return;
    }

    // Large frames: one exact reservation, append-only (the previous
    // resize()-based construction zero-filled the whole frame before
    // overwriting it). Masked payloads are XORed in 4 KiB chunks
    // (chunk size is a multiple of the mask period, so word-wise
    // XOR stays in phase across chunk boundaries).
    std::string frame;
    frame.reserve(total);
    frame.append(prefix, prefixLen);
    if (masked)
    {
        char chunk[4096];
        size_t off = 0;
        const size_t plen = static_cast<size_t>(payloadLen);
        while (off < plen)
        {
            const size_t n = (std::min)(sizeof(chunk), plen - off);
            size_t i = 0;
            for (; i + 4 <= n; i += 4)
                store32(chunk + i, load32(payload + off + i) ^ maskWord);
            for (; i < n; ++i)
                chunk[i] = static_cast<char>(
                    payload[off + i] ^ prefix[prefixLen - 4 + (i % 4)]);
            frame.append(chunk, n);
            off += n;
        }
    }
    else
    {
        frame.append(payload, static_cast<size_t>(payloadLen));
    }
    tcpConnectionPtr_->send(std::move(frame));
}

void WebSocketConnectionImpl::send(const std::string_view msg,
                                   const WebSocketMessageType type)
{
    send(msg.data(), msg.length(), type);
}

void WebSocketConnectionImpl::sendJson(const Json::Value &json,
                                       const WebSocketMessageType type)
{
    static std::once_flag once;
    static Json::StreamWriterBuilder builder;
    std::call_once(once, []() {
        builder["commentStyle"] = "None";
        builder["indentation"] = "";
        if (!app().isUnicodeEscapingUsedInJson())
        {
            builder["emitUTF8"] = true;
        }
        auto &precision = app().getFloatPrecisionInJson();
        if (precision.first != 0)
        {
            builder["precision"] = precision.first;
            builder["precisionType"] = precision.second;
        }
    });
    auto msg = writeString(builder, json);
    send(msg.data(), msg.length(), type);
}

const trantor::InetAddress &WebSocketConnectionImpl::localAddr() const
{
    return localAddr_;
}

const trantor::InetAddress &WebSocketConnectionImpl::peerAddr() const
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

void WebSocketConnectionImpl::WebSocketConnectionImpl::shutdown(
    const CloseCode code,
    const std::string &reason)
{
    tcpConnectionPtr_->getLoop()->invalidateTimer(pingTimerId_);
    if (!tcpConnectionPtr_->connected())
        return;
    std::string message;
    message.resize(reason.length() + 2);
    auto c = htons(static_cast<unsigned short>(code));
    memcpy(&message[0], &c, 2);
    if (!reason.empty())
        memcpy(&message[2], reason.data(), reason.length());
    send(message, WebSocketMessageType::Close);
    tcpConnectionPtr_->shutdown();
}

void WebSocketConnectionImpl::WebSocketConnectionImpl::forceClose()
{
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

bool WebSocketMessageParser::parse(trantor::MsgBuffer *buffer, bool isServer)
{
    gotAll_ = false;
    while (buffer->readableBytes() >= 2)
    {
        const unsigned char firstByte =
            static_cast<unsigned char>((*buffer)[0]);
        const bool rsv1 = (firstByte & 0x40) != 0;
        if ((firstByte & 0x30) != 0)
        {
            LOG_ERROR << "Bad frame: RSV2/RSV3 set without an extension";
            return false;
        }
        if (rsv1 && !permessageDeflate_)
        {
            LOG_ERROR << "Bad frame: RSV1 set but permessage-deflate "
                         "not negotiated";
            return false;
        }
        unsigned char opcode = (*buffer)[0] & 0x0f;
        bool isControlFrame = false;
        WebSocketMessageType frameType = WebSocketMessageType::Unknown;
        switch (opcode)
        {
            case 0:
                LOG_TRACE << "continuation frame";
                break;
            case 1:
                frameType = WebSocketMessageType::Text;
                break;
            case 2:
                frameType = WebSocketMessageType::Binary;
                break;
            case 8:
                frameType = WebSocketMessageType::Close;
                isControlFrame = true;
                break;
            case 9:
                frameType = WebSocketMessageType::Ping;
                isControlFrame = true;
                break;
            case 10:
                frameType = WebSocketMessageType::Pong;
                isControlFrame = true;
                break;
            default:
                LOG_ERROR << "Unknown frame type";
                return false;
                break;
        }
        if (rsv1)
        {
            // RFC 7693: RSV1 only on the first frame of a data
            // message, never on control or continuation frames.
            if (isControlFrame || (opcode != 1 && opcode != 2))
            {
                LOG_ERROR << "Bad frame: RSV1 on non-first data frame";
                return false;
            }
            compressedMessage_ = true;
        }
        if (!isControlFrame && ((opcode == 0) != fragmented_))
        {
            LOG_ERROR << "Bad frame: invalid continuation sequence";
            return false;
        }

        bool isFin = (((*buffer)[0] & 0x80) == 0x80);
        if (!isFin && isControlFrame)
        {
            LOG_ERROR << "Bad frame: all control frames MUST NOT be fragmented";
            return false;
        }
        auto secondByte = (*buffer)[1];
        size_t length = secondByte & 127;
        int isMasked = (secondByte & 0x80);
        if (isMasked != 0)
        {
            LOG_TRACE << "data encoded!";
        }
        else
        {
            LOG_TRACE << "plain data";
            if (isServer)
            {
                LOG_ERROR << "Bad frame: client frames MUST be masked";
                buffer->retrieveAll();
                return false;
            }
        }
        size_t indexFirstMask = 2;

        if (length == 126)
        {
            indexFirstMask = 4;
        }
        else if (length == 127)
        {
            indexFirstMask = 10;
        }
        if (indexFirstMask > 2)
        {
            if (buffer->readableBytes() < indexFirstMask)
            {
                return true;
            }
            if (isControlFrame)
            {
                LOG_ERROR << "Bad frame: all control frames MUST have a "
                             "payload length "
                             "of 125 bytes or less";
                return false;
            }
            if (indexFirstMask == 4)
            {
                length = (unsigned char)(*buffer)[2];
                length = (length << 8) + (unsigned char)(*buffer)[3];
            }
            else if (indexFirstMask == 10)
            {
                length = 0;
                for (int i = 2; i <= 9; ++i)
                {
                    if (length > ((std::numeric_limits<size_t>::max)() >> 8))
                    {
                        LOG_ERROR
                            << "Payload length too large to handle safely";
                        return false;
                    }
                    length = (length << 8) + (unsigned char)(*buffer)[i];
                }
            }
            else
            {
                LOG_ERROR << "Websock parsing failed!";
                return false;
            }
        }
        if (!isControlFrame)
        {
            auto maxSize = HttpAppFrameworkImpl::instance()
                               .getClientMaxWebSocketMessageSize();
            if (length > maxSize || message_.length() > maxSize - length)
            {
                LOG_ERROR << "The size of the WebSocket message is too large!";
                buffer->retrieveAll();
                return false;
            }
        }
        if (frameType == WebSocketMessageType::Close && length == 1)
        {
            LOG_ERROR << "Bad frame: Close payload has only one byte";
            return false;
        }
        size_t headerLen = indexFirstMask + (isMasked != 0 ? 4 : 0);
        if (buffer->readableBytes() < headerLen ||
            length > buffer->readableBytes() - headerLen)
        {
            return true;
        }

        std::string &payload = isControlFrame ? completedMessage_ : message_;
        if (isControlFrame)
        {
            payload.clear();
        }
        auto rawData = buffer->peek() + headerLen;
        if (isMasked != 0)
        {
            auto masks = buffer->peek() + indexFirstMask;
            auto oldLen = payload.length();
            // Reserve-aware growth: avoids reallocation copies on
            // fragmented messages when capacity is already sufficient
            // (std::string growth is amortized either way, this just
            // makes the common single-frame case exact-sized).
            if (payload.capacity() < oldLen + length)
                payload.reserve(oldLen + length);
            payload.resize(oldLen + length);
            const uint32_t maskWord = load32(masks);
            char *out = payload.data() + oldLen;
            size_t i = 0;
            for (; i + 4 <= length; i += 4)
                store32(out + i, load32(rawData + i) ^ maskWord);
            for (; i < length; ++i)
                out[i] = static_cast<char>(rawData[i] ^ masks[i % 4]);
        }
        else
        {
            if (payload.capacity() < payload.length() + length)
                payload.reserve(payload.length() + length);
            payload.append(rawData, length);
        }
        buffer->retrieve(headerLen + length);

        if (isControlFrame)
        {
            if (frameType == WebSocketMessageType::Close &&
                payload.size() > 2 &&
                !utils::isValidUTF8(std::string_view(payload).substr(2)))
            {
                LOG_ERROR << "Bad frame: invalid UTF-8 in Close reason";
                return false;
            }
            completedType_ = frameType;
            gotAll_ = true;
            return true;
        }
        if (opcode != 0)
        {
            type_ = frameType;
        }
        fragmented_ = !isFin;
        if (isFin)
        {
            if (compressedMessage_)
            {
                compressedMessage_ = false;
                std::string decompressed;
                const auto maxOutput = HttpAppFrameworkImpl::instance()
                                           .getClientMaxWebSocketMessageSize();
                if (!decompressPermessage(message_, decompressed, maxOutput))
                {
                    LOG_ERROR << "Bad frame: permessage-deflate "
                                 "decompression failed or exceeded size cap";
                    return false;
                }
                message_.swap(decompressed);
            }
            if (type_ == WebSocketMessageType::Text &&
                !utils::isValidUTF8(message_))
            {
                LOG_ERROR << "Bad frame: invalid UTF-8 in text message";
                return false;
            }
            completedMessage_.swap(message_);
            completedType_ = type_;
            gotAll_ = true;
            return true;
        }
    }
    return true;
}

void WebSocketConnectionImpl::onNewMessage(
    const trantor::TcpConnectionPtr &connPtr,
    trantor::MsgBuffer *buffer)
{
    auto self = shared_from_this();
    if (closeReceived_)
    {
        buffer->retrieveAll();
        return;
    }
    while (buffer->readableBytes() > 0)
    {
        auto success = parser_.parse(buffer, isServer_);
        if (success)
        {
            std::string message;
            WebSocketMessageType type;
            if (parser_.gotAll(message, type))
            {
                if (type == WebSocketMessageType::Ping)
                {
                    const auto now = std::chrono::steady_clock::now();
                    if (now - pingWindowStart_ >= kPingWindow)
                    {
                        pingWindowStart_ = now;
                        pingCountInWindow_ = 0;
                    }
                    if (++pingCountInWindow_ > kMaxPingsPerWindow)
                    {
                        LOG_ERROR << "WebSocket ping rate limit exceeded; "
                                     "closing connection";
                        buffer->retrieveAll();
                        forceClose();
                        return;
                    }
                    send(message, WebSocketMessageType::Pong);
                }
                else if (type == WebSocketMessageType::Pong)
                {
                    awaitingPongSince_.reset();
                }
                else if (type == WebSocketMessageType::Close)
                {
                    closeReceived_ = true;
                    if (connPtr->connected())
                    {
                        send(message, WebSocketMessageType::Close);
                    }
                    connPtr->shutdown();
                }
                else if (type == WebSocketMessageType::Unknown)
                {
                    return;
                }
                messageCallback_(std::move(message), self, type);
                if (type == WebSocketMessageType::Close)
                {
                    buffer->retrieveAll();
                    return;
                }
            }
            else
            {
                return;
            }
        }
        else
        {
            connPtr->shutdown();
            return;
        }
    }
    return;
}

void WebSocketConnectionImpl::disablePingInLoop()
{
    awaitingPongSince_.reset();
    if (pingTimerId_ != trantor::InvalidTimerId)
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
