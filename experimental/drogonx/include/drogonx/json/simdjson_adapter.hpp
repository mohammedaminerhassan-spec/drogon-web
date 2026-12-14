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
    [[nodiscard]] auto parse(std::string_view input) {
        const simdjson::padded_string padded{input};
        return parser_.parse(padded);
    }
private:
    simdjson::dom::parser parser_;
};
inline constexpr bool simdjson_available = true;
} // namespace drogonx::json
#else
namespace drogonx::json {
inline constexpr bool simdjson_available = false;
} // namespace drogonx::json
#endif
