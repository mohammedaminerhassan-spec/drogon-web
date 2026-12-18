
#include <drogon/JsonValue.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace
{
constexpr std::size_t kMaxInputSize = 64 * 1024;

void exerciseParse(std::string_view input)
{
    drogon::JsonValue value;
    std::string error;
    if (!drogon::JsonValue::tryParse(input, value, &error))
        return;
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
}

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
