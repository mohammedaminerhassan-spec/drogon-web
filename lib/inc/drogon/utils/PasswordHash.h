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
// All Argon2 work in this header (hash, verify, and dummy timing
// runs) is synchronous on the calling thread and draws from a
// process-wide memory budget: the sum of memoryKiB over concurrent
// operations is capped at 512 MiB and excess callers block until
// budget frees. Callers on an IO loop should offload to a worker
// pool. Verification additionally rejects stored parameters above
// 128 MiB memory or 256 MiB memory-times-iterations (fail closed,
// needsRehash reports true); dummy timing work runs at the current
// policy parameters (verifyPasswordAndRehash) or the defaults
// (verifyPassword, which takes no policy).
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
