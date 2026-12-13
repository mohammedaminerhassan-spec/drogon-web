#pragma once

#include <drogon/exports.h>
#include <cstdint>
#include <string>
#include <string_view>

namespace drogon
{
namespace utils
{
struct PasswordHashOptions
{
    uint32_t memoryKiB{19456};
    uint32_t iterations{2};
    uint32_t parallelism{1};
    uint32_t saltLength{16};
    uint32_t hashLength{32};
};
DROGON_EXPORT std::string hashPassword(
    std::string_view password,
    const PasswordHashOptions &options = PasswordHashOptions{});
DROGON_EXPORT bool verifyPassword(std::string_view password,
                                  std::string_view phcString) noexcept;
DROGON_EXPORT bool needsRehash(std::string_view phcString,
                               const PasswordHashOptions &policy =
                                   PasswordHashOptions{});
DROGON_EXPORT bool verifyPasswordAndRehash(
    std::string_view password,
    std::string_view phcString,
    std::string &rehashOut,
    const PasswordHashOptions &policy = PasswordHashOptions{});
}
}
