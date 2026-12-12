#pragma once

#include <drogon/JsonValue.h>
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
void writeJsonFast(const Json::Value &value, std::string &out);
std::string writeJsonFast(const Json::Value &value);
JsonValue jsonCppToOwn(const Json::Value &value);
Json::Value ownToJsonCpp(const JsonValue &value);
bool tryParseJsonFastToOwn(std::string_view utf8Json,
                           JsonValue &out,
                           std::string *errorOut = nullptr,
                           const SimdJsonParseOptions &options = {});
JsonValue parseJsonFastToOwn(std::string_view utf8Json,
                             std::string *errorOut = nullptr,
                             const SimdJsonParseOptions &options = {});
void appendJsonDouble(std::string &out,
                      double value,
                      unsigned precision,
                      bool decimalPlaces);
void appendJsonQuotedString(std::string &out,
                            const char *data,
                            size_t len,
                            bool emitUTF8);

}
