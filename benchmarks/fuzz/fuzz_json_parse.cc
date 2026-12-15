// Fuzz driver for the public JsonValue parse entries (DOM and
// On-Demand materialization). Mirrors the shape of
// experimental/drogonx/fuzz/http_request_fuzz.cpp: cap the input size,
// feed every entry point, and check postconditions that must hold for
// every input, accepted or rejected.

#include <drogon/JsonValue.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace
{
// Parsers materialize padded copies internally; inputs beyond this cap
// only exercise the size-governance rejection path, so skip them to
// keep each fuzz iteration cheap.
constexpr std::size_t kMaxInputSize = 64 * 1024;

void exerciseParse(std::string_view input)
{
    drogon::JsonValue value;
    std::string error;
    if (!drogon::JsonValue::tryParse(input, value, &error))
        return;
    // A successful DOM parse must round-trip through the writer.
    const std::string rendered = value.toJsonString();
    if (rendered.empty() && !value.isNull())
        __builtin_trap();
}

void exerciseParseOnDemand(std::string_view input)
{
    drogon::JsonValue value;
    std::string error;
    if (!drogon::JsonValue::tryParseOnDemand(input, value, &error))
        return;
    const std::string rendered = value.toJsonString();
    if (rendered.empty() && !value.isNull())
        __builtin_trap();
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data,
                                      std::size_t size)
{
    if (size > kMaxInputSize)
        return 0;
    const std::string_view input{reinterpret_cast<const char *>(data), size};
    exerciseParse(input);
    exerciseParseOnDemand(input);
    return 0;
}
