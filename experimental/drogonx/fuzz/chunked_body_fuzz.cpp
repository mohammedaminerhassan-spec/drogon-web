#include <drogonx/http/chunked_decoder.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data,
                                       std::size_t size)
{
    if (size > 64 * 1024)
        return 0;
    std::array<std::byte, 48 * 1024> output{};
    const std::string_view input{
        reinterpret_cast<const char *>(data), size};
    const auto result = drogonx::http::decode_chunked(
        input, output, output.size());
    if (result.status == drogonx::http::ChunkedStatus::complete &&
        (result.consumed_bytes > input.size() ||
         result.decoded_bytes > output.size()))
        __builtin_trap();
    return 0;
}
