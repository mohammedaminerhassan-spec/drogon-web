#include "Utilities.h"
#include <cstdint>
#ifdef _WIN32
#include <windows.h>
#include <ntsecapi.h>
#include <process.h>
#include <algorithm>
#else
#include <unistd.h>
#include <string.h>
#if __cplusplus < 201103L || __cplusplus >= 201703L
#include <stdlib.h>
#include <locale.h>
#else
#include <locale>
#include <codecvt>
#endif
#endif

#if defined(USE_OPENSSL)
#include <openssl/rand.h>
#include <limits>
#elif defined(USE_BOTAN)
#include <botan/auto_rng.h>
#else
#include "crypto/md5.h"
#include "crypto/sha1.h"
#include "crypto/sha256.h"
#include "crypto/sha3.h"
#include "crypto/blake2.h"
#include <fstream>
#include <chrono>
#include <random>
#endif

#ifdef _MSC_VER
#include <intrin.h>
#else
#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif
#endif

#include <cassert>
#include <functional>
#include <memory>
#include <ultrantor/utils/Logger.h>

#if __cplusplus < 201103L || __cplusplus >= 201703L
static std::wstring utf8Toutf16(const std::string &utf8Str)
{
    std::wstring utf16Str;
    utf16Str.reserve(utf8Str.length());

    for (size_t i = 0; i < utf8Str.length();)
    {
        wchar_t unicode_char;
        if ((utf8Str[i] & 0b10000000) == 0)
        {
            unicode_char = utf8Str[i++];
        }
        else if ((utf8Str[i] & 0b11100000) == 0b11000000)
        {
            if (i + 1 >= utf8Str.length())
            {
                return L"";
            }
            unicode_char = ((utf8Str[i] & 0b00011111) << 6) |
                           (utf8Str[i + 1] & 0b00111111);
            i += 2;
        }
        else if ((utf8Str[i] & 0b11110000) == 0b11100000)
        {
            if (i + 2 >= utf8Str.length())
            {
                return L"";
            }
            unicode_char = ((utf8Str[i] & 0b00001111) << 12) |
                           ((utf8Str[i + 1] & 0b00111111) << 6) |
                           (utf8Str[i + 2] & 0b00111111);
            i += 3;
        }
        else if ((utf8Str[i] & 0b11111000) == 0b11110000)
        {
            if (i + 3 >= utf8Str.length())
            {
                return L"";
            }
            // 4-byte sequence: the code point (up to U+10FFFF) fits
            // directly in wchar_t where sizeof(wchar_t) == 4. On 16-bit
            // wchar_t platforms this path is not used - the Win32 API
            // performs UTF-16 conversion there.
            unicode_char = ((utf8Str[i] & 0b00000111) << 18) |
                           ((utf8Str[i + 1] & 0b00111111) << 12) |
                           ((utf8Str[i + 2] & 0b00111111) << 6) |
                           (utf8Str[i + 3] & 0b00111111);
            i += 4;
        }
        else
        {
            return L"";
        }

        utf16Str.push_back(unicode_char);
    }

    return utf16Str;
}

// Encodes one Unicode code point as UTF-8. The code point is taken as
// uint32_t so the width comparisons are never vacuous: on 16-bit wchar_t
// platforms (Windows) values above 0xFFFF cannot occur and the Win32 API
// handles UTF-16 conversion there instead; on 32-bit wchar_t platforms
// non-BMP code points take the 4-byte path.
static void appendCodePointUtf8(std::string &utf8Str, std::uint32_t cp)
{
    if (cp <= 0x7FU)
    {
        utf8Str.push_back(static_cast<char>(cp));
    }
    else if (cp <= 0x7FFU)
    {
        utf8Str.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        utf8Str.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    else if (cp <= 0xFFFFU)
    {
        utf8Str.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        utf8Str.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        utf8Str.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    else
    {
        utf8Str.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        utf8Str.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        utf8Str.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        utf8Str.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

static std::string utf16Toutf8(const std::wstring &utf16Str)
{
    std::string utf8Str;
    utf8Str.reserve(utf16Str.length() * 3);

    for (size_t i = 0; i < utf16Str.length(); ++i)
    {
        appendCodePointUtf8(utf8Str,
                            static_cast<std::uint32_t>(utf16Str[i]));
    }

    return utf8Str;
}
#endif

namespace ultrantor
{
namespace utils
{
std::string toUtf8(const std::wstring &wstr)
{
    if (wstr.empty())
        return {};

    std::string strTo;
#ifdef _WIN32
    int nSizeNeeded = ::WideCharToMultiByte(
        CP_UTF8, 0, &wstr[0], (int)wstr.size(), NULL, 0, NULL, NULL);
    strTo.resize(nSizeNeeded, 0);
    ::WideCharToMultiByte(CP_UTF8,
                          0,
                          &wstr[0],
                          (int)wstr.size(),
                          &strTo[0],
                          nSizeNeeded,
                          NULL,
                          NULL);
#elif __cplusplus < 201103L || __cplusplus >= 201703L
    strTo = utf16Toutf8(wstr);
#else
    std::wstring_convert<std::codecvt_utf8<wchar_t>, wchar_t> utf8conv;
    strTo = utf8conv.to_bytes(wstr);
#endif
    return strTo;
}
std::wstring fromUtf8(const std::string &str)
{
    if (str.empty())
        return {};
    std::wstring wstrTo;
#ifdef _WIN32
    int nSizeNeeded =
        ::MultiByteToWideChar(CP_UTF8, 0, &str[0], (int)str.size(), NULL, 0);
    wstrTo.resize(nSizeNeeded, 0);
    ::MultiByteToWideChar(
        CP_UTF8, 0, &str[0], (int)str.size(), &wstrTo[0], nSizeNeeded);
#elif __cplusplus < 201103L || __cplusplus >= 201703L
    wstrTo = utf8Toutf16(str);
#else
    std::wstring_convert<std::codecvt_utf8<wchar_t>, wchar_t> utf8conv;
    try
    {
        wstrTo = utf8conv.from_bytes(str);
    }
    catch (...)
    {
    }
#endif
    return wstrTo;
}

std::wstring toWidePath(const std::string &strUtf8Path)
{
    auto wstrPath{fromUtf8(strUtf8Path)};
#ifdef _WIN32
    std::replace(wstrPath.begin(), wstrPath.end(), L'/', L'\\');
#endif
    return wstrPath;
}

std::string fromWidePath(const std::wstring &wstrPath)
{
#ifdef _WIN32
    auto srcPath{wstrPath};
    std::replace(srcPath.begin(), srcPath.end(), L'\\', L'/');
#else
    auto &srcPath{wstrPath};
#endif
    return toUtf8(srcPath);
}

#define STRINGIFY(x) #x
#define TOSTRING(x) STRINGIFY(x)

std::string tlsBackend()
{
    return TOSTRING(ULTRANTOR_TLS_PROVIDER);
}
#undef TOSTRING
#undef STRINGIFY

#if !defined(USE_BOTAN) && !defined(USE_OPENSSL)
Hash128 md5(const void *data, size_t len)
{
    MD5_CTX ctx;
    ultrantor_md5_init(&ctx);
    ultrantor_md5_update(&ctx, (const unsigned char *)data, len);
    Hash128 hash;
    ultrantor_md5_final(&ctx, (unsigned char *)&hash);
    return hash;
}

Hash160 sha1(const void *data, size_t len)
{
    SHA1_CTX ctx;
    ultrantor_sha1_init(&ctx);
    ultrantor_sha1_update(&ctx, (const unsigned char *)data, len);
    Hash160 hash;
    ultrantor_sha1_final((unsigned char *)&hash, &ctx);
    return hash;
}

Hash256 sha256(const void *data, size_t len)
{
    SHA256_CTX ctx;
    ultrantor_sha256_init(&ctx);
    ultrantor_sha256_update(&ctx, (const unsigned char *)data, len);
    Hash256 hash;
    ultrantor_sha256_final(&ctx, (unsigned char *)&hash);
    return hash;
}

Hash256 sha3(const void *data, size_t len)
{
    Hash256 hash;
    ultrantor_sha3((const unsigned char *)data, len, &hash, sizeof(hash));
    return hash;
}

Hash256 blake2b(const void *data, size_t len)
{
    Hash256 hash;
    ultrantor_blake2b(&hash, sizeof(hash), data, len, NULL, 0);
    return hash;
}
#endif

std::string toHexString(const void *data, size_t len)
{
    std::string str;
    str.resize(len * 2);
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = ((const unsigned char *)data)[i];
        str[i * 2] = "0123456789ABCDEF"[c >> 4];
        str[i * 2 + 1] = "0123456789ABCDEF"[c & 0xf];
    }
    return str;
}

#if !defined(USE_BOTAN) && !defined(USE_OPENSSL)
static bool systemRandomBytes(void *ptr, size_t size)
{
#if defined(__BSD__) || defined(__APPLE__)
    arc4random_buf(ptr, size);
    return true;
#elif defined(__linux__) && \
    ((defined(__GLIBC__) && \
      (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 25))))
    return getentropy(ptr, size) != -1;
#elif defined(_WIN32)
    return RtlGenRandom(ptr, (ULONG)size);
#elif defined(__unix__) || defined(__HAIKU__)
    thread_local std::unique_ptr<FILE, std::function<void(FILE *)> > fptr(
        fopen("/dev/urandom", "rb"), [](FILE *ptr) {
            if (ptr != nullptr)
                fclose(ptr);
        });
    if (fptr == nullptr)
    {
        LOG_FATAL << "Failed to open /dev/urandom for randomness";
        abort();
    }
    if (fread(ptr, 1, size, fptr.get()) == size)
        return true;
#endif
    return false;
}
#endif

struct RandomPool
{
    unsigned char bytes[256]{};
    size_t offset{sizeof(bytes)};
    int pid{0};
};

inline int currentProcessId()
{
#ifdef _WIN32
    return _getpid();
#else
    return static_cast<int>(getpid());
#endif
}

bool secureRandomBytes(void *data, size_t len)
{
#if defined(USE_OPENSSL)
    for (size_t i = 0; i < len; i += (std::numeric_limits<int>::max)())
    {
        int fillSize =
            (int)(std::min)(len - i, (size_t)(std::numeric_limits<int>::max)());
        if (!RAND_bytes((unsigned char *)data + i, fillSize))
            return false;
    }
    return true;
#elif defined(USE_BOTAN)
    thread_local Botan::AutoSeeded_RNG rng;
    rng.randomize((unsigned char *)data, len);
    return true;
#else
    thread_local RandomPool pool;
    unsigned char *out = static_cast<unsigned char *>(data);
    size_t written = 0;
    while (written < len)
    {
        if (pool.pid != currentProcessId() ||
            pool.offset >= sizeof(pool.bytes))
        {
            if (!systemRandomBytes(pool.bytes, sizeof(pool.bytes)))
                return false;
            pool.offset = 0;
            pool.pid = currentProcessId();
        }
        const size_t available = sizeof(pool.bytes) - pool.offset;
        const size_t remaining = len - written;
        const size_t chunk = available < remaining ? available : remaining;
        memcpy(out + written, pool.bytes + pool.offset, chunk);
        memset(pool.bytes + pool.offset, 0, chunk);
        pool.offset += chunk;
        written += chunk;
    }
    return true;
#endif
}

}
}
