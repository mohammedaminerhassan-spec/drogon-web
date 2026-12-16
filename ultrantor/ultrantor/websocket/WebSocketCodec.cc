#include <ultrantor/websocket/WebSocketCodec.h>
#include <cstring>

namespace ultrantor
{
namespace ws
{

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
    // Align to 4 bytes if needed, then XOR 8 bytes per iteration using 64-bit mask.
    if (len >= 8)
    {
        const std::uint64_t mask32 =
            static_cast<std::uint64_t>(k[0]) |
            (static_cast<std::uint64_t>(k[1]) << 8) |
            (static_cast<std::uint64_t>(k[2]) << 16) |
            (static_cast<std::uint64_t>(k[3]) << 24);
        const std::uint64_t mask64 = mask32 | (mask32 << 32);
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

    if (rsv != 0 || !isKnownOpcode(op))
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
        headerLen = 10;
    }

    if (payloadLen > maxPayloadBytes_)
        return FrameParseStatus::kError;

    // Control frames (Close, Ping, Pong) must have payload <= 125 and FIN=1.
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
    outFrame.payload =
        TemporaryBuffer(static_cast<std::size_t>(payloadLen));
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
    buf.retrieve(totalFrameLen);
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

    if (rsv != 0 || !isKnownOpcode(op))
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
    if (payloadLen == 0)
    {
        outFrame.payload = TemporaryBuffer{};
    }
    else
    {
        // Zero-copy slice directly from TemporaryBuffer (Seastar style).
        outFrame.payload =
            input.share(headerLen, static_cast<std::size_t>(payloadLen));
        if (masked)
        {
            applyMask(outFrame.payload.getWrite(),
                      static_cast<std::size_t>(payloadLen),
                      maskKey);
        }
    }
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
    const bool masked = forceMask || (maskKey != 0);
    std::uint8_t header[14];
    std::size_t hlen = 2;
    header[0] = static_cast<std::uint8_t>(
        (fin ? 0x80 : 0x00) | (static_cast<std::uint8_t>(opcode) & 0x0F));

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

    outBuf.ensureWritableBytes(hlen + len);
    outBuf.append(reinterpret_cast<const char *>(header), hlen);
    if (len > 0)
    {
        char *dst = outBuf.beginWrite();
        std::memcpy(dst, payload.data(), len);
        if (masked)
        {
            applyMask(dst, len, maskKey);
        }
        outBuf.hasWritten(len);
    }
}

}  // namespace ws
}  // namespace ultrantor
