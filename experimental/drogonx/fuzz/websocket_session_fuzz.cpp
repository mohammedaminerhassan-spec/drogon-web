#include <drogonx/ws/websocket_session.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data,
                                       std::size_t size)
{
    if (size > 64 * 1024)
        return 0;

    // Fuzz client-to-server framing: client frames must be masked.
    drogonx::ws::WebSocketSession<8192, 16384> session{true};
    std::size_t offset = 0;

    while (offset < size && !session.closed()) {
        const std::size_t available = std::min<std::size_t>(
            2048, size - offset);
        const auto chunk = std::span<const std::byte>{
            reinterpret_cast<const std::byte *>(data + offset), available};

        if (!session.feed(chunk))
            break;
        offset += available;

        for (std::size_t event_index = 0; event_index < 4096; ++event_index) {
            const auto event = session.next();
            if (event.status == drogonx::ws::SessionStatus::need_more)
                break;
            if (event.payload.size() > session.max_message_bytes())
                __builtin_trap();
            if ((event.status == drogonx::ws::SessionStatus::ping ||
                 event.status == drogonx::ws::SessionStatus::pong) &&
                event.payload.size() > 125)
                __builtin_trap();
            if (event.status == drogonx::ws::SessionStatus::message &&
                event.opcode != 1 && event.opcode != 2)
                __builtin_trap();
            if (session.closed())
                break;
        }
    }

    return 0;
}
