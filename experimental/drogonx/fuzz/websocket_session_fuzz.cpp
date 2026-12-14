#include <drogonx/ws/websocket_session.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data,
                                       std::size_t size)
{
    if (size > 64 * 1024)
        return 0;

    drogonx::ws::WebSocketSession<32 * 1024, 64 * 1024> session{
        true, 32 * 1024};
    const auto input = std::span<const std::byte>{
        reinterpret_cast<const std::byte *>(data), size};

    std::size_t offset = 0;
    while (offset < input.size() && !session.closed()) {
        const std::size_t chunk = std::min<std::size_t>(
            1 + (std::to_integer<std::uint8_t>(input[offset]) % 127),
            input.size() - offset);
        if (!session.feed(input.subspan(offset, chunk)))
            break;
        offset += chunk;

        for (unsigned event_count = 0; event_count < 256 && !session.closed();
             ++event_count) {
            const auto event = session.next();
            if (event.status == drogonx::ws::SessionStatus::need_more)
                break;
            if (event.payload.size() > session.max_message_bytes() &&
                event.status == drogonx::ws::SessionStatus::message)
                __builtin_trap();
        }
    }
    return 0;
}
