#include <drogonx/ws/frame_parser.hpp>

#include <cstddef>
#include <cstdint>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data,
                                       std::size_t size)
{
    if (size > 64 * 1024)
        return 0;
    const auto input = std::span<const std::byte>{
        reinterpret_cast<const std::byte *>(data), size};
    const auto unmasked = drogonx::ws::parse_frame(input, false, 48 * 1024);
    if (unmasked.status == drogonx::ws::FrameStatus::complete &&
        unmasked.frame.consumed_bytes > input.size())
        __builtin_trap();

    const auto masked = drogonx::ws::parse_frame(input, true, 48 * 1024);
    if (masked.status == drogonx::ws::FrameStatus::complete &&
        masked.frame.consumed_bytes > input.size())
        __builtin_trap();
    return 0;
}
