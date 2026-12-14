#pragma once

#include <drogonx/ws/frame_parser.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace drogonx::ws {

enum class SessionStatus {
    need_more,
    message,
    ping,
    pong,
    close,
    input_full,
    message_too_large,
    protocol_error
};

struct SessionEvent {
    SessionStatus status{SessionStatus::need_more};
    std::uint8_t opcode{0};
    std::span<const std::byte> payload{};
    std::uint16_t close_code{0};
};

// Bounded WebSocket receive-side connection state. It validates fragmentation,
// continuation ordering, UTF-8 text and close reasons, control frame limits,
// mask direction and maximum message size. No allocations occur after construction.
// The input and returned message/control spans remain owned by this object.
template <std::size_t MaxMessageBytes = 1024 * 1024,
          std::size_t InputCapacity = 64 * 1024>
class WebSocketSession final {
    static_assert(MaxMessageBytes > 0, "message capacity must be non-zero");
    static_assert(InputCapacity >= 14, "input buffer must hold a maximum frame header");
public:
    explicit WebSocketSession(bool expect_masked_frames,
                              std::size_t max_message_bytes = MaxMessageBytes) noexcept
        : max_message_bytes_(max_message_bytes <= MaxMessageBytes
                                 ? max_message_bytes : MaxMessageBytes),
          expect_masked_(expect_masked_frames) {}

    [[nodiscard]] bool feed(std::span<const std::byte> bytes) noexcept {
        if (bytes.size() > InputCapacity - input_size_)
            return false;
        for (std::size_t i = 0; i < bytes.size(); ++i)
            input_[input_size_ + i] = bytes[i];
        input_size_ += bytes.size();
        return true;
    }

    [[nodiscard]] SessionEvent next() noexcept {
        for (;;) {
            if (closed_)
                return {SessionStatus::protocol_error, 0, {}, close_code_};

            const auto parsed = parse_frame(
                std::span<const std::byte>{input_.data(), input_size_},
                expect_masked_, MaxMessageBytes);
            if (parsed.status == FrameStatus::need_more)
                return {};
            if (parsed.status == FrameStatus::payload_too_large) {
                closed_ = true;
                return {SessionStatus::message_too_large, 0, {}, 0};
            }
            if (parsed.status != FrameStatus::complete) {
                closed_ = true;
                return {SessionStatus::protocol_error, 0, {}, 0};
            }

            const FrameView &frame = parsed.frame;
            const std::uint8_t opcode = frame.opcode;
            if (opcode >= 8) {
                if (fragmented_ && opcode == 8 && message_size_ != 0) {
                    // Close may interrupt a fragmented message; discard the partial message.
                    message_size_ = 0;
                    fragmented_ = false;
                }
                if (frame.payload.size() > control_.size() ||
                    copy_payload(frame, control_) != FrameStatus::complete) {
                    closed_ = true;
                    return {SessionStatus::protocol_error, 0, {}, 0};
                }
                reset_input(frame.consumed_bytes);

                if (opcode == 9)
                    return {SessionStatus::ping, opcode,
                            std::span<const std::byte>{control_.data(), frame.payload.size()}, 0};
                if (opcode == 10)
                    return {SessionStatus::pong, opcode,
                            std::span<const std::byte>{control_.data(), frame.payload.size()}, 0};

                if (frame.payload.size() == 1) {
                    closed_ = true;
                    return {SessionStatus::protocol_error, 0, {}, 0};
                }
                if (frame.payload.size() >= 2) {
                    const std::uint16_t code =
                        (static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(control_[0])) << 8) |
                        static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(control_[1]));
                    if (!valid_close_code(code) ||
                        !valid_utf8(std::span<const std::byte>{control_.data() + 2,
                                                               frame.payload.size() - 2})) {
                        closed_ = true;
                        return {SessionStatus::protocol_error, 0, {}, 0};
                    }
                    close_code_ = code;
                } else {
                    close_code_ = 1005; // no status code present on the wire
                }
                closed_ = true;
                return {SessionStatus::close, 8,
                        std::span<const std::byte>{control_.data(), frame.payload.size()},
                        close_code_};
            }

            if (opcode == 0) {
                if (!fragmented_) {
                    closed_ = true;
                    return {SessionStatus::protocol_error, 0, {}, 0};
                }
            } else {
                if (fragmented_ || (opcode != 1 && opcode != 2)) {
                    closed_ = true;
                    return {SessionStatus::protocol_error, 0, {}, 0};
                }
                message_opcode_ = opcode;
                message_size_ = 0;
            }

            if (message_size_ > max_message_bytes_ ||
                frame.payload.size() > max_message_bytes_ - message_size_) {
                closed_ = true;
                return {SessionStatus::message_too_large, 0, {}, 0};
            }
            if (copy_payload(frame,
                    std::span<std::byte>{message_.data() + message_size_,
                                         MaxMessageBytes - message_size_}) !=
                FrameStatus::complete) {
                closed_ = true;
                return {SessionStatus::protocol_error, 0, {}, 0};
            }
            message_size_ += frame.payload.size();
            reset_input(frame.consumed_bytes);

            if (!frame.final) {
                fragmented_ = true;
                continue;
            }
            fragmented_ = false;
            if (message_opcode_ == 1 &&
                !valid_utf8(std::span<const std::byte>{message_.data(), message_size_})) {
                closed_ = true;
                return {SessionStatus::protocol_error, 0, {}, 0};
            }
            const SessionEvent event{
                SessionStatus::message, message_opcode_,
                std::span<const std::byte>{message_.data(), message_size_}, 0};
            message_size_ = 0;
            return event;
        }
    }

    [[nodiscard]] bool closed() const noexcept { return closed_; }
    [[nodiscard]] std::uint16_t close_code() const noexcept { return close_code_; }
    [[nodiscard]] std::size_t buffered_input() const noexcept { return input_size_; }
    [[nodiscard]] std::size_t max_message_bytes() const noexcept { return max_message_bytes_; }
    [[nodiscard]] static bool is_valid_utf8(
        std::span<const std::byte> bytes) noexcept {
        return valid_utf8(bytes);
    }

private:
    void reset_input(std::size_t consumed) noexcept {
        if (consumed > input_size_) {
            input_size_ = 0;
            return;
        }
        const std::size_t remaining = input_size_ - consumed;
        for (std::size_t i = 0; i < remaining; ++i)
            input_[i] = input_[consumed + i];
        input_size_ = remaining;
    }

    [[nodiscard]] static bool valid_close_code(std::uint16_t code) noexcept {
        if (code >= 3000 && code <= 4999) return true;
        if (code < 1000 || code >= 1016) return false;
        return code != 1004 && code != 1005 && code != 1006 && code != 1015;
    }

    [[nodiscard]] static bool valid_utf8(std::span<const std::byte> bytes) noexcept {
        std::uint32_t codepoint = 0;
        std::uint32_t minimum = 0;
        unsigned remaining = 0;
        for (const std::byte value : bytes) {
            const auto c = std::to_integer<std::uint8_t>(value);
            if (remaining == 0) {
                if (c <= 0x7f) continue;
                if (c >= 0xc2 && c <= 0xdf) {
                    codepoint = c & 0x1fU; minimum = 0x80; remaining = 1;
                } else if (c >= 0xe0 && c <= 0xef) {
                    codepoint = c & 0x0fU; minimum = 0x800; remaining = 2;
                } else if (c >= 0xf0 && c <= 0xf4) {
                    codepoint = c & 0x07U; minimum = 0x10000; remaining = 3;
                } else {
                    return false;
                }
            } else {
                if ((c & 0xc0U) != 0x80U) return false;
                codepoint = (codepoint << 6) | (c & 0x3fU);
                --remaining;
                if (remaining == 0 &&
                    (codepoint < minimum || codepoint > 0x10ffff ||
                     (codepoint >= 0xd800 && codepoint <= 0xdfff)))
                    return false;
            }
        }
        return remaining == 0;
    }

    std::array<std::byte, InputCapacity> input_{};
    std::array<std::byte, MaxMessageBytes> message_{};
    std::array<std::byte, 125> control_{};
    std::size_t input_size_{0};
    std::size_t message_size_{0};
    std::size_t max_message_bytes_{MaxMessageBytes};
    std::uint8_t message_opcode_{0};
    bool expect_masked_{false};
    bool fragmented_{false};
    bool closed_{false};
    std::uint16_t close_code_{0};
};

enum class EncodeStatus { complete, invalid_frame, output_too_small };

// Encodes one WebSocket frame without allocation. A client must mask frames it
// sends; supply a fresh unpredictable key from the caller's secure RNG.
// Server frames must not be masked. Fragmentation policy belongs to the caller.
[[nodiscard]] inline EncodeStatus encode_frame(
    std::uint8_t opcode, bool final, std::span<const std::byte> payload,
    bool mask, std::array<std::byte, 4> mask_key,
    std::span<std::byte> output, std::size_t &written) noexcept {
    written = 0;
    if ((opcode != 0 && opcode != 1 && opcode != 2 &&
         opcode != 8 && opcode != 9 && opcode != 10) ||
        ((opcode >= 8) && (!final || payload.size() > 125)))
        return EncodeStatus::invalid_frame;

    const std::size_t extension = payload.size() < 126 ? 0 :
                                  payload.size() <= 65535 ? 2 : 8;
    const std::size_t header = 2 + extension + (mask ? 4 : 0);
    if (payload.size() > output.size() || header > output.size() - payload.size())
        return EncodeStatus::output_too_small;

    std::size_t cursor = 0;
    output[cursor++] = static_cast<std::byte>((final ? 0x80U : 0U) | opcode);
    const std::uint8_t mask_bit = mask ? 0x80U : 0U;
    if (extension == 0) {
        output[cursor++] = static_cast<std::byte>(mask_bit | payload.size());
    } else if (extension == 2) {
        output[cursor++] = static_cast<std::byte>(mask_bit | 126U);
        output[cursor++] = static_cast<std::byte>((payload.size() >> 8) & 0xffU);
        output[cursor++] = static_cast<std::byte>(payload.size() & 0xffU);
    } else {
        output[cursor++] = static_cast<std::byte>(mask_bit | 127U);
        const std::uint64_t size = payload.size();
        for (int shift = 56; shift >= 0; shift -= 8)
            output[cursor++] = static_cast<std::byte>((size >> shift) & 0xffU);
    }
    if (mask) {
        for (const std::byte key_byte : mask_key)
            output[cursor++] = key_byte;
    }
    for (std::size_t i = 0; i < payload.size(); ++i) {
        std::byte value = payload[i];
        if (mask) value ^= mask_key[i & 3U];
        output[cursor++] = value;
    }
    written = cursor;
    return EncodeStatus::complete;
}
} // namespace drogonx::ws
