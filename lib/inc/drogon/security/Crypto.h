#pragma once

#include <drogon/exports.h>
#include <cstddef>
#include <string>
#include <string_view>

namespace drogon
{
namespace security
{
DROGON_EXPORT bool constantTimeEqual(std::string_view a,
                                     std::string_view b) noexcept;
DROGON_EXPORT bool secureRandomBytes(void *ptr, std::size_t size) noexcept;
DROGON_EXPORT std::string secureRandomBytesString(std::size_t byteCount);
DROGON_EXPORT std::string hmacSha256(std::string_view key,
                                     std::string_view data);
DROGON_EXPORT std::string blake3(std::string_view data);
DROGON_EXPORT std::string blake3Hex(std::string_view data);

}
}
