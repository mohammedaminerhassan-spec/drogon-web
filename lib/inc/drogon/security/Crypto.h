#pragma once

#include <drogon/exports.h>
#include <cstddef>
#include <string>
#include <string_view>

namespace drogon
{
namespace security
{

// Constant-time equality for secrets. The lengths are folded into the
// result, so values of different lengths never compare equal. Length
// itself is not treated as secret, which matches the behaviour of the
// underlying CRYPTO_memcmp based helper in drogon::utils. Never use
// operator== or memcmp on tokens, MACs or password hashes.
DROGON_EXPORT bool constantTimeEqual(std::string_view a,
                                     std::string_view b) noexcept;

// Fill ptr with size bytes from the operating system CSPRNG
// (RAND_bytes when OpenSSL is the TLS provider). Returns false if the
// generator failed; ptr contents are then unspecified and must not be
// used as key material.
DROGON_EXPORT bool secureRandomBytes(void *ptr, std::size_t size) noexcept;

// Random bytes as a string. Returns an empty string when byteCount is
// zero. Throws std::invalid_argument when byteCount exceeds the
// documented maximum and std::runtime_error when the CSPRNG fails.
DROGON_EXPORT std::string secureRandomBytesString(std::size_t byteCount);

// HMAC-SHA256 computed with the OpenSSL 3 EVP_MAC interface.
// Throws std::runtime_error on failure.
DROGON_EXPORT std::string hmacSha256(std::string_view key,
                                     std::string_view data);

// BLAKE3 hash (32-byte output) via the self-contained trantor
// implementation (portable core, AVX2-accelerated one-shot path on
// x86-64). Returns the raw digest bytes as a string.
DROGON_EXPORT std::string blake3(std::string_view data);

// BLAKE3 hash as lowercase hex (64 characters).
DROGON_EXPORT std::string blake3Hex(std::string_view data);

}
}
