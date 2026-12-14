#include <drogonx/drogonx.hpp>

#include <cstdint>
#include <string_view>

int main()
{
    constexpr std::string_view wire =
        "GET /package-smoke HTTP/1.1\r\nHost: localhost\r\n\r\n";
    const auto parsed = drogonx::http::parse_request(wire);
    if (parsed.status != drogonx::http::ParseStatus::complete)
        return 1;

    drogonx::runtime::BoundedMpmcQueue<std::uint32_t, 8> queue;
    if (!queue.try_push(42))
        return 2;

    std::uint32_t value = 0;
    if (!queue.try_pop(value) || value != 42)
        return 3;

    return 0;
}
