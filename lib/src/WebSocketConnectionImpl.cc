#include "WebSocketConnectionImpl.h"
#include "HttpAppFrameworkImpl.h"
#include <drogon/utils/Utilities.h>
#include <drogon/JsonValue.h>
#include <zlib.h>
#include <jsonic.h>
#include <cstring>
#include <optional>
#include <thread>
#include <limits>
#if (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || \
     defined(_M_IX86)) && \
    (defined(__GNUC__) || defined(__clang__) || defined(__AVX2__))
#define DROGON_WS_AVX2_BODY 1
#include <immintrin.h>
#if defined(_MSC_VER) && !defined(__GNUC__) && !defined(__clang__)
#include <intrin.h>
#endif
#endif

using namespace drogon;

namespace
{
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
#if defined(DROGON_WS_AVX2_BODY)
inline bool detectAvx2Support()
{
#if defined(_MSC_VER) && !defined(__GNUC__) && !defined(__clang__)
    int regs[4] = {0, 0, 0, 0};
    __cpuidex(regs, 1);
    const unsigned int ecx = static_cast<unsigned int>(regs[2]);
    const bool hasAvx = (ecx & (1u << 28)) != 0;
    const bool hasOsxSave = (ecx & (1u << 27)) != 0;
    if (!hasAvx || !hasOsxSave)
        return false;
    if ((_xgetbv(0) & 0x6u) != 0x6u)
        return false;
    __cpuidex(regs, 7);
    return (static_cast<unsigned int>(regs[1]) & (1u << 5)) != 0;
#else
    return __builtin_cpu_supports("avx2") != 0;
#endif
}
inline bool cpuHasAvx2()
{
    static const bool hasAvx2 = detectAvx2Support();
    return hasAvx2;
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("avx2")))
#endif
inline size_t applyMaskAvx2Blocks(char *out,
                                  const char *in,
                                  size_t len,
                                  uint32_t maskWord)
{
    const __m256i mask = _mm256_set1_epi32(static_cast<int>(maskWord));
    size_t i = 0;
    for (; i + 32 <= len; i += 32)
    {
        const __m256i data = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(in + i));
        const __m256i xored = _mm256_xor_si256(data, mask);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + i), xored);
    }
    return i;
}
#endif
inline void applyWebSocketMask(char *out,
                               const char *in,
                               size_t len,
                               uint32_t maskWord,
                               const unsigned char *maskBytes)
{
    size_t i = 0;
#if defined(DROGON_WS_AVX2_BODY)
    if (len >= 32 && cpuHasAvx2())
    {
        i = applyMaskAvx2Blocks(out, in, len, maskWord);
    }
#endif
    for (; i + 4 <= len; i += 4)
        store32(out + i, load32(in + i) ^ maskWord);
    for (; i < len; ++i)
        out[i] = static_cast<char>(in[i] ^ maskBytes[i % 4]);
}
inline bool isValidUtf8Text(const char *data, size_t len)
{
    if (len >= 64)
        return jsonic::validate_utf8(data, len);
    return utils::isValidUTF8(std::string_view(data, len));
}
// RFC 6455 §7.4.1: a close frame's status code must be one of the
// registered codes. 0-999 (reserved/protocol), 1004-1006, 1015 and
// unassigned values above 4999 must not appear on the wire; 3000-4999
// are registered for libraries/frameworks. An invalid code used to be
// echoed back to the sender verbatim.
inline bool isValidWebSocketCloseCode(uint16_t code)
{
    switch (code)
    {
        case 1000:
        case 1001:
        case 1002:
        case 1003:
        case 1007:
        case 1008:
        case 1009:
        case 1010:
        case 1011:
            return true;
        default:
            return code >= 3000 && code <= 4999;
    }
}
}

WebSocketMessageParser::~WebSocketMessageParser()
{
    if (inflateStreamReady_)
    {
        inflateEnd(&inflateStream_);
        inflateStreamReady_ = false;
    }
}

bool WebSocketMessageParser::decompressMessage(size_t maxOutput)
{
    if (message_.size() > (std::numeric_limits<uInt>::max)())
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
    compressedScratch_.swap(message_);
    message_.clear();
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
            if (produced > maxOutput - message_.size())
            {
                ok = false;
                break;
            }
            message_.append(chunk, produced);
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
    if (produced < 4 || std::memcmp(out.data() + produced - 4, kFlushTail, 4) != 0)
    {
        out.clear();
        return false;
    }
    out.resize(produced - 4);
    return true;
}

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
    std::string compressed;
    const char *payload = msg;
    uint64_t payloadLen = len;
    bool rsv1 = false;
    if (permessageDeflate_ && (opcode == 1 || opcode == 2) &&
        len >= kMinCompressSize &&
        len <= (std::numeric_limits<size_t>::max)())
    {
        if (compressMessage(msg, static_cast<size_t>(len), compressed) &&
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

    const auto nextMask = [this]() -> std::optional<uint32_t> {
        std::lock_guard<std::mutex> lock(maskMutex_);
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
                masks_.clear();
                return std::nullopt;
            }
        }
        const uint32_t random = masks_.back();
        masks_.pop_back();
        return random;
    };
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
        const auto maskOpt = nextMask();
        if (!maskOpt)
        {
            LOG_ERROR << "WebSocket: closing connection, cannot generate "
                         "masking key";
            forceClose();
            return;
        }
        maskWord = *maskOpt;
        std::memcpy(prefix + prefixLen, &maskWord, sizeof(maskWord));
        prefixLen += sizeof(maskWord);
    }

    if (!masked)
    {
        // Gather the stack header and the caller's payload directly:
        // sendv consumes the slices synchronously (they are written
        // or copied into send nodes before returning), so no payload
        // copy and no heap-allocated slice vector are needed at any
        // size. This also drops the extra stack memcpy the <=512
        // single-buffer path used to do for small server frames.
        ultrantor::IoSlice slices[2];
        slices[0] = ultrantor::IoSlice{prefix, prefixLen};
        std::size_t sliceCount = 1;
        if (payloadLen > 0)
        {
            slices[1] = ultrantor::IoSlice{payload,
                                           static_cast<size_t>(payloadLen)};
            sliceCount = 2;
        }
        tcpConnectionPtr_->sendv(slices, sliceCount);
        return;
    }
    if (total <= 512)
    {
        char stackBuf[512];
        std::memcpy(stackBuf, prefix, prefixLen);
        applyWebSocketMask(stackBuf + prefixLen,
                           payload,
                           static_cast<size_t>(payloadLen),
                           maskWord,
                           reinterpret_cast<const unsigned char *>(
                               prefix + prefixLen - 4));
        tcpConnectionPtr_->send(stackBuf, total);
        return;
    }
    if (!tcpConnectionPtr_->isSSLConnection())
    {
        std::lock_guard<std::recursive_mutex> lock(maskedScratchMutex_);
        // Keep size == capacity (grown once, like deflateScratch_):
        // resize(payloadLen) here would value-initialize the whole
        // payload with a memset that the mask pass then overwrites.
        if (maskedScratch_.capacity() < static_cast<size_t>(payloadLen))
        {
            maskedScratch_.reserve(static_cast<size_t>(payloadLen));
            maskedScratch_.resize(maskedScratch_.capacity());
        }
        applyWebSocketMask(maskedScratch_.data(),
                           payload,
                           static_cast<size_t>(payloadLen),
                           maskWord,
                           reinterpret_cast<const unsigned char *>(
                               prefix + prefixLen - 4));
        ultrantor::IoSlice slices[2] = {
            ultrantor::IoSlice{prefix, prefixLen},
            ultrantor::IoSlice{maskedScratch_.data(),
                               static_cast<size_t>(payloadLen)}};
        tcpConnectionPtr_->sendv(slices, 2);
        return;
    }
    std::string frame;
    frame.resize(total);
    std::memcpy(frame.data(), prefix, prefixLen);
    applyWebSocketMask(frame.data() + prefixLen,
                       payload,
                       static_cast<size_t>(payloadLen),
                       maskWord,
                       reinterpret_cast<const unsigned char *>(
                           prefix + prefixLen - 4));
    tcpConnectionPtr_->send(std::move(frame));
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

bool WebSocketMessageParser::parse(ultrantor::MsgBuffer *buffer, bool isServer)
{
    gotAll_ = false;
    while (buffer->readableBytes() >= 2)
    {
        const char *hdr = buffer->peek();
        const unsigned char firstByte =
            static_cast<unsigned char>(hdr[0]);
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
        unsigned char opcode = firstByte & 0x0f;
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
            if (isControlFrame || (opcode != 1 && opcode != 2))
            {
                LOG_ERROR << "Bad frame: RSV1 on non-first data frame";
                return false;
            }
            compressedMessage_ = true;
        }
        else if (opcode == 1 || opcode == 2)
        {
            compressedMessage_ = false;
        }
        if (!isControlFrame && ((opcode == 0) != fragmented_))
        {
            LOG_ERROR << "Bad frame: invalid continuation sequence";
            return false;
        }

        bool isFin = ((firstByte & 0x80) != 0);
        if (!isFin && isControlFrame)
        {
            LOG_ERROR << "Bad frame: all control frames MUST NOT be fragmented";
            return false;
        }
        auto secondByte = hdr[1];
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
                length = (unsigned char)hdr[2];
                length = (length << 8) + (unsigned char)hdr[3];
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
                    length = (length << 8) + (unsigned char)hdr[i];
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
        const auto oldLen = payload.length();
        const size_t needed = oldLen + length;
        if (payload.capacity() < needed)
        {
            // Grow geometrically (1.5x) so a fragmented message does
            // not reallocate and re-copy its prefix on every
            // fragment; a first frame (oldLen == 0, capacity possibly
            // retained from an earlier swap) reserves exactly what
            // it needs when that is larger.
            const size_t cap = payload.capacity();
            const size_t grown = cap + cap / 2;
            payload.reserve(grown > needed ? grown : needed);
        }
        if (isMasked != 0)
        {
            auto masks = buffer->peek() + indexFirstMask;
            const uint32_t maskWord = load32(masks);
            if (oldLen == 0)
            {
                // resize(length) would value-initialize the fresh
                // bytes (a memset pass) right before the mask
                // overwrites every one of them. Write the masked
                // payload directly into its final home instead.
#if defined(__cpp_lib_string_resize_and_overwrite) && \
    __cpp_lib_string_resize_and_overwrite >= 202110L
                payload.resize_and_overwrite(
                    length,
                    [rawData, length, maskWord, masks](
                        char *p, std::size_t) noexcept {
                        applyWebSocketMask(
                            p,
                            rawData,
                            length,
                            maskWord,
                            reinterpret_cast<const unsigned char *>(masks));
                        return length;
                    });
#else
                payload.resize(length);
                applyWebSocketMask(
                    payload.data(),
                    rawData,
                    length,
                    maskWord,
                    reinterpret_cast<const unsigned char *>(masks));
#endif
            }
            else
            {
                // Fragment continuation: append has no
                // value-initialization pass; unmask in place in the
                // just-appended region (the SIMD/scalar loops are
                // safe with out == in).
                payload.append(rawData, length);
                applyWebSocketMask(payload.data() + oldLen,
                                   payload.data() + oldLen,
                                   length,
                                   maskWord,
                                   reinterpret_cast<const unsigned char *>(
                                       masks));
            }
        }
        else
        {
            payload.append(rawData, length);
        }
        buffer->retrieve(headerLen + length);

        if (isControlFrame)
        {
            if (frameType == WebSocketMessageType::Close &&
                payload.size() >= 2)
            {
                // A one-byte payload was rejected earlier; here the
                // first two payload bytes are the close status code.
                const uint16_t closeCode = static_cast<uint16_t>(
                    ((static_cast<unsigned char>(payload[0])) << 8) |
                    static_cast<unsigned char>(payload[1]));
                if (!isValidWebSocketCloseCode(closeCode))
                {
                    LOG_ERROR << "Bad frame: invalid WebSocket close code "
                              << closeCode;
                    return false;
                }
            }
            if (frameType == WebSocketMessageType::Close &&
                payload.size() > 2 &&
                !isValidUtf8Text(payload.data() + 2, payload.size() - 2))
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
                const auto maxOutput = HttpAppFrameworkImpl::instance()
                                           .getClientMaxWebSocketMessageSize();
                if (!decompressMessage(maxOutput))
                {
                    LOG_ERROR << "Bad frame: permessage-deflate "
                                 "decompression failed or exceeded size cap";
                    return false;
                }
            }
            if (type_ == WebSocketMessageType::Text &&
                !isValidUtf8Text(message_.data(), message_.size()))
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
    const ultrantor::TcpConnectionPtr &connPtr,
    ultrantor::MsgBuffer *buffer)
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
