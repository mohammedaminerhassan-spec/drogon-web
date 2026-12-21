#pragma once

// ---------------------------------------------------------------------------
// PicoScan.h — Single-pass SIMD (AVX2 / SSE2) + 64-bit SWAR scanners for
// ultrantor HTTP/1.1 parsing, outbound header sanitization, and WebSocket
// ASCII/UTF-8 fast-paths.
//
// Design inspired by picohttpparser (as used by Cinatra), rewritten cleanly
// for ultrantor with zero external/Asio dependencies, strict RFC 9112/3629
// parity, runtime AVX2 dispatch, and endian-safe comparisons.
// ---------------------------------------------------------------------------

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || \
    defined(_M_IX86)
#include <immintrin.h>
#define ULTRANTOR_SCAN_X86 1
#if defined(_MSC_VER) && !defined(__GNUC__) && !defined(__clang__)
#include <intrin.h>
#elif defined(__GNUC__) || defined(__clang__)
#define ULTRANTOR_SCAN_RUNTIME_AVX2 1
#endif
#if defined(__AVX2__)
#define ULTRANTOR_SCAN_COMPILE_AVX2 1
#endif
#if defined(__SSE2__) || defined(_M_X64) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define ULTRANTOR_SCAN_SSE2 1
#endif
#endif

namespace ultrantor
{
namespace http
{
namespace scan
{

inline constexpr std::uint64_t kSwarOnes = 0x0101010101010101ULL;
inline constexpr std::uint64_t kSwarHigh = 0x8080808080808080ULL;

inline bool hasZeroByte64(std::uint64_t v) noexcept
{
    return ((v - kSwarOnes) & ~v & kSwarHigh) != 0;
}

inline std::uint64_t loadU64(const char *p) noexcept
{
    std::uint64_t w = 0;
    std::memcpy(&w, p, sizeof(w));
    return w;
}

#if defined(ULTRANTOR_SCAN_X86)
inline unsigned firstBit32(std::uint32_t mask) noexcept
{
#if defined(_MSC_VER) && !defined(__GNUC__) && !defined(__clang__)
    unsigned long idx = 0;
    _BitScanForward(&idx, mask);
    return static_cast<unsigned>(idx);
#else
    return static_cast<unsigned>(__builtin_ctz(mask));
#endif
}
#endif

inline bool hasAvx2() noexcept
{
#if defined(ULTRANTOR_SCAN_COMPILE_AVX2)
    return true;
#elif defined(ULTRANTOR_SCAN_RUNTIME_AVX2)
    static const bool supported = __builtin_cpu_supports("avx2") != 0;
    return supported;
#else
    return false;
#endif
}

// ---------- Byte & delimiter scanners ----------

#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2) || \
    defined(ULTRANTOR_SCAN_COMPILE_AVX2)
#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2)
__attribute__((target("avx2")))
#endif
inline const char *findByteAvx2(const char *p,
                                std::size_t len,
                                char needle,
                                std::size_t &consumed) noexcept
{
    const __m256i vneedle = _mm256_set1_epi8(needle);
    std::size_t i = 0;
    while (i + 32 <= len)
    {
        const __m256i v = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(p + i));
        const std::uint32_t m = static_cast<std::uint32_t>(
            _mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vneedle)));
        if (m != 0)
        {
            consumed = i + firstBit32(m);
            return p + consumed;
        }
        i += 32;
    }
    consumed = i;
    return nullptr;
}
#endif

inline const char *findByte(const char *p,
                            std::size_t len,
                            char needle) noexcept
{
    if (len == 0 || p == nullptr)
        return nullptr;
    std::size_t i = 0;
#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2) || \
    defined(ULTRANTOR_SCAN_COMPILE_AVX2)
    if (len >= 32 && hasAvx2())
    {
        if (const char *hit = findByteAvx2(p, len, needle, i))
            return hit;
    }
#endif
    if (i + 16 <= len)
    {
        if (const void *hit = std::memchr(p + i,
                                          static_cast<unsigned char>(needle),
                                          len - i))
        {
            return static_cast<const char *>(hit);
        }
        return nullptr;
    }
    for (; i < len; ++i)
    {
        if (p[i] == needle)
            return p + i;
    }
    return nullptr;
}

#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2) || \
    defined(ULTRANTOR_SCAN_COMPILE_AVX2)
#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2)
__attribute__((target("avx2")))
#endif
inline const char *findCRLFAvx2(const char *p,
                                std::size_t len,
                                std::size_t &consumed) noexcept
{
    const __m256i cr = _mm256_set1_epi8('\r');
    std::size_t i = 0;
    while (i + 32 <= len)
    {
        const __m256i v = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(p + i));
        std::uint32_t m = static_cast<std::uint32_t>(
            _mm256_movemask_epi8(_mm256_cmpeq_epi8(v, cr)));
        while (m != 0)
        {
            const std::size_t idx = i + firstBit32(m);
            if (idx + 1 < len && p[idx + 1] == '\n')
            {
                consumed = idx;
                return p + idx;
            }
            m &= (m - 1);
        }
        i += 32;
    }
    consumed = i;
    return nullptr;
}

#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2)
__attribute__((target("avx2")))
#endif
inline const char *findHeaderEndAvx2(const char *p,
                                     std::size_t len,
                                     std::size_t &consumed) noexcept
{
    const __m256i cr = _mm256_set1_epi8('\r');
    std::size_t i = 0;
    while (i + 32 <= len)
    {
        const __m256i v = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(p + i));
        std::uint32_t m = static_cast<std::uint32_t>(
            _mm256_movemask_epi8(_mm256_cmpeq_epi8(v, cr)));
        while (m != 0)
        {
            const std::size_t idx = i + firstBit32(m);
            if (idx + 3 < len && p[idx + 1] == '\n' && p[idx + 2] == '\r' &&
                p[idx + 3] == '\n')
            {
                consumed = idx;
                return p + idx;
            }
            m &= (m - 1);
        }
        i += 32;
    }
    consumed = i;
    return nullptr;
}
#endif

// Finds the first "\r\n" in [p, p + len). Returns pointer to '\r' or nullptr.
inline const char *findCRLF(const char *p, std::size_t len) noexcept
{
    if (len < 2 || p == nullptr)
        return nullptr;
    std::size_t i = 0;
#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2) || \
    defined(ULTRANTOR_SCAN_COMPILE_AVX2)
    if (len >= 32 && hasAvx2())
    {
        if (const char *hit = findCRLFAvx2(p, len, i))
            return hit;
    }
#endif
    while (i + 1 < len)
    {
        const void *hit = std::memchr(p + i, '\r', len - 1 - i);
        if (hit == nullptr)
            return nullptr;
        const char *q = static_cast<const char *>(hit);
        if (q[1] == '\n')
            return q;
        i = static_cast<std::size_t>(q - p) + 1;
    }
    return nullptr;
}

// Finds the first "\r\n\r\n" in [p, p + len). Returns pointer to first '\r'
// or nullptr.
inline const char *findHeaderEnd(const char *p, std::size_t len) noexcept
{
    if (len < 4 || p == nullptr)
        return nullptr;
    std::size_t i = 0;
#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2) || \
    defined(ULTRANTOR_SCAN_COMPILE_AVX2)
    if (len >= 32 && hasAvx2())
    {
        if (const char *hit = findHeaderEndAvx2(p, len, i))
            return hit;
    }
#endif
    while (i + 3 < len)
    {
        const void *hit = std::memchr(p + i, '\r', len - 3 - i);
        if (hit == nullptr)
            return nullptr;
        const char *q = static_cast<const char *>(hit);
        if (q[1] == '\n' && q[2] == '\r' && q[3] == '\n')
            return q;
        i = static_cast<std::size_t>(q - p) + 1;
    }
    return nullptr;
}

// ---------- Control-byte & HTTP header/target validators ----------

#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2) || \
    defined(ULTRANTOR_SCAN_COMPILE_AVX2)
#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2)
__attribute__((target("avx2")))
#endif
inline bool isValidHeaderValueAvx2(const char *p,
                                   std::size_t len,
                                   std::size_t &consumed) noexcept
{
    const __m256i neg1 = _mm256_set1_epi8(-1);
    const __m256i twenty = _mm256_set1_epi8(0x20);
    const __m256i tab = _mm256_set1_epi8('\t');
    const __m256i del = _mm256_set1_epi8(0x7F);
    std::size_t i = 0;
    while (i + 32 <= len)
    {
        const __m256i v = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(p + i));
        const __m256i lt20 = _mm256_and_si256(_mm256_cmpgt_epi8(v, neg1),
                                              _mm256_cmpgt_epi8(twenty, v));
        const __m256i badCtl =
            _mm256_andnot_si256(_mm256_cmpeq_epi8(v, tab), lt20);
        const __m256i bad =
            _mm256_or_si256(badCtl, _mm256_cmpeq_epi8(v, del));
        if (_mm256_movemask_epi8(bad) != 0)
            return false;
        i += 32;
    }
    consumed = i;
    return true;
}

#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2)
__attribute__((target("avx2")))
#endif
inline bool validateTargetAvx2(const char *p,
                               std::size_t len,
                               std::size_t &consumed,
                               std::size_t &queryPosOut) noexcept
{
    const __m256i neg1 = _mm256_set1_epi8(-1);
    const __m256i twenty = _mm256_set1_epi8(0x20);
    const __m256i del = _mm256_set1_epi8(0x7F);
    const __m256i qmark = _mm256_set1_epi8('?');
    std::size_t i = 0;
    while (i + 32 <= len)
    {
        const __m256i v = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(p + i));
        const __m256i lt20 = _mm256_and_si256(_mm256_cmpgt_epi8(v, neg1),
                                              _mm256_cmpgt_epi8(twenty, v));
        const __m256i bad =
            _mm256_or_si256(lt20, _mm256_cmpeq_epi8(v, del));
        if (_mm256_movemask_epi8(bad) != 0)
            return false;
        if (queryPosOut == std::string_view::npos)
        {
            const std::uint32_t qm = static_cast<std::uint32_t>(
                _mm256_movemask_epi8(_mm256_cmpeq_epi8(v, qmark)));
            if (qm != 0)
                queryPosOut = i + firstBit32(qm);
        }
        i += 32;
    }
    consumed = i;
    return true;
}

#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2)
__attribute__((target("avx2")))
#endif
inline bool scanAsciiAvx2(const char *p,
                          std::size_t len,
                          std::size_t &consumed,
                          std::size_t &firstNonAscii) noexcept
{
    std::size_t i = 0;
    while (i + 32 <= len)
    {
        const __m256i v = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(p + i));
        const std::uint32_t m =
            static_cast<std::uint32_t>(_mm256_movemask_epi8(v));
        if (m != 0)
        {
            firstNonAscii = i + firstBit32(m);
            consumed = i;
            return false;
        }
        i += 32;
    }
    consumed = i;
    return true;
}
#endif

// Forbids NUL, CR, LF, DEL and control bytes < 0x20 except HTAB ('\t').
inline bool isValidHeaderValue(const char *p, std::size_t len) noexcept
{
    if (len == 0)
        return true;
    std::size_t i = 0;
#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2) || \
    defined(ULTRANTOR_SCAN_COMPILE_AVX2)
    if (len >= 32 && hasAvx2())
    {
        if (!isValidHeaderValueAvx2(p, len, i))
            return false;
    }
#endif
    constexpr std::uint64_t kCrMask = 0x0D0D0D0D0D0D0D0DULL;
    constexpr std::uint64_t kLfMask = 0x0A0A0A0A0A0A0A0AULL;
    constexpr std::uint64_t kDelMask = 0x7F7F7F7F7F7F7F7FULL;
    constexpr std::uint64_t kLowMask = 0xE0E0E0E0E0E0E0E0ULL;
    while (i + 8 <= len)
    {
        const std::uint64_t w = loadU64(p + i);
        if (hasZeroByte64(w) || hasZeroByte64(w ^ kCrMask) ||
            hasZeroByte64(w ^ kLfMask))
            return false;
        if (hasZeroByte64(w & kLowMask) || hasZeroByte64(w ^ kDelMask))
        {
            for (std::size_t j = i; j < i + 8; ++j)
            {
                const unsigned char c = static_cast<unsigned char>(p[j]);
                if ((c < 0x20 && c != '\t') || c == 0x7F)
                    return false;
            }
        }
        i += 8;
    }
    for (; i < len; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(p[i]);
        if (c == '\0' || c == '\r' || c == '\n' || c == 0x7F ||
            (c < 0x20 && c != '\t'))
            return false;
    }
    return true;
}

// Single-pass check for '\0', '\r', or '\n' (outbound header sanitization).
inline bool hasCrLfOrNul(const char *p, std::size_t len) noexcept
{
    constexpr std::uint64_t kCrMask = 0x0D0D0D0D0D0D0D0DULL;
    constexpr std::uint64_t kLfMask = 0x0A0A0A0A0A0A0A0AULL;
    std::size_t i = 0;
    while (i + 8 <= len)
    {
        const std::uint64_t w = loadU64(p + i);
        if (hasZeroByte64(w) || hasZeroByte64(w ^ kCrMask) ||
            hasZeroByte64(w ^ kLfMask))
            return true;
        i += 8;
    }
    for (; i < len; ++i)
    {
        const char c = p[i];
        if (c == '\r' || c == '\n' || c == '\0')
            return true;
    }
    return false;
}

// Single-pass check for bare '\n' or '\0' inside an already CRLF-delimited line.
inline bool hasLfOrNul(const char *p, std::size_t len) noexcept
{
    constexpr std::uint64_t kLfMask = 0x0A0A0A0A0A0A0A0AULL;
    std::size_t i = 0;
    while (i + 8 <= len)
    {
        const std::uint64_t w = loadU64(p + i);
        if (hasZeroByte64(w) || hasZeroByte64(w ^ kLfMask))
            return true;
        i += 8;
    }
    for (; i < len; ++i)
    {
        const char c = p[i];
        if (c == '\n' || c == '\0')
            return true;
    }
    return false;
}

// Single-pass request-target validation (forbids < 0x20 and 0x7F) while also
// recording the index of the first '?' (std::string_view::npos if none).
inline bool validateRequestTargetAndFindQuery(
    const char *p,
    std::size_t len,
    std::size_t &queryPosOut) noexcept
{
    queryPosOut = std::string_view::npos;
    std::size_t i = 0;
#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2) || \
    defined(ULTRANTOR_SCAN_COMPILE_AVX2)
    if (len >= 32 && hasAvx2())
    {
        if (!validateTargetAvx2(p, len, i, queryPosOut))
            return false;
    }
#endif
    constexpr std::uint64_t kDelMask = 0x7F7F7F7F7F7F7F7FULL;
    constexpr std::uint64_t kLowMask = 0xE0E0E0E0E0E0E0E0ULL;
    constexpr std::uint64_t kQMarkMask = 0x3F3F3F3F3F3F3F3FULL;
    while (i + 8 <= len)
    {
        const std::uint64_t w = loadU64(p + i);
        if (hasZeroByte64(w & kLowMask) || hasZeroByte64(w ^ kDelMask))
        {
            for (std::size_t j = i; j < i + 8; ++j)
            {
                const unsigned char c = static_cast<unsigned char>(p[j]);
                if (c < 0x20 || c == 0x7F)
                    return false;
            }
        }
        if (queryPosOut == std::string_view::npos &&
            hasZeroByte64(w ^ kQMarkMask))
        {
            for (std::size_t j = i; j < i + 8; ++j)
            {
                if (p[j] == '?')
                {
                    queryPosOut = j;
                    break;
                }
            }
        }
        i += 8;
    }
    for (; i < len; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(p[i]);
        if (c < 0x20 || c == 0x7F)
            return false;
        if (queryPosOut == std::string_view::npos && c == '?')
            queryPosOut = i;
    }
    return true;
}

// Fast ASCII-prefix scan for UTF-8 validation. Returns true if every byte in
// [p, p + len) is < 0x80; otherwise returns false and writes the index of the
// first non-ASCII byte to firstNonAscii.
inline bool scanAscii(const char *p,
                      std::size_t len,
                      std::size_t &firstNonAscii) noexcept
{
    std::size_t i = 0;
#if defined(ULTRANTOR_SCAN_RUNTIME_AVX2) || \
    defined(ULTRANTOR_SCAN_COMPILE_AVX2)
    if (len >= 32 && hasAvx2())
    {
        if (!scanAsciiAvx2(p, len, i, firstNonAscii))
            return false;
    }
#endif
    while (i + 8 <= len)
    {
        if ((loadU64(p + i) & kSwarHigh) != 0)
            break;
        i += 8;
    }
    for (; i < len; ++i)
    {
        if ((static_cast<unsigned char>(p[i]) & 0x80u) != 0)
        {
            firstNonAscii = i;
            return false;
        }
    }
    firstNonAscii = len;
    return true;
}

// Exact RFC ASCII case-insensitive equality (no false matches on '[' vs '{').
inline bool iequalsAsciiFast(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
        return false;
    const char *pa = a.data();
    const char *pb = b.data();
    const std::size_t n = a.size();
    for (std::size_t i = 0; i < n; ++i)
    {
        const unsigned char ca = static_cast<unsigned char>(pa[i]);
        const unsigned char cb = static_cast<unsigned char>(pb[i]);
        if (ca == cb)
            continue;
        if ((ca ^ cb) != 0x20u)
            return false;
        const unsigned char lower = static_cast<unsigned char>(ca | 0x20u);
        if (lower < 'a' || lower > 'z')
            return false;
    }
    return true;
}

} // namespace scan
} // namespace http
} // namespace ultrantor
