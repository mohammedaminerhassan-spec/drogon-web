#pragma once
#include <string_view>

#if defined(DROGONX_HAS_SIMDJSON)
#include <simdjson.h>

namespace drogonx::json {
// One DOM parser per owning thread. simdjson parser instances are stateful and
// must not be used concurrently. The returned DOM element is backed by this
// parser and must not outlive the next parse() call on the same instance.
class DomParser final {
public:
    // Keep the padded source alive for as long as the returned DOM element is
    // used. The result and all string_view fields into it are invalidated by the
    // next parse() call or by destruction of this DomParser.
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
} // namespace drogonx::json
#else
namespace drogonx::json {
inline constexpr bool simdjson_available = false;
} // namespace drogonx::json
#endif
