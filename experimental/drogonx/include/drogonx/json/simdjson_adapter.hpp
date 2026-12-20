#pragma once
#include <string_view>

#if defined(DROGONX_HAS_SIMDJSON)
#include <simdjson.h>

namespace drogonx::json {
class DomParser final {
public:
    // Parses `input` into an owned padded buffer. Lifetime note: each parse
    // reassigns input_, so elements/documents obtained from a PREVIOUS
    // parse() become dangling views — keep at most one live document per
    // parser, or copy out what you need before parsing again. Every parse
    // allocates (simdjson's padded_string has no in-place grow API).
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
