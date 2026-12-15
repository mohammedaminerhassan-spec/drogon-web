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

/**
 * @brief Zero-copy RFC 6455 WebSocket frame parser and encoder adapted from
 *        Seastar's websocket_parser with 64-bit word-aligned XOR unmasking.
 */
class ULTRANTOR_EXPORT WebSocketCodec
{
  public:
    explicit WebSocketCodec(bool requireMask = true,
                            std::size_t maxPayloadBytes = 16 * 1024 * 1024)
        : requireMask_(requireMask), maxPayloadBytes_(maxPayloadBytes)
    {
    }

    /**
     * @brief Parse one WebSocket frame from a MsgBuffer, returning payload in
     *        TemporaryBuffer and advancing buf on kComplete.
     */
    FrameParseStatus parseFrame(MsgBuffer &buf, WebSocketFrame &outFrame);

    /**
     * @brief Zero-copy parse from an existing TemporaryBuffer slice.
     *        Trims consumed bytes from input on kComplete.
     */
    FrameParseStatus parseFrame(TemporaryBuffer &input,
                                WebSocketFrame &outFrame);

    /**
     * @brief Encode a WebSocket frame into outBuf (unmasked for server,
     *        masked when maskKey != 0 or forceMask == true).
     */
    static void encodeFrame(MsgBuffer &outBuf,
                            Opcode opcode,
                            std::string_view payload,
                            bool fin = true,
                            std::uint32_t maskKey = 0,
                            bool forceMask = false);

    /**
     * @brief Fast 64-bit word XOR unmasking/masking in place.
     */
    static void applyMask(char *data,
                          std::size_t len,
                          std::uint32_t maskKey) noexcept;

  private:
    static bool isKnownOpcode(std::uint8_t op) noexcept;

    bool requireMask_{true};
    std::size_t maxPayloadBytes_{16 * 1024 * 1024};
};

}  // namespace ws
}  // namespace ultrantor
