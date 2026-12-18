#pragma once
#include <string_view>

#if defined(DROGONX_HAS_SIMDJSON)
#include <simdjson.h>

namespace drogonx::json {
class DomParser final {
public:
    [[nodiscard]] auto parse(std::string_view input) {
        simdjson::padded_string next_input{input};
        input_ = std::move(next_input);
        return parser_.parse(input_);
    }

private:
    simdjson::padded_string input_;
    simdjson::dom::parser parser_;
};
inline constexpr bool simdjson_available = true;
}
#else
namespace drogonx::json {
inline constexpr bool simdjson_available = false;
}
#endif
