#include <drogonx/http/response_parser.hpp>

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

    const auto regular = drogonx::http::parse_response<
        64, 16 * 1024, 48 * 1024>(input, false, false);
    const auto at_eof = drogonx::http::parse_response<
        64, 16 * 1024, 48 * 1024>(input, false, true);
    const auto head = drogonx::http::parse_response<
        64, 16 * 1024, 48 * 1024>(input, true, true);

    if (regular.status == drogonx::http::ResponseParseStatus::complete &&
        regular.response.consumed_bytes > input.size())
        __builtin_trap();
    if (at_eof.status == drogonx::http::ResponseParseStatus::complete &&
        at_eof.response.consumed_bytes > input.size())
        __builtin_trap();
    if (head.status == drogonx::http::ResponseParseStatus::complete &&
        head.response.consumed_bytes > input.size())
        __builtin_trap();

    return 0;
}
