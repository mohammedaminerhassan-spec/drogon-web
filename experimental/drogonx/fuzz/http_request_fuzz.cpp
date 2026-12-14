#include <drogonx/http/request_parser.hpp>

#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data,
                                       std::size_t size)
{
    if (size > 64 * 1024)
        return 0;
    const std::string_view input{
        reinterpret_cast<const char *>(data), size};
    const auto parsed = drogonx::http::parse_request<64, 16 * 1024, 48 * 1024>(input);
    if (parsed.status == drogonx::http::ParseStatus::complete &&
        parsed.request.consumed_bytes > input.size())
        __builtin_trap();
    return 0;
}
