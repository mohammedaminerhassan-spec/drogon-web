#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace drogonx::ws {
enum class FrameStatus {
    complete, need_more, malformed, payload_too_large,
    mask_policy_violation, output_too_small
};
struct FrameView {
    bool final{false};
    bool masked{false};
    std::uint8_t opcode{0};
    std::uint64_t payload_length{0};
    std::array<std::byte, 4> mask{};
    std::size_t header_length{0};
    std::span<const std::byte> payload{};
    std::size_t consumed_bytes{0};
};
struct FrameResult { FrameStatus status{FrameStatus::need_more}; FrameView frame{}; };

// Parses one RFC 6455 frame. Server-side callers should require masking.
// Fragmentation sequencing, UTF-8 validation and close-handshake state live
// in the WebSocket connection state machine, not in this framing primitive.
[[nodiscard]] inline FrameResult parse_frame(std::span<const std::byte> input,
    bool require_masked, std::size_t max_payload_bytes) noexcept {
    if (input.size() < 2) return {};
    const auto byte = [&input](std::size_t i) { return std::to_integer<std::uint8_t>(input[i]); };
    const std::uint8_t first = byte(0);
    const std::uint8_t second = byte(1);
    FrameView frame;
    frame.final = (first & 0x80U) != 0;
    if ((first & 0x70U) != 0) return {FrameStatus::malformed, {}};
    frame.opcode = first & 0x0fU;
    if (frame.opcode != 0 && frame.opcode != 1 && frame.opcode != 2 &&
        frame.opcode != 8 && frame.opcode != 9 && frame.opcode != 10)
        return {FrameStatus::malformed, {}};
    const bool control = frame.opcode >= 8;
    if (control && !frame.final) return {FrameStatus::malformed, {}};
    frame.masked = (second & 0x80U) != 0;
    if (require_masked != frame.masked)
        return {FrameStatus::mask_policy_violation, {}};

    std::uint64_t length = second & 0x7fU;
    std::size_t cursor = 2;
    if (length == 126) {
        if (input.size() < cursor + 2) return {};
        length = (static_cast<std::uint64_t>(byte(cursor)) << 8) | byte(cursor + 1);
        cursor += 2;
        if (length < 126) return {FrameStatus::malformed, {}};
    } else if (length == 127) {
        if (input.size() < cursor + 8) return {};
        if ((byte(cursor) & 0x80U) != 0) return {FrameStatus::malformed, {}};
        length = 0;
        for (std::size_t i = 0; i < 8; ++i) length = (length << 8) | byte(cursor + i);
        cursor += 8;
        if (length <= 65535) return {FrameStatus::malformed, {}};
    }
    if (control && length > 125) return {FrameStatus::malformed, {}};
    if (length > max_payload_bytes ||
        length > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
        return {FrameStatus::payload_too_large, {}};
    if (frame.masked) {
        if (input.size() < cursor + 4) return {};
        for (std::size_t i = 0; i < 4; ++i) frame.mask[i] = input[cursor + i];
        cursor += 4;
    }
    const auto payload_size = static_cast<std::size_t>(length);
    if (payload_size > input.size() - cursor) return {};
    frame.payload = input.subspan(cursor, payload_size);
    frame.payload_length = length;
    frame.header_length = cursor;
    frame.consumed_bytes = cursor + payload_size;
    return {FrameStatus::complete, frame};
}

[[nodiscard]] inline FrameStatus copy_payload(const FrameView &frame,
    std::span<std::byte> output) noexcept {
    if (output.size() < frame.payload.size()) return FrameStatus::output_too_small;
    for (std::size_t i = 0; i < frame.payload.size(); ++i) {
        std::byte value = frame.payload[i];
        if (frame.masked) value ^= frame.mask[i & 3U];
        output[i] = value;
    }
    return FrameStatus::complete;
}
} // namespace drogonx::ws
