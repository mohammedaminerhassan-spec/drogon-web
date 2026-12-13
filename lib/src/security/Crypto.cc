#include <drogon/security/Crypto.h>
#include <drogon/utils/Utilities.h>
#include <trantor/utils/crypto/blake3.h>
#include <array>
#include <stdexcept>

namespace drogon
{
namespace security
{

bool constantTimeEqual(std::string_view a, std::string_view b) noexcept
{
    // drogon::utils::constantTimeEqual uses CRYPTO_memcmp over the
    // common prefix and folds the length difference into the result
    // (see lib/src/Utilities.cc). This wrapper keeps OpenSSL headers
    // out of the public security headers.
    return drogon::utils::constantTimeEqual(a, b);
}

bool secureRandomBytes(void *ptr, std::size_t size) noexcept
{
    if (ptr == nullptr && size != 0)
        return false;
    if (size == 0)
        return true;
    return drogon::utils::secureRandomBytes(ptr, size);
}

std::string secureRandomBytesString(std::size_t byteCount)
{
    constexpr std::size_t kMaxRandomBytes = 4096;
    if (byteCount > kMaxRandomBytes)
    {
        throw std::invalid_argument(
            "secureRandomBytesString: byteCount exceeds maximum of 4096");
    }
    std::string bytes(byteCount, '\0');
    if (byteCount != 0 &&
        !drogon::utils::secureRandomBytes(bytes.data(), bytes.size()))
    {
        throw std::runtime_error(
            "secureRandomBytesString: failed to generate random bytes");
    }
    return bytes;
}

std::string hmacSha256(std::string_view key, std::string_view data)
{
    return drogon::utils::hmacSha256(key, data);
}

std::string blake3(std::string_view data)
{
    std::array<std::uint8_t, 32> digest{};
    trantor::blake3Hash(data.data(), data.size(), digest.data());
    return std::string(reinterpret_cast<const char *>(digest.data()),
                       digest.size());
}

std::string blake3Hex(std::string_view data)
{
    constexpr char hex[] = "0123456789abcdef";
    std::array<std::uint8_t, 32> digest{};
    trantor::blake3Hash(data.data(), data.size(), digest.data());
    std::string out;
    out.reserve(64);
    for (const std::uint8_t byte : digest)
    {
        out.push_back(hex[(byte >> 4) & 0xf]);
        out.push_back(hex[byte & 0xf]);
    }
    return out;
}

}
}
