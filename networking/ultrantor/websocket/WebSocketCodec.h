#pragma once

// ---------------------------------------------------------------------------
// ultrantor::ws is the canonical RFC 6455 wire codec for drogon-web:
// frame encode/decode (incremental, consumed-bytes), masking, control
// frames, close-code validation and message reassembly. It is wire-only:
// compression (permessage-deflate via zlib), ping timers/rate limiting and
// connection lifecycle policy stay in the drogon layer, which feeds frames
// through WebSocketMessageAssembler and acts on the events.
//
// Masking is symmetric and strict: a codec with requireMask=true (server
// side) rejects unmasked client frames, and vice versa. Length encodings
// must be minimal. Control frames must be unfragmented and <= 125 bytes.
// ---------------------------------------------------------------------------

#include <ultrantor/exports.h>
#include <ultrantor/utils/MsgBuffer.h>
#include <ultrantor/utils/TemporaryBuffer.h>
#include <cstddef>
#include <cstdint>
#include <string>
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
    // RSV1 bit of the wire header (permessage-deflate marker). Only set
    // when the codec was constructed with allowRsv1=true and the opcode
    // is text/binary; the payload is still compressed in that case - the
    // caller's compression layer owns decompression.
    bool rsv1{false};
    TemporaryBuffer payload;
};

// Zero-copy view produced by parseFrameInPlace(). payload points directly
// into the caller's MsgBuffer after in-place unmasking; retrieve(consumedBytes)
// must be called only after consuming payload.
struct WebSocketFrameView
{
    bool fin{true};
    Opcode opcode{Opcode::kInvalid};
    bool rsv1{false};
    std::string_view payload;
};

// Outcome of feeding one frame to WebSocketMessageAssembler.
enum class MessageEvent : std::uint8_t
{
    kIncomplete = 0, // fragment absorbed, message outstanding
    kMessage,        // complete text/binary message in message()
    kControl,        // close/ping/pong in controlPayload()
    kError           // protocol violation; assembler was reset
};

class ULTRANTOR_EXPORT WebSocketCodec
{
  public:
    // requireMask: true expects masked peer frames (server side), false
    // expects unmasked (client side). allowRsv1 additionally accepts the
    // permessage-deflate RSV1 bit on text/binary frames (payload stays
    // compressed; see WebSocketFrame::rsv1).
    explicit WebSocketCodec(bool requireMask = true,
                            std::size_t maxPayloadBytes = 16 * 1024 * 1024,
                            bool allowRsv1 = false)
        : requireMask_(requireMask),
          maxPayloadBytes_(maxPayloadBytes),
          allowRsv1_(allowRsv1)
    {
    }

    FrameParseStatus parseFrame(MsgBuffer &buf, WebSocketFrame &outFrame);

    FrameParseStatus parseFrame(TemporaryBuffer &input,
                                WebSocketFrame &outFrame);

    // Zero-copy in-place frame decode (inspired by Cinatra's span-based WS
    // decode, backed by ultrantor's AVX2/SSE2 unmasking and RFC 6455 checks).
    // On kComplete, outFrame.payload aliases `buf` (already unmasked in place)
    // and `consumedBytes` holds the full wire frame size for buf.retrieve().
    // Do NOT retain outFrame.payload across retrieve()/further reads. On
    // kError nothing is consumed and callers must close the connection.
    FrameParseStatus parseFrameInPlace(MsgBuffer &buf,
                                       WebSocketFrameView &outFrame,
                                       std::size_t &consumedBytes);

    static void encodeFrame(MsgBuffer &outBuf,
                            Opcode opcode,
                            std::string_view payload,
                            bool fin = true,
                            std::uint32_t maskKey = 0,
                            bool forceMask = false);

    // As above, with explicit RSV1 (permessage-deflate) control. The
    // caller is responsible for only setting it on the first data frame
    // of a compressed message.
    static void encodeFrame(MsgBuffer &outBuf,
                            Opcode opcode,
                            std::string_view payload,
                            bool fin,
                            std::uint32_t maskKey,
                            bool forceMask,
                            bool rsv1);

    // Control-frame helpers. Return false (writing nothing) when the
    // payload violates RFC 6455 control-frame rules.
    static bool encodePing(MsgBuffer &outBuf,
                           std::string_view payload = {},
                           std::uint32_t maskKey = 0,
                           bool forceMask = false);
    static bool encodePong(MsgBuffer &outBuf,
                           std::string_view payload = {},
                           std::uint32_t maskKey = 0,
                           bool forceMask = false);
    // code must satisfy isValidCloseCode(); reason must be valid UTF-8
    // and fit the 125-byte control limit with the 2-byte code.
    static bool encodeClose(MsgBuffer &outBuf,
                            std::uint16_t code,
                            std::string_view reason = {},
                            std::uint32_t maskKey = 0,
                            bool forceMask = false);

    static void applyMask(char *data,
                          std::size_t len,
                          std::uint32_t maskKey) noexcept;

    // Fills `out` with a fresh masking key from the OS CSPRNG.
    static bool generateMaskKey(std::uint32_t &out) noexcept;

    // Close codes legal on the wire (RFC 6455 7.4): 1000,1001,1002,1003,
    // 1007,1008,1009,1010,1011,1012,1013,1014 and 3000-4999. Reserved
    // 1004/1005/1006/1015 are rejected.
    static bool isValidCloseCode(std::uint16_t code) noexcept;

    // Splits a close payload: empty payload -> true with codeOut = 1005
    // ("no status", never sent on the wire) and empty reasonOut; 1-byte
    // payload, invalid code or invalid UTF-8 reason -> false.
    static bool parseClosePayload(std::string_view payload,
                                  std::uint16_t &codeOut,
                                  std::string_view &reasonOut) noexcept;

    // Strict UTF-8 validation (rejects overlong forms, surrogates and
    // values above U+10FFFF). Used for text messages and close reasons.
    static bool isValidUtf8(std::string_view text) noexcept;

    bool requireMask() const noexcept
    {
        return requireMask_;
    }
    void setRequireMask(bool requireMask) noexcept
    {
        requireMask_ = requireMask;
    }
    std::size_t maxPayloadBytes() const noexcept
    {
        return maxPayloadBytes_;
    }
    void setMaxPayloadBytes(std::size_t maxPayloadBytes) noexcept
    {
        maxPayloadBytes_ = maxPayloadBytes;
    }
    bool allowRsv1() const noexcept
    {
        return allowRsv1_;
    }
    void setAllowRsv1(bool allowRsv1) noexcept
    {
        allowRsv1_ = allowRsv1;
    }

  private:
    static bool isKnownOpcode(std::uint8_t op) noexcept;

    bool requireMask_{true};
    std::size_t maxPayloadBytes_{16 * 1024 * 1024};
    bool allowRsv1_{false};
};

// Reassembles frames into messages (RFC 6455 5.4 fragmentation):
// continuation sequencing is enforced, control frames interleave freely
// (delivered immediately, fragmented data retained), RSV1 is surfaced via
// messageCompressed() for the caller's decompression layer, completed
// text messages are UTF-8 validated, and the cumulative message size is
// capped at maxMessageBytes. Not thread-safe: one assembler per
// connection, driven from that connection's loop thread.
//
// message()/controlPayload() views are valid until the next feed().
class ULTRANTOR_EXPORT WebSocketMessageAssembler
{
  public:
    explicit WebSocketMessageAssembler(
        std::size_t maxMessageBytes = 16 * 1024 * 1024)
        : maxMessageBytes_(maxMessageBytes)
    {
    }

    MessageEvent feed(const WebSocketFrame &frame);

    void reset() noexcept
    {
        fragmented_ = false;
        compressed_ = false;
        accumulated_.clear();
    }

    bool fragmented() const noexcept
    {
        return fragmented_;
    }
    bool messageCompressed() const noexcept
    {
        return messageCompressed_;
    }
    Opcode messageOpcode() const noexcept
    {
        return messageOpcode_;
    }
    Opcode controlOpcode() const noexcept
    {
        return controlOpcode_;
    }
    const std::string &message() const noexcept
    {
        return message_;
    }
    const std::string &controlPayload() const noexcept
    {
        return controlPayload_;
    }
    std::size_t maxMessageBytes() const noexcept
    {
        return maxMessageBytes_;
    }
    void setMaxMessageBytes(std::size_t maxMessageBytes) noexcept
    {
        maxMessageBytes_ = maxMessageBytes;
    }

  private:
    MessageEvent fail() noexcept
    {
        reset();
        messageCompressed_ = false;
        return MessageEvent::kError;
    }

    std::size_t maxMessageBytes_{16 * 1024 * 1024};
    std::string accumulated_;
    std::string message_;
    std::string controlPayload_;
    Opcode messageOpcode_{Opcode::kInvalid};
    Opcode controlOpcode_{Opcode::kInvalid};
    bool fragmented_{false};
    bool compressed_{false};
    bool messageCompressed_{false};
};

}
}
