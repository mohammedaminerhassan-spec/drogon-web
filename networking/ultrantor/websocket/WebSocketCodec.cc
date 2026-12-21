#include <ultrantor/websocket/WebSocketCodec.h>
#include <ultrantor/http/PicoScan.h>
#include <ultrantor/utils/Utilities.h>
#include <cstring>
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || \
    defined(_M_IX86)
#include <immintrin.h>
#if defined(__GNUC__) || defined(__clang__) || defined(__AVX2__)
#define ULTRANTOR_WS_RUNTIME_AVX2 1
#endif
#endif

namespace ultrantor
{
namespace ws
{
#if defined(ULTRANTOR_WS_RUNTIME_AVX2)
namespace
{
inline bool wsCpuHasAvx2() noexcept
{
#if defined(__AVX2__)
    return true;
#elif defined(__GNUC__) || defined(__clang__)
    static const bool hasAvx2 = __builtin_cpu_supports("avx2") != 0;
    return hasAvx2;
#else
    return false;
#endif
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("avx2")))
#endif
inline std::size_t applyMaskAvx2Blocks(char *data,
                                       std::size_t len,
                                       std::uint32_t mask32) noexcept
{
    const __m256i vmask = _mm256_set1_epi32(static_cast<int>(mask32));
    std::size_t i = 0;
    while (i + 32 <= len)
    {
        __m256i v = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(data + i));
        v = _mm256_xor_si256(v, vmask);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(data + i), v);
        i += 32;
    }
    return i;
}
}
#endif

namespace
{
// Validates a fully unmasked close payload: not exactly 1 byte, code
// legal on the wire, reason (if any) valid UTF-8.
bool validateClosePayload(std::string_view payload) noexcept
{
    if (payload.size() == 1)
        return false;
    if (payload.size() < 2)
        return true;
    const auto code = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(static_cast<unsigned char>(payload[0]))
         << 8) |
        static_cast<std::uint16_t>(static_cast<unsigned char>(payload[1])));
    if (!WebSocketCodec::isValidCloseCode(code))
        return false;
    return WebSocketCodec::isValidUtf8(payload.substr(2));
}
} // namespace

bool WebSocketCodec::isKnownOpcode(std::uint8_t op) noexcept
{
    return op <= 0x2 || (op >= 0x8 && op <= 0xA);
}

void WebSocketCodec::applyMask(char *data,
                               std::size_t len,
                               std::uint32_t maskKey) noexcept
{
    if (len == 0)
        return;
    const std::uint8_t k[4] = {
        static_cast<std::uint8_t>((maskKey >> 24) & 0xFF),
        static_cast<std::uint8_t>((maskKey >> 16) & 0xFF),
        static_cast<std::uint8_t>((maskKey >> 8) & 0xFF),
        static_cast<std::uint8_t>(maskKey & 0xFF)};

    std::size_t i = 0;
    if (len >= 8)
    {
        const std::uint32_t mask32 =
            static_cast<std::uint32_t>(k[0]) |
            (static_cast<std::uint32_t>(k[1]) << 8) |
            (static_cast<std::uint32_t>(k[2]) << 16) |
            (static_cast<std::uint32_t>(k[3]) << 24);
#if defined(ULTRANTOR_WS_RUNTIME_AVX2)
        if (len >= 32 && wsCpuHasAvx2())
        {
            i = applyMaskAvx2Blocks(data, len, mask32);
        }
#endif
#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
        if (i + 16 <= len)
        {
            const __m128i vmask128 = _mm_set1_epi32(static_cast<int>(mask32));
            while (i + 16 <= len)
            {
                __m128i v = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(data + i));
                v = _mm_xor_si128(v, vmask128);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(data + i), v);
                i += 16;
            }
        }
#endif
        const std::uint64_t mask64 =
            static_cast<std::uint64_t>(mask32) |
            (static_cast<std::uint64_t>(mask32) << 32);
        while (i + 8 <= len)
        {
            std::uint64_t word = 0;
            std::memcpy(&word, data + i, 8);
            word ^= mask64;
            std::memcpy(data + i, &word, 8);
            i += 8;
        }
    }
    for (; i < len; ++i)
    {
        data[i] = static_cast<char>(static_cast<std::uint8_t>(data[i]) ^
                                    k[i & 3]);
    }
}

FrameParseStatus WebSocketCodec::parseFrame(MsgBuffer &buf,
                                            WebSocketFrame &outFrame)
{
    const std::size_t avail = buf.readableBytes();
    if (avail < 2)
        return FrameParseStatus::kIncomplete;

    const auto *p = reinterpret_cast<const std::uint8_t *>(buf.peek());
    const bool fin = (p[0] & 0x80) != 0;
    const std::uint8_t rsv = (p[0] & 0x70);
    const std::uint8_t op = (p[0] & 0x0F);
    const bool masked = (p[1] & 0x80) != 0;
    const std::uint8_t len7 = (p[1] & 0x7F);

    const bool rsv1 = (rsv & 0x40) != 0;
    if ((rsv & 0x30) != 0 || !isKnownOpcode(op))
        return FrameParseStatus::kError;
    // RSV1 (permessage-deflate) is only legal, when negotiated, on the
    // first text/binary frame of a message - never on control frames or
    // continuations. RSV2/RSV3 are always rejected (no extensions here).
    if (rsv1 && (!allowRsv1_ || op == 0x0 || op >= 0x8))
        return FrameParseStatus::kError;
    if ((requireMask_ && !masked) || (!requireMask_ && masked))
        return FrameParseStatus::kError;

    std::size_t headerLen = 2;
    std::uint64_t payloadLen = len7;
    if (len7 == 126)
    {
        if (avail < 4)
            return FrameParseStatus::kIncomplete;
        payloadLen = (static_cast<std::uint64_t>(p[2]) << 8) |
                     static_cast<std::uint64_t>(p[3]);
        // RFC 6455 5.2: the minimal number of bytes must be used; reject
        // non-minimal 16-bit encodings to avoid strict-peer differentials.
        if (payloadLen <= 125)
            return FrameParseStatus::kError;
        headerLen = 4;
    }
    else if (len7 == 127)
    {
        if (avail < 10)
            return FrameParseStatus::kIncomplete;
        payloadLen = 0;
        for (int i = 0; i < 8; ++i)
        {
            payloadLen = (payloadLen << 8) | p[2 + i];
        }
        if ((payloadLen & (1ULL << 63)) != 0)
            return FrameParseStatus::kError;
        if (payloadLen <= 0xFFFF)
            return FrameParseStatus::kError;
        headerLen = 10;
    }

    if (payloadLen > maxPayloadBytes_)
        return FrameParseStatus::kError;

    if (op >= 0x8 && (!fin || payloadLen > 125))
        return FrameParseStatus::kError;

    std::uint32_t maskKey = 0;
    if (masked)
    {
        if (avail < headerLen + 4)
            return FrameParseStatus::kIncomplete;
        maskKey = (static_cast<std::uint32_t>(p[headerLen]) << 24) |
                  (static_cast<std::uint32_t>(p[headerLen + 1]) << 16) |
                  (static_cast<std::uint32_t>(p[headerLen + 2]) << 8) |
                  static_cast<std::uint32_t>(p[headerLen + 3]);
        headerLen += 4;
    }

    const std::size_t totalFrameLen =
        headerLen + static_cast<std::size_t>(payloadLen);
    if (avail < totalFrameLen)
        return FrameParseStatus::kIncomplete;

    outFrame.fin = fin;
    outFrame.opcode = static_cast<Opcode>(op);
    outFrame.rsv1 = rsv1;
    if (payloadLen == 0)
    {
        outFrame.payload = TemporaryBuffer{};
    }
    else if (!outFrame.payload.resizeInPlace(
                 static_cast<std::size_t>(payloadLen)))
    {
        outFrame.payload =
            TemporaryBuffer(static_cast<std::size_t>(payloadLen));
    }
    if (payloadLen > 0)
    {
        std::memcpy(outFrame.payload.getWrite(),
                    buf.peek() + headerLen,
                    static_cast<std::size_t>(payloadLen));
        if (masked)
        {
            applyMask(outFrame.payload.getWrite(),
                      static_cast<std::size_t>(payloadLen),
                      maskKey);
        }
    }
    // Close payloads are validated after unmasking (the payload now sits
    // in outFrame.payload). On kError the frame is not consumed; callers
    // must treat parse errors as connection-terminal.
    if (op == 0x8 && !validateClosePayload(outFrame.payload.view()))
        return FrameParseStatus::kError;
    buf.retrieve(totalFrameLen);
    return FrameParseStatus::kComplete;
}

FrameParseStatus WebSocketCodec::parseFrameInPlace(
    MsgBuffer &buf,
    WebSocketFrameView &outFrame,
    std::size_t &consumedBytes)
{
    consumedBytes = 0;
    const std::size_t avail = buf.readableBytes();
    if (avail < 2)
        return FrameParseStatus::kIncomplete;

    const auto *p = reinterpret_cast<const std::uint8_t *>(buf.peek());
    const bool fin = (p[0] & 0x80) != 0;
    const std::uint8_t rsv = (p[0] & 0x70);
    const std::uint8_t op = (p[0] & 0x0F);
    const bool masked = (p[1] & 0x80) != 0;
    const std::uint8_t len7 = (p[1] & 0x7F);

    const bool rsv1 = (rsv & 0x40) != 0;
    if ((rsv & 0x30) != 0 || !isKnownOpcode(op))
        return FrameParseStatus::kError;
    if (rsv1 && (!allowRsv1_ || op == 0x0 || op >= 0x8))
        return FrameParseStatus::kError;
    if ((requireMask_ && !masked) || (!requireMask_ && masked))
        return FrameParseStatus::kError;

    std::size_t headerLen = 2;
    std::uint64_t payloadLen = len7;
    if (len7 == 126)
    {
        if (avail < 4)
            return FrameParseStatus::kIncomplete;
        payloadLen = (static_cast<std::uint64_t>(p[2]) << 8) |
                     static_cast<std::uint64_t>(p[3]);
        if (payloadLen <= 125)
            return FrameParseStatus::kError;
        headerLen = 4;
    }
    else if (len7 == 127)
    {
        if (avail < 10)
            return FrameParseStatus::kIncomplete;
        payloadLen = 0;
        for (int i = 0; i < 8; ++i)
        {
            payloadLen = (payloadLen << 8) | p[2 + i];
        }
        if ((payloadLen & (1ULL << 63)) != 0 || payloadLen <= 0xFFFF)
            return FrameParseStatus::kError;
        headerLen = 10;
    }

    if (payloadLen > maxPayloadBytes_)
        return FrameParseStatus::kError;
    if (op >= 0x8 && (!fin || payloadLen > 125))
        return FrameParseStatus::kError;

    std::uint32_t maskKey = 0;
    if (masked)
    {
        if (avail < headerLen + 4)
            return FrameParseStatus::kIncomplete;
        maskKey = (static_cast<std::uint32_t>(p[headerLen]) << 24) |
                  (static_cast<std::uint32_t>(p[headerLen + 1]) << 16) |
                  (static_cast<std::uint32_t>(p[headerLen + 2]) << 8) |
                  static_cast<std::uint32_t>(p[headerLen + 3]);
        headerLen += 4;
    }

    const std::size_t totalFrameLen =
        headerLen + static_cast<std::size_t>(payloadLen);
    if (avail < totalFrameLen)
        return FrameParseStatus::kIncomplete;

    char *payloadPtr = const_cast<char *>(buf.peek()) + headerLen;
    if (payloadLen > 0 && masked && maskKey != 0)
    {
        applyMask(payloadPtr,
                  static_cast<std::size_t>(payloadLen),
                  maskKey);
    }

    const std::string_view payloadView =
        payloadLen > 0
            ? std::string_view(payloadPtr,
                               static_cast<std::size_t>(payloadLen))
            : std::string_view{};
    if (op == 0x8 && !validateClosePayload(payloadView))
        return FrameParseStatus::kError;

    outFrame.fin = fin;
    outFrame.opcode = static_cast<Opcode>(op);
    outFrame.rsv1 = rsv1;
    outFrame.payload = payloadView;
    consumedBytes = totalFrameLen;
    return FrameParseStatus::kComplete;
}

FrameParseStatus WebSocketCodec::parseFrame(TemporaryBuffer &input,
                                            WebSocketFrame &outFrame)
{
    const std::size_t avail = input.size();
    if (avail < 2)
        return FrameParseStatus::kIncomplete;

    const auto *p = reinterpret_cast<const std::uint8_t *>(input.get());
    const bool fin = (p[0] & 0x80) != 0;
    const std::uint8_t rsv = (p[0] & 0x70);
    const std::uint8_t op = (p[0] & 0x0F);
    const bool masked = (p[1] & 0x80) != 0;
    const std::uint8_t len7 = (p[1] & 0x7F);

    const bool rsv1 = (rsv & 0x40) != 0;
    if ((rsv & 0x30) != 0 || !isKnownOpcode(op))
        return FrameParseStatus::kError;
    // RSV1 (permessage-deflate) is only legal, when negotiated, on the
    // first text/binary frame of a message - never on control frames or
    // continuations. RSV2/RSV3 are always rejected (no extensions here).
    if (rsv1 && (!allowRsv1_ || op == 0x0 || op >= 0x8))
        return FrameParseStatus::kError;
    if ((requireMask_ && !masked) || (!requireMask_ && masked))
        return FrameParseStatus::kError;

    std::size_t headerLen = 2;
    std::uint64_t payloadLen = len7;
    if (len7 == 126)
    {
        if (avail < 4)
            return FrameParseStatus::kIncomplete;
        payloadLen = (static_cast<std::uint64_t>(p[2]) << 8) |
                     static_cast<std::uint64_t>(p[3]);
        // RFC 6455 5.2: the minimal number of bytes must be used; reject
        // non-minimal 16-bit encodings to avoid strict-peer differentials.
        if (payloadLen <= 125)
            return FrameParseStatus::kError;
        headerLen = 4;
    }
    else if (len7 == 127)
    {
        if (avail < 10)
            return FrameParseStatus::kIncomplete;
        payloadLen = 0;
        for (int i = 0; i < 8; ++i)
        {
            payloadLen = (payloadLen << 8) | p[2 + i];
        }
        if ((payloadLen & (1ULL << 63)) != 0)
            return FrameParseStatus::kError;
        if (payloadLen <= 0xFFFF)
            return FrameParseStatus::kError;
        headerLen = 10;
    }

    if (payloadLen > maxPayloadBytes_)
        return FrameParseStatus::kError;
    if (op >= 0x8 && (!fin || payloadLen > 125))
        return FrameParseStatus::kError;

    std::uint32_t maskKey = 0;
    if (masked)
    {
        if (avail < headerLen + 4)
            return FrameParseStatus::kIncomplete;
        maskKey = (static_cast<std::uint32_t>(p[headerLen]) << 24) |
                  (static_cast<std::uint32_t>(p[headerLen + 1]) << 16) |
                  (static_cast<std::uint32_t>(p[headerLen + 2]) << 8) |
                  static_cast<std::uint32_t>(p[headerLen + 3]);
        headerLen += 4;
    }

    const std::size_t totalFrameLen =
        headerLen + static_cast<std::size_t>(payloadLen);
    if (avail < totalFrameLen)
        return FrameParseStatus::kIncomplete;

    outFrame.fin = fin;
    outFrame.opcode = static_cast<Opcode>(op);
    outFrame.rsv1 = rsv1;
    if (payloadLen == 0)
    {
        outFrame.payload = TemporaryBuffer{};
    }
    else
    {
        // Copy rather than share + unmask in place: applyMask would mutate
        // memory shared with `input`, which any other holder of a share
        // over the same accumulation buffer could still observe.
        outFrame.payload =
            TemporaryBuffer(static_cast<std::size_t>(payloadLen));
        std::memcpy(outFrame.payload.getWrite(),
                    input.get() + headerLen,
                    static_cast<std::size_t>(payloadLen));
        if (masked)
        {
            applyMask(outFrame.payload.getWrite(),
                      static_cast<std::size_t>(payloadLen),
                      maskKey);
        }
    }
    if (op == 0x8 && !validateClosePayload(outFrame.payload.view()))
        return FrameParseStatus::kError;
    input.trimFront(totalFrameLen);
    return FrameParseStatus::kComplete;
}

void WebSocketCodec::encodeFrame(MsgBuffer &outBuf,
                                 Opcode opcode,
                                 std::string_view payload,
                                 bool fin,
                                 std::uint32_t maskKey,
                                 bool forceMask)
{
    encodeFrame(outBuf, opcode, payload, fin, maskKey, forceMask, false);
}

void WebSocketCodec::encodeFrame(MsgBuffer &outBuf,
                                 Opcode opcode,
                                 std::string_view payload,
                                 bool fin,
                                 std::uint32_t maskKey,
                                 bool forceMask,
                                 bool rsv1)
{
    // Masking is controlled solely by forceMask: a legitimate all-zero
    // mask key must still produce a masked frame when masking is
    // requested (the key bytes are written regardless of their value).
    const bool masked = forceMask;
    std::uint8_t header[14];
    std::size_t hlen = 2;
    header[0] = static_cast<std::uint8_t>((fin ? 0x80 : 0x00) |
                                          (rsv1 ? 0x40 : 0x00) |
                                          (static_cast<std::uint8_t>(opcode) &
                                           0x0F));

    const std::size_t len = payload.size();
    const std::uint8_t maskBit = masked ? 0x80 : 0x00;
    if (len < 126)
    {
        header[1] = static_cast<std::uint8_t>(maskBit | len);
    }
    else if (len <= 0xFFFF)
    {
        header[1] = static_cast<std::uint8_t>(maskBit | 126);
        header[2] = static_cast<std::uint8_t>((len >> 8) & 0xFF);
        header[3] = static_cast<std::uint8_t>(len & 0xFF);
        hlen = 4;
    }
    else
    {
        header[1] = static_cast<std::uint8_t>(maskBit | 127);
        const std::uint64_t len64 = static_cast<std::uint64_t>(len);
        for (int i = 0; i < 8; ++i)
        {
            header[2 + i] =
                static_cast<std::uint8_t>((len64 >> ((7 - i) * 8)) & 0xFF);
        }
        hlen = 10;
    }

    if (masked)
    {
        header[hlen++] = static_cast<std::uint8_t>((maskKey >> 24) & 0xFF);
        header[hlen++] = static_cast<std::uint8_t>((maskKey >> 16) & 0xFF);
        header[hlen++] = static_cast<std::uint8_t>((maskKey >> 8) & 0xFF);
        header[hlen++] = static_cast<std::uint8_t>(maskKey & 0xFF);
    }

    // Copy through MsgBuffer's own append: a raw fortified memcpy into
    // beginWrite() trips GCC's -Warray-bounds at -O3 (the dynamic object
    // size of the buffer is not visible to the fortifier across the
    // ensureWritableBytes call). Masking is applied in place on the
    // appended payload afterwards.
    outBuf.append(reinterpret_cast<const char *>(header), hlen);
    if (len > 0)
    {
        outBuf.append(payload.data(), len);
        if (masked)
        {
            applyMask(outBuf.beginWrite() - len, len, maskKey);
        }
    }
}

bool WebSocketCodec::encodePing(MsgBuffer &outBuf,
                                std::string_view payload,
                                std::uint32_t maskKey,
                                bool forceMask)
{
    if (payload.size() > 125)
        return false;
    encodeFrame(outBuf, Opcode::kPing, payload, true, maskKey, forceMask);
    return true;
}

bool WebSocketCodec::encodePong(MsgBuffer &outBuf,
                                std::string_view payload,
                                std::uint32_t maskKey,
                                bool forceMask)
{
    if (payload.size() > 125)
        return false;
    encodeFrame(outBuf, Opcode::kPong, payload, true, maskKey, forceMask);
    return true;
}

bool WebSocketCodec::encodeClose(MsgBuffer &outBuf,
                                 std::uint16_t code,
                                 std::string_view reason,
                                 std::uint32_t maskKey,
                                 bool forceMask)
{
    if (!isValidCloseCode(code) || reason.size() > 123 ||
        !isValidUtf8(reason))
        return false;
    char payload[125];
    payload[0] = static_cast<char>((code >> 8) & 0xFF);
    payload[1] = static_cast<char>(code & 0xFF);
    if (!reason.empty())
        std::memcpy(payload + 2, reason.data(), reason.size());
    encodeFrame(outBuf,
                Opcode::kClose,
                std::string_view(payload, 2 + reason.size()),
                true,
                maskKey,
                forceMask);
    return true;
}

bool WebSocketCodec::generateMaskKey(std::uint32_t &out) noexcept
{
    return utils::secureRandomBytes(&out, sizeof(out));
}

bool WebSocketCodec::isValidCloseCode(std::uint16_t code) noexcept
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
        case 1012:
        case 1013:
        case 1014:
            return true;
        default:
            return code >= 3000 && code <= 4999;
    }
}

bool WebSocketCodec::parseClosePayload(std::string_view payload,
                                       std::uint16_t &codeOut,
                                       std::string_view &reasonOut) noexcept
{
    if (payload.size() == 1)
        return false;
    if (payload.empty())
    {
        codeOut = 1005; // "no status" sentinel, never valid on the wire
        reasonOut = {};
        return true;
    }
    const auto code = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(static_cast<unsigned char>(payload[0]))
         << 8) |
        static_cast<std::uint16_t>(static_cast<unsigned char>(payload[1])));
    if (!isValidCloseCode(code))
        return false;
    reasonOut = payload.substr(2);
    if (!isValidUtf8(reasonOut))
        return false;
    codeOut = code;
    return true;
}

bool WebSocketCodec::isValidUtf8(std::string_view text) noexcept
{
    std::size_t i = 0;
    if (http::scan::scanAscii(text.data(), text.size(), i))
        return true;
    while (i < text.size())
    {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c < 0x80)
        {
            std::size_t nextNonAscii = 0;
            if (http::scan::scanAscii(
                    text.data() + i, text.size() - i, nextNonAscii))
                return true;
            i += nextNonAscii;
            continue;
        }
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if ((c & 0xE0) == 0xC0)
        {
            len = 2;
            cp = c & 0x1F;
            if (cp < 2)
                return false; // overlong (C0/C1)
        }
        else if ((c & 0xF0) == 0xE0)
        {
            len = 3;
            cp = c & 0x0F;
        }
        else if ((c & 0xF8) == 0xF0)
        {
            len = 4;
            cp = c & 0x07;
        }
        else
        {
            return false;
        }
        if (i + len > text.size())
            return false;
        for (std::size_t k = 1; k < len; ++k)
        {
            const auto cc = static_cast<unsigned char>(text[i + k]);
            if ((cc & 0xC0) != 0x80)
                return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (len == 3 && cp < 0x800)
            return false; // overlong
        if (len == 4 && cp < 0x10000)
            return false; // overlong
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
        i += len;
    }
    return true;
}

MessageEvent WebSocketMessageAssembler::feed(const WebSocketFrame &frame)
{
    if (frame.opcode == Opcode::kInvalid)
        return fail();

    const bool isControl = frame.opcode == Opcode::kClose ||
                           frame.opcode == Opcode::kPing ||
                           frame.opcode == Opcode::kPong;
    if (isControl)
    {
        if (!frame.fin || frame.rsv1 || frame.payload.size() > 125)
            return fail();
        controlOpcode_ = frame.opcode;
        if (frame.payload.size() == 0)
        {
            controlPayload_.clear();
        }
        else
        {
            const std::string_view view = frame.payload.view();
            controlPayload_.assign(view.data(), view.size());
        }
        if (frame.opcode == Opcode::kClose)
        {
            std::uint16_t code = 0;
            std::string_view reason;
            if (!WebSocketCodec::parseClosePayload(controlPayload_,
                                                   code,
                                                   reason))
                return fail();
        }
        return MessageEvent::kControl;
    }

    if (frame.opcode == Opcode::kContinuation)
    {
        if (!fragmented_ || frame.rsv1)
            return fail();
    }
    else // text / binary first frame
    {
        if (fragmented_)
            return fail();
        messageOpcode_ = frame.opcode;
        compressed_ = frame.rsv1;
    }

    const std::size_t plen = frame.payload.size();
    if (accumulated_.size() > maxMessageBytes_ ||
        plen > maxMessageBytes_ - accumulated_.size())
        return fail();
    if (plen > 0)
        accumulated_.append(frame.payload.get(), plen);

    if (!frame.fin)
    {
        fragmented_ = true;
        return MessageEvent::kIncomplete;
    }

    fragmented_ = false;
    message_.swap(accumulated_);
    accumulated_.clear();
    messageCompressed_ = compressed_;
    compressed_ = false;
    if (messageOpcode_ == Opcode::kText &&
        !WebSocketCodec::isValidUtf8(message_))
        return fail();
    return MessageEvent::kMessage;
}

}
}
