#pragma once

#include <drogon/JsonValue.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace drogon::detail
{
struct SimdJsonParseOptions
{
    size_t maxDepth = 512;
    size_t maxElements = 1000000;
    size_t maxBytes = 64 * 1024 * 1024;
    bool bigintAsDouble = true;
    size_t maxRetainedBytes = kJsonDefaultMaxRetainedBytes;
};
SimdJsonParseOptions toBridgeParseOptions(
    const JsonValueParseOptions &options);
JsonValue parseJsonFast(std::string_view utf8Json,
                        std::string *errorOut = nullptr,
                        const SimdJsonParseOptions &options = {});
bool tryParseJsonFast(std::string_view utf8Json,
                      JsonValue &out,
                      std::string *errorOut = nullptr,
                      const SimdJsonParseOptions &options = {});
bool tryParseJsonFastPadded(const char *data,
                            size_t len,
                            JsonValue &out,
                            std::string *errorOut = nullptr,
                            const SimdJsonParseOptions &options = {});
unsigned simdjsonBridgeVersion() noexcept;
void writeJsonFast(const JsonValue &value, std::string &out);
std::string writeJsonFast(const JsonValue &value);
bool tryParseJsonFastToOwn(std::string_view utf8Json,
                           JsonValue &out,
                           std::string *errorOut = nullptr,
                           const SimdJsonParseOptions &options = {});
JsonValue parseJsonFastToOwn(std::string_view utf8Json,
                             std::string *errorOut = nullptr,
                             const SimdJsonParseOptions &options = {});
bool tryParseJsonFastOnDemand(std::string_view utf8Json,
                              JsonValue &out,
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
void appendJsonInt64(std::string &out, int64_t value);
void appendJsonUInt64(std::string &out, uint64_t value);
std::size_t simdjsonDomParserRetainedCapacity() noexcept;
std::size_t simdjsonOnDemandParserRetainedCapacity() noexcept;

}
