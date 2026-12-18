#pragma once

#include <ultrantor/exports.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/TemporaryBuffer.h>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ultrantor
{
namespace ws
{

enum class Opcode : std::uint8_t
{
    kContinuation = 0x0,
    kText = 0x1,
    kBinary = 0x2,
    kClose = 0x8,
    kPing = 0x9,
    kPong = 0xA,
    kInvalid = 0xFF
};

enum class FrameParseStatus : std::uint8_t
{
    kComplete = 0,
    kIncomplete,
    kError
};

struct WebSocketFrame
{
    bool fin{true};
    Opcode opcode{Opcode::kInvalid};
    TemporaryBuffer payload;
};

class ULTRANTOR_EXPORT WebSocketCodec
{
  public:
    explicit WebSocketCodec(bool requireMask = true,
                            std::size_t maxPayloadBytes = 16 * 1024 * 1024)
        : requireMask_(requireMask), maxPayloadBytes_(maxPayloadBytes)
    {
    }

    FrameParseStatus parseFrame(MsgBuffer &buf, WebSocketFrame &outFrame);

    FrameParseStatus parseFrame(TemporaryBuffer &input,
                                WebSocketFrame &outFrame);

    static void encodeFrame(MsgBuffer &outBuf,
                            Opcode opcode,
                            std::string_view payload,
                            bool fin = true,
                            std::uint32_t maskKey = 0,
                            bool forceMask = false);

    static void applyMask(char *data,
                          std::size_t len,
                          std::uint32_t maskKey) noexcept;

  private:
    static bool isKnownOpcode(std::uint8_t op) noexcept;

    bool requireMask_{true};
    std::size_t maxPayloadBytes_{16 * 1024 * 1024};
};

}
}
