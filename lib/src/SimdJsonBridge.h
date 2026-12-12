#pragma once

#include <json/json.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace drogon::detail
{
struct SimdJsonParseOptions
{
    size_t maxDepth = 512;
    size_t maxElements = 1000000;
};
Json::Value parseJsonFast(std::string_view utf8Json,
                          std::string *errorOut = nullptr,
                          const SimdJsonParseOptions &options = {});
bool tryParseJsonFast(std::string_view utf8Json,
                      Json::Value &out,
                      std::string *errorOut = nullptr,
                      const SimdJsonParseOptions &options = {});
bool tryParseJsonFastPadded(const char *data,
                            size_t len,
                            Json::Value &out,
                            std::string *errorOut = nullptr,
                            const SimdJsonParseOptions &options = {});
unsigned simdjsonBridgeVersion() noexcept;
// Fast serializer: output is byte-identical to Json::FastWriter with
// default settings (compact separators, \u escaping of non-ASCII,
// finite/Infinity/NaN spelled 1e+9999/-1e+9999/null, trailing newline).
// The append overload appends one complete document to out.
void writeJsonFast(const Json::Value &value, std::string &out);
std::string writeJsonFast(const Json::Value &value);

}
