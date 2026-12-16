#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <ultrantor/utils/Utilities.h>
#include <drogon/config.h>
#ifdef USE_BROTLI
#include <brotli/decode.h>
#include <brotli/encode.h>
#endif
#ifdef USE_ZSTD
#include <zstd.h>
#endif
#ifdef _WIN32
#include <rpc.h>
#include <direct.h>
#include <io.h>
#include <iomanip>
#else
#if USE_BOOST_UUID
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_generators.hpp>
#else
#include <uuid.h>
#endif
#include <unistd.h>
#endif
#include <zlib.h>
#include <sstream>
#include <string>
#include <mutex>
#include <random>
#include <algorithm>
#include <array>
#include <locale>
#include <clocale>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <stdarg.h>
#if defined(__has_include)
#if __has_include(<openssl/evp.h>) && __has_include(<openssl/crypto.h>) && \
    __has_include(<openssl/core_names.h>)
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#if defined(OPENSSL_VERSION_NUMBER) && \
    OPENSSL_VERSION_NUMBER >= 0x30000000L
#define DROGON_UTILITIES_HAVE_OPENSSL_EVP_MAC 1
#endif
#endif
#endif

#ifdef _WIN32

char *strptime(const char *s, const char *f, struct tm *tm)
{
    std::istringstream input(s);
    input.imbue(std::locale(setlocale(LC_ALL, nullptr)));
    input >> std::get_time(tm, f);
    if (input.fail())
    {
        return nullptr;
    }
    return (char *)(s + input.tellg());
}

time_t timegm(struct tm *tm)
{
    struct tm my_tm;

    memcpy(&my_tm, tm, sizeof(struct tm));
    return _mkgmtime(&my_tm);
}
#endif

#ifdef __HAIKU__
extern "C" time_t timegm(struct tm *tm);
#endif

namespace drogon
{
namespace utils
{
static constexpr std::string_view base64Chars =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "abcdefghijklmnopqrstuvwxyz"
    "0123456789+/";

static constexpr std::string_view urlBase64Chars =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "abcdefghijklmnopqrstuvwxyz"
    "0123456789-_";

class Base64CharMap
{
  public:
    Base64CharMap()
    {
        char index = 0;
        for (int c = 'A'; c <= 'Z'; ++c)
        {
            charMap_[c] = index++;
        }
        for (int c = 'a'; c <= 'z'; ++c)
        {
            charMap_[c] = index++;
        }
        for (int c = '0'; c <= '9'; ++c)
        {
            charMap_[c] = index++;
        }
        charMap_[static_cast<int>('+')] = charMap_[static_cast<int>('-')] =
            index++;
        charMap_[static_cast<int>('/')] = charMap_[static_cast<int>('_')] =
            index;
        charMap_[0] = char(0xff);
    }

    char getIndex(const char c) const noexcept
    {
        // Index with unsigned char: a signed negative index for
        // bytes >= 0x80 would read below the table (UB).
        return charMap_[static_cast<unsigned char>(c)];
    }

  private:
    char charMap_[256]{0};
};

static const Base64CharMap base64CharMap;

static inline bool isBase64(unsigned char c)
{
    if (isalnum(c))
        return true;
    switch (c)
    {
        case '+':
        case '/':
        case '-':
        case '_':
            return true;
    }
    return false;
}

bool isInteger(std::string_view str)
{
    for (auto c : str)
        if (c < '0' || c > '9')
            return false;
    return true;
}

bool isBase64(std::string_view str)
{
    if (str.empty())
        return false;

    size_t padding = 0;
    if (str.back() == '=')
        padding++;
    if (str.size() > 1 && str[str.size() - 2] == '=')
        padding++;

    for (size_t i = 0; i < str.size() - padding; ++i)
    {
        if (!isBase64(str[i]))
            return false;
    }

    if (padding > 0 && (str.size() % 4 != 0))
        return false;

    return true;
}

bool isValidUTF8(std::string_view str)
{
    for (size_t i = 0; i < str.size();)
    {
        // SWAR fast path: 8 ASCII bytes at a time. memcpy loads avoid
        // unaligned-access UB; the high-bit test is exact (no false
        // negatives), and the scalar loop below re-checks any word
        // containing a non-ASCII byte plus the tail (<8 bytes).
        if (i + 8 <= str.size())
        {
            std::uint64_t word = 0;
            std::memcpy(&word, str.data() + i, sizeof(word));
            if ((word & 0x8080808080808080ULL) == 0)
            {
                i += 8;
                continue;
            }
        }
        const auto first = static_cast<unsigned char>(str[i]);
        if (first <= 0x7f)
        {
            ++i;
            continue;
        }

        size_t continuationCount;
        if (first >= 0xc2 && first <= 0xdf)
            continuationCount = 1;
        else if (first >= 0xe0 && first <= 0xef)
            continuationCount = 2;
        else if (first >= 0xf0 && first <= 0xf4)
            continuationCount = 3;
        else
            return false;

        if (continuationCount > str.size() - i - 1)
            return false;

        const auto second = static_cast<unsigned char>(str[i + 1]);
        if (second < 0x80 || second > 0xbf ||
            (first == 0xe0 && second < 0xa0) ||
            (first == 0xed && second > 0x9f) ||
            (first == 0xf0 && second < 0x90) ||
            (first == 0xf4 && second > 0x8f))
            return false;

        for (size_t j = 2; j <= continuationCount; ++j)
        {
            const auto byte = static_cast<unsigned char>(str[i + j]);
            if (byte < 0x80 || byte > 0xbf)
                return false;
        }
        i += continuationCount + 1;
    }
    return true;
}

std::string genRandomString(int length)
{
    if (length <= 0)
        return std::string();
    static constexpr std::string_view char_space =
        "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    static constexpr unsigned char kAcceptLimit =
        static_cast<unsigned char>(256 - (256 % char_space.size()));
    static_assert(kAcceptLimit == 248);

    std::string str;
    str.resize(static_cast<size_t>(length));
    size_t produced = 0;
    std::array<unsigned char, 64> randomBytes;
    while (produced < str.size())
    {
        if (!secureRandomBytes(randomBytes.data(), randomBytes.size()))
            throw std::runtime_error(
                "Failed to generate random bytes for genRandomString");
        for (const unsigned char byte : randomBytes)
        {
            if (byte >= kAcceptLimit)
                continue;
            str[produced++] = char_space[byte % char_space.size()];
            if (produced == str.size())
                break;
        }
    }

    return str;
}

namespace
{
// Returns -1 for a non-hex byte. Table-driven scalar conversion keeps
// the original reject-on-invalid contract without duplicating the
// two-digit decode logic in both public helpers.
inline int hexDigitValue(unsigned char c) noexcept
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
}  // namespace

std::vector<char> hexToBinaryVector(const char *ptr, size_t length)
{
    // An odd length or null data with nonzero length cannot be
    // decoded; the previous assert-only guard read one byte past
    // the end in release builds for odd lengths.
    if (length % 2 != 0 || (ptr == nullptr && length != 0))
        return std::vector<char>();
    std::vector<char> ret(length / 2, '\0');
    for (size_t i = 0; i < ret.size(); ++i)
    {
        const size_t p = i * 2;
        const int hi =
            hexDigitValue(static_cast<unsigned char>(ptr[p]));
        const int lo =
            hexDigitValue(static_cast<unsigned char>(ptr[p + 1]));
        if (hi < 0 || lo < 0)
            return std::vector<char>();
        ret[i] = static_cast<char>(hi * 16 + lo);
    }
    return ret;
}

std::string hexToBinaryString(const char *ptr, size_t length)
{
    if (length % 2 != 0 || (ptr == nullptr && length != 0))
        return std::string();
    std::string ret(length / 2, '\0');
    for (size_t i = 0; i < ret.length(); ++i)
    {
        const size_t p = i * 2;
        const int hi =
            hexDigitValue(static_cast<unsigned char>(ptr[p]));
        const int lo =
            hexDigitValue(static_cast<unsigned char>(ptr[p + 1]));
        if (hi < 0 || lo < 0)
            return std::string();
        ret[i] = static_cast<char>(hi * 16 + lo);
    }
    return ret;
}

DROGON_EXPORT void binaryStringToHex(const char *ptr,
                                     size_t length,
                                     char *out,
                                     bool lowerCase)
{
    for (size_t i = 0; i < length; ++i)
    {
        int value = (ptr[i] & 0xf0) >> 4;
        if (value < 10)
        {
            out[i * 2] = char(value + 48);
        }
        else
        {
            if (!lowerCase)
            {
                out[i * 2] = char(value + 55);
            }
            else
            {
                out[i * 2] = char(value + 87);
            }
        }

        value = (ptr[i] & 0x0f);
        if (value < 10)
        {
            out[i * 2 + 1] = char(value + 48);
        }
        else
        {
            if (!lowerCase)
            {
                out[i * 2 + 1] = char(value + 55);
            }
            else
            {
                out[i * 2 + 1] = char(value + 87);
            }
        }
    }
}

std::string binaryStringToHex(const unsigned char *ptr,
                              size_t length,
                              bool lowercase)
{
    if (length > (std::numeric_limits<size_t>::max)() / 2)
        throw std::length_error("binaryStringToHex: length overflow");
    if (ptr == nullptr && length != 0)
        throw std::invalid_argument("binaryStringToHex: null data");
    std::string idString(length * 2, '\0');
    if (length != 0)
        binaryStringToHex((const char *)ptr,
                          length,
                          idString.data(),
                          lowercase);
    return idString;
}

std::set<std::string> splitStringToSet(const std::string &str,
                                       const std::string &separator)
{
    std::set<std::string> ret;
    // An empty separator matches at every position and would spin
    // forever below (pos never advances). Treat the whole input as
    // the single token, mirroring splitStringView's empty-separator
    // handling.
    if (separator.empty())
    {
        if (!str.empty())
            ret.insert(str);
        return ret;
    }
    std::string::size_type pos1, pos2;
    pos2 = 0;
    pos1 = str.find(separator);
    while (pos1 != std::string::npos)
    {
        if (pos1 != 0)
        {
            std::string item = str.substr(pos2, pos1 - pos2);
            ret.insert(item);
        }
        pos2 = pos1 + separator.length();
        while (pos2 < str.length() &&
               str.substr(pos2, separator.length()) == separator)
            pos2 += separator.length();
        pos1 = str.find(separator, pos2);
    }
    if (pos2 < str.length())
        ret.insert(str.substr(pos2));
    return ret;
}

inline std::string createUuidString(const char *str,
                                    // len is consumed by the assert below
                                    // (a contract check); with NDEBUG the
                                    // assert compiles out, so the parameter
                                    // must be marked maybe_unused.
                                    [[maybe_unused]] size_t len,
                                    bool lowercase)
{
    assert(len == 16);
    std::string uuid(36, '\0');
    binaryStringToHex(str, 4, &uuid[0], lowercase);
    uuid[8] = '-';
    binaryStringToHex(str + 4, 2, &uuid[9], lowercase);
    uuid[13] = '-';
    binaryStringToHex(str + 6, 2, &uuid[14], lowercase);
    uuid[18] = '-';
    binaryStringToHex(str + 8, 2, &uuid[19], lowercase);
    uuid[23] = '-';
    binaryStringToHex(str + 10, 6, &uuid[24], lowercase);
    return uuid;
}

std::string getUuid(bool lowercase)
{
#if USE_BOOST_UUID
    static thread_local boost::uuids::random_generator generator;
    boost::uuids::uuid uuid = generator();
    char bytes[16];
    std::copy(uuid.begin(), uuid.end(), bytes);
    return createUuidString(bytes, 16, lowercase);
#elif USE_OSSP_UUID
    uuid_t *uuid;
    uuid_create(&uuid);
    uuid_make(uuid, UUID_MAKE_V4);
    char *str{nullptr};
    size_t len{0};
    uuid_export(uuid, UUID_FMT_BIN, &str, &len);
    uuid_destroy(uuid);
    auto ret = createUuidString(str, len, lowercase);
    free(str);
    return ret;
#elif defined __FreeBSD__ || defined __OpenBSD__
    uuid_t *uuid = new uuid_t;
    char *binstr = (char *)malloc(16);
#if defined __FreeBSD__
    uuidgen(uuid, 1);
#else
    uint32_t status;
    uuid_create(uuid, &status);
#endif
#if _BYTE_ORDER == _LITTLE_ENDIAN
    uuid_enc_le(binstr, uuid);
#else
    uuid_enc_be(binstr, uuid);
#endif
    delete uuid;
    auto ret = createUuidString(binstr, 16, lowercase);
    free(binstr);
    return ret;
#elif defined _WIN32
    uuid_t uu;
    UuidCreate(&uu);
    char tempStr[100];
    auto len = snprintf(tempStr,
                        sizeof(tempStr),
                        "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                        uu.Data1,
                        uu.Data2,
                        uu.Data3,
                        uu.Data4[0],
                        uu.Data4[1],
                        uu.Data4[2],
                        uu.Data4[3],
                        uu.Data4[4],
                        uu.Data4[5],
                        uu.Data4[6],
                        uu.Data4[7]);
    return std::string{tempStr, static_cast<size_t>(len)};
#else
    uuid_t uu;
    uuid_generate(uu);
    auto uuid = createUuidString((const char *)uu, 16, lowercase);
    return uuid;
#endif
}

void base64Encode(const unsigned char *bytesToEncode,
                  size_t inLen,
                  unsigned char *outputBuffer,
                  bool urlSafe,
                  bool padded)
{
    int i = 0;
    unsigned char charArray3[3];
    unsigned char charArray4[4];

    const std::string_view charSet = urlSafe ? urlBase64Chars : base64Chars;

    size_t a = 0;
    while (inLen--)
    {
        charArray3[i++] = *(bytesToEncode++);
        if (i == 3)
        {
            charArray4[0] = (charArray3[0] & 0xfc) >> 2;
            charArray4[1] =
                ((charArray3[0] & 0x03) << 4) + ((charArray3[1] & 0xf0) >> 4);
            charArray4[2] =
                ((charArray3[1] & 0x0f) << 2) + ((charArray3[2] & 0xc0) >> 6);
            charArray4[3] = charArray3[2] & 0x3f;

            for (i = 0; (i < 4); ++i, ++a)
                outputBuffer[a] = charSet[charArray4[i]];
            i = 0;
        }
    }

    if (i)
    {
        for (int j = i; j < 3; ++j)
            charArray3[j] = '\0';

        charArray4[0] = (charArray3[0] & 0xfc) >> 2;
        charArray4[1] =
            ((charArray3[0] & 0x03) << 4) + ((charArray3[1] & 0xf0) >> 4);
        charArray4[2] =
            ((charArray3[1] & 0x0f) << 2) + ((charArray3[2] & 0xc0) >> 6);
        charArray4[3] = charArray3[2] & 0x3f;

        for (int j = 0; (j <= i); ++j, ++a)
            outputBuffer[a] = charSet[charArray4[j]];

        if (padded)
            while ((++i < 4))
            {
                outputBuffer[a] = '=';
                ++a;
            }
    }
}

std::vector<char> base64DecodeToVector(std::string_view encodedString)
{
    auto inLen = encodedString.size();
    int i = 0;
    int in_{0};
    char charArray4[4], charArray3[3];
    std::vector<char> ret;
    ret.reserve(base64DecodedLength(inLen));

    while (inLen-- && (encodedString[in_] != '='))
    {
        if (!isBase64(encodedString[in_]))
        {
            ++in_;
            continue;
        }

        charArray4[i++] = encodedString[in_];
        ++in_;
        if (i == 4)
        {
            for (i = 0; i < 4; ++i)
            {
                charArray4[i] = base64CharMap.getIndex(charArray4[i]);
            }

            charArray3[0] =
                (charArray4[0] << 2) + ((charArray4[1] & 0x30) >> 4);
            charArray3[1] =
                ((charArray4[1] & 0xf) << 4) + ((charArray4[2] & 0x3c) >> 2);
            charArray3[2] = ((charArray4[2] & 0x3) << 6) + charArray4[3];

            for (i = 0; (i < 3); ++i)
                ret.push_back(charArray3[i]);
            i = 0;
        }
    }

    if (i)
    {
        for (int j = i; j < 4; ++j)
            charArray4[j] = 0;

        for (int j = 0; j < 4; ++j)
        {
            charArray4[j] = base64CharMap.getIndex(charArray4[j]);
        }

        charArray3[0] = (charArray4[0] << 2) + ((charArray4[1] & 0x30) >> 4);
        charArray3[1] =
            ((charArray4[1] & 0xf) << 4) + ((charArray4[2] & 0x3c) >> 2);
        charArray3[2] = ((charArray4[2] & 0x3) << 6) + charArray4[3];

        --i;
        for (int j = 0; (j < i); ++j)
            ret.push_back(charArray3[j]);
    }

    return ret;
}

size_t base64Decode(const char *encodedString,
                    size_t inLen,
                    unsigned char *outputBuffer)
{
    int i = 0;
    int in_{0};
    unsigned char charArray4[4], charArray3[3];

    size_t a = 0;
    while (inLen-- && (encodedString[in_] != '='))
    {
        if (!isBase64(encodedString[in_]))
        {
            ++in_;
            continue;
        }

        charArray4[i++] = encodedString[in_];
        ++in_;
        if (i == 4)
        {
            for (i = 0; i < 4; ++i)
            {
                charArray4[i] = base64CharMap.getIndex(charArray4[i]);
            }
            charArray3[0] =
                (charArray4[0] << 2) + ((charArray4[1] & 0x30) >> 4);
            charArray3[1] =
                ((charArray4[1] & 0xf) << 4) + ((charArray4[2] & 0x3c) >> 2);
            charArray3[2] = ((charArray4[2] & 0x3) << 6) + charArray4[3];

            for (i = 0; (i < 3); ++i, ++a)
                outputBuffer[a] = charArray3[i];
            i = 0;
        }
    }

    if (i)
    {
        for (int j = i; j < 4; ++j)
            charArray4[j] = 0;

        for (int j = 0; j < 4; ++j)
        {
            charArray4[j] = base64CharMap.getIndex(charArray4[j]);
        }

        charArray3[0] = (charArray4[0] << 2) + ((charArray4[1] & 0x30) >> 4);
        charArray3[1] =
            ((charArray4[1] & 0xf) << 4) + ((charArray4[2] & 0x3c) >> 2);
        charArray3[2] = ((charArray4[2] & 0x3) << 6) + charArray4[3];

        --i;
        for (int j = 0; (j < i); ++j, ++a)
            outputBuffer[a] = charArray3[j];
    }

    return a;
}

static std::string charToHex(char c)
{
    std::string result;
    char first, second;

    first = (c & 0xF0) / 16;
    first += first > 9 ? 'A' - 10 : '0';
    second = c & 0x0F;
    second += second > 9 ? 'A' - 10 : '0';

    result.append(1, first);
    result.append(1, second);

    return result;
}

std::string urlEncodeComponent(const std::string &src)
{
    std::string result;
    std::string::const_iterator iter;

    for (iter = src.begin(); iter != src.end(); ++iter)
    {
        switch (*iter)
        {
            case ' ':
                result.append(1, '+');
                break;
            case 'A':
            case 'B':
            case 'C':
            case 'D':
            case 'E':
            case 'F':
            case 'G':
            case 'H':
            case 'I':
            case 'J':
            case 'K':
            case 'L':
            case 'M':
            case 'N':
            case 'O':
            case 'P':
            case 'Q':
            case 'R':
            case 'S':
            case 'T':
            case 'U':
            case 'V':
            case 'W':
            case 'X':
            case 'Y':
            case 'Z':
            case 'a':
            case 'b':
            case 'c':
            case 'd':
            case 'e':
            case 'f':
            case 'g':
            case 'h':
            case 'i':
            case 'j':
            case 'k':
            case 'l':
            case 'm':
            case 'n':
            case 'o':
            case 'p':
            case 'q':
            case 'r':
            case 's':
            case 't':
            case 'u':
            case 'v':
            case 'w':
            case 'x':
            case 'y':
            case 'z':
            case '0':
            case '1':
            case '2':
            case '3':
            case '4':
            case '5':
            case '6':
            case '7':
            case '8':
            case '9':
            case '-':
            case '_':
            case '.':
            case '!':
            case '~':
            case '*':
            case '(':
            case ')':
                result.append(1, *iter);
                break;
            default:
                result.append(1, '%');
                result.append(charToHex(*iter));
                break;
        }
    }

    return result;
}

static std::string urlEncodeImpl(const std::string &src,
                                 std::string_view encodedSpace)
{
    std::string result;
    std::string::const_iterator iter;

    for (iter = src.begin(); iter != src.end(); ++iter)
    {
        switch (*iter)
        {
            case ' ':
                result.append(encodedSpace);
                break;
            case 'A':
            case 'B':
            case 'C':
            case 'D':
            case 'E':
            case 'F':
            case 'G':
            case 'H':
            case 'I':
            case 'J':
            case 'K':
            case 'L':
            case 'M':
            case 'N':
            case 'O':
            case 'P':
            case 'Q':
            case 'R':
            case 'S':
            case 'T':
            case 'U':
            case 'V':
            case 'W':
            case 'X':
            case 'Y':
            case 'Z':
            case 'a':
            case 'b':
            case 'c':
            case 'd':
            case 'e':
            case 'f':
            case 'g':
            case 'h':
            case 'i':
            case 'j':
            case 'k':
            case 'l':
            case 'm':
            case 'n':
            case 'o':
            case 'p':
            case 'q':
            case 'r':
            case 's':
            case 't':
            case 'u':
            case 'v':
            case 'w':
            case 'x':
            case 'y':
            case 'z':
            case '0':
            case '1':
            case '2':
            case '3':
            case '4':
            case '5':
            case '6':
            case '7':
            case '8':
            case '9':
            case '-':
            case '_':
            case '.':
            case '!':
            case '~':
            case '*':
            case '\'':
            case '(':
            case ')':
            case '&':
            case '=':
            case '/':
            case '\\':
            case '?':
                result.append(1, *iter);
                break;
            default:
                result.append(1, '%');
                result.append(charToHex(*iter));
                break;
        }
    }

    return result;
}

std::string urlEncode(const std::string &src)
{
    return urlEncodeImpl(src, "+");
}

std::string urlEncodePath(const std::string &src)
{
    return urlEncodeImpl(src, "%20");
}

bool needUrlDecoding(const char *begin, const char *end)
{
    return std::find_if(begin, end, [](const char c) {
               return c == '+' || c == '%';
           }) != end;
}

static std::string urlDecodeImpl(const char *begin,
                                 const char *end,
                                 bool plusAsSpace)
{
    std::string result;
    size_t len = end - begin;
    result.reserve(len * 2);
    int hex = 0;
    for (size_t i = 0; i < len; ++i)
    {
        switch (begin[i])
        {
            case '+':
                result += plusAsSpace ? ' ' : '+';
                break;
            case '%':
                if ((i + 2) < len &&
                    isxdigit(static_cast<unsigned char>(begin[i + 1])) &&
                    isxdigit(static_cast<unsigned char>(begin[i + 2])))
                {
                    unsigned int x1 = begin[i + 1];
                    if (x1 >= '0' && x1 <= '9')
                    {
                        x1 -= '0';
                    }
                    else if (x1 >= 'a' && x1 <= 'f')
                    {
                        x1 = x1 - 'a' + 10;
                    }
                    else if (x1 >= 'A' && x1 <= 'F')
                    {
                        x1 = x1 - 'A' + 10;
                    }
                    unsigned int x2 = begin[i + 2];
                    if (x2 >= '0' && x2 <= '9')
                    {
                        x2 -= '0';
                    }
                    else if (x2 >= 'a' && x2 <= 'f')
                    {
                        x2 = x2 - 'a' + 10;
                    }
                    else if (x2 >= 'A' && x2 <= 'F')
                    {
                        x2 = x2 - 'A' + 10;
                    }
                    hex = x1 * 16 + x2;

                    result += char(hex);
                    i += 2;
                }
                else
                {
                    result += '%';
                }
                break;
            default:
                result += begin[i];
                break;
        }
    }
    return result;
}

std::string urlDecode(const char *begin, const char *end)
{
    return urlDecodeImpl(begin, end, true);
}

std::string urlDecodePath(const char *begin, const char *end)
{
    return urlDecodeImpl(begin, end, false);
}
std::string gzipCompress(const char *data, const size_t ndata)
{
    z_stream strm = {nullptr,
                     0,
                     0,
                     nullptr,
                     0,
                     0,
                     nullptr,
                     nullptr,
                     nullptr,
                     nullptr,
                     nullptr,
                     0,
                     0,
                     0};
    if (data && ndata > 0)
    {
        if (deflateInit2(&strm,
                         Z_DEFAULT_COMPRESSION,
                         Z_DEFLATED,
                         MAX_WBITS + 16,
                         8,
                         Z_DEFAULT_STRATEGY) != Z_OK)
        {
            LOG_ERROR << "deflateInit2 error!";
            return std::string{};
        }
        std::string outstr;
        outstr.resize(compressBound(static_cast<uLong>(ndata)));
        strm.next_in = (Bytef *)data;
        strm.avail_in = static_cast<uInt>(ndata);
        int ret;
        do
        {
            if (strm.total_out >= outstr.size())
            {
                outstr.resize(strm.total_out * 2);
            }
            assert(outstr.size() >= strm.total_out);
            strm.avail_out = static_cast<uInt>(outstr.size() - strm.total_out);
            strm.next_out = (Bytef *)outstr.data() + strm.total_out;
            ret = deflate(&strm, Z_FINISH);
            if (ret == Z_STREAM_ERROR)
            {
                (void)deflateEnd(&strm);
                return std::string{};
            }
        } while (strm.avail_out == 0);
        assert(strm.avail_in == 0);
        assert(ret == Z_STREAM_END);
        outstr.resize(strm.total_out);
        (void)deflateEnd(&strm);
        return outstr;
    }
    return std::string{};
}

std::string gzipDecompress(const char *data, const size_t ndata)
{
    if (ndata == 0)
        return std::string(data, ndata);

    auto full_length = ndata;

    auto decompressed = std::string(full_length * 2, 0);
    bool done = false;

    z_stream strm = {nullptr,
                     0,
                     0,
                     nullptr,
                     0,
                     0,
                     nullptr,
                     nullptr,
                     nullptr,
                     nullptr,
                     nullptr,
                     0,
                     0,
                     0};
    strm.next_in = (Bytef *)data;
    strm.avail_in = static_cast<uInt>(ndata);
    strm.total_out = 0;
    strm.zalloc = Z_NULL;
    strm.zfree = Z_NULL;
    if (inflateInit2(&strm, (15 + 32)) != Z_OK)
    {
        LOG_ERROR << "inflateInit2 error!";
        return std::string{};
    }
    while (!done)
    {
        if (strm.total_out >= decompressed.length())
        {
            decompressed.resize(decompressed.length() * 2);
        }
        strm.next_out = (Bytef *)decompressed.data() + strm.total_out;
        strm.avail_out =
            static_cast<uInt>(decompressed.length() - strm.total_out);
        int status = inflate(&strm, Z_SYNC_FLUSH);
        if (status == Z_STREAM_END)
        {
            done = true;
        }
        else if (status != Z_OK)
        {
            break;
        }
    }
    if (inflateEnd(&strm) != Z_OK)
        return std::string{};
    if (done)
    {
        decompressed.resize(strm.total_out);
        return decompressed;
    }
    else
    {
        return std::string{};
    }
}
std::string gzipCompressStreaming(const char *data, const size_t ndata)
{
    if (data == nullptr || ndata == 0)
        return std::string{};
    thread_local std::string scratch;
    if (scratch.size() < 16 * 1024)
        scratch.resize(16 * 1024);
    z_stream strm{};
    if (deflateInit2(&strm,
                     Z_DEFAULT_COMPRESSION,
                     Z_DEFLATED,
                     MAX_WBITS + 16,
                     8,
                     Z_DEFAULT_STRATEGY) != Z_OK)
    {
        LOG_ERROR << "deflateInit2 error!";
        return std::string{};
    }
    std::string outstr;
    if (ndata > 64 * 1024)
        outstr.reserve(64 * 1024);
    size_t inOff = 0;
    bool streamEnd = false;
    while (!streamEnd)
    {
        const size_t remaining = ndata - inOff;
        const size_t chunk = remaining > (size_t{1} << 30)
                                 ? (size_t{1} << 30)
                                 : remaining;
        const bool last = (inOff + chunk == ndata);
        strm.next_in = reinterpret_cast<Bytef *>(
            const_cast<char *>(data + inOff));
        strm.avail_in = static_cast<uInt>(chunk);
        inOff += chunk;
        int ret = Z_OK;
        do
        {
            strm.next_out = reinterpret_cast<Bytef *>(scratch.data());
            strm.avail_out = static_cast<uInt>(scratch.size());
            ret = deflate(&strm, last ? Z_FINISH : Z_NO_FLUSH);
            if (ret == Z_STREAM_ERROR || ret == Z_BUF_ERROR)
            {
                (void)deflateEnd(&strm);
                return std::string{};
            }
            const size_t produced = scratch.size() - strm.avail_out;
            outstr.append(scratch.data(), produced);
            if (last && ret == Z_STREAM_END)
                streamEnd = true;
        } while (strm.avail_out == 0 ||
                 (last && ret != Z_STREAM_END) ||
                 (!last && strm.avail_in > 0));
    }
    if (deflateEnd(&strm) != Z_OK)
        return std::string{};
    return outstr;
}

std::string gzipDecompressStreaming(const char *data,
                                    const size_t ndata,
                                    const size_t maxOutputSize)
{
    if (data == nullptr || ndata == 0)
        return std::string{};
    thread_local std::string scratch;
    if (scratch.size() < 16 * 1024)
        scratch.resize(16 * 1024);
    z_stream strm{};
    if (inflateInit2(&strm, (15 + 32)) != Z_OK)
    {
        LOG_ERROR << "inflateInit2 error!";
        return std::string{};
    }
    std::string outstr;
    size_t inOff = 0;
    bool streamEnd = false;
    bool failed = false;
    while (!streamEnd && !failed)
    {
        const size_t remaining = ndata - inOff;
        const size_t chunk = remaining > (size_t{1} << 30)
                                 ? (size_t{1} << 30)
                                 : remaining;
        strm.next_in = reinterpret_cast<Bytef *>(
            const_cast<char *>(data + inOff));
        strm.avail_in = static_cast<uInt>(chunk);
        inOff += chunk;
        int ret = Z_OK;
        do
        {
            strm.next_out = reinterpret_cast<Bytef *>(scratch.data());
            strm.avail_out = static_cast<uInt>(scratch.size());
            ret = inflate(&strm, Z_NO_FLUSH);
            const size_t produced = scratch.size() - strm.avail_out;
            if (maxOutputSize != 0 &&
                (outstr.size() > maxOutputSize ||
                 produced > maxOutputSize - outstr.size()))
            {
                failed = true;
                break;
            }
            outstr.append(scratch.data(), produced);
            if (ret == Z_STREAM_END)
            {
                streamEnd = true;
                break;
            }
            if (ret != Z_OK)
            {
                failed = true;
                break;
            }
        } while (strm.avail_out == 0 || strm.avail_in > 0);
    }
    if (inflateEnd(&strm) != Z_OK)
        failed = true;
    if (failed || !streamEnd)
        return std::string{};
    return outstr;
}

bool gzipDecompressLimited(const char *data,
                           const size_t ndata,
                           const size_t maxOutputSize,
                           std::string &out)
{
    out.clear();
    if (data == nullptr)
        return false;
    if (ndata == 0)
        return true;
    z_stream strm{};
    if (inflateInit2(&strm, (15 + 32)) != Z_OK)
        return false;
    std::string decoded;
    char buffer[16384];
    size_t inOff = 0;
    bool streamEnd = false;
    bool ok = true;
    while (!streamEnd && ok)
    {
        const size_t remaining = ndata - inOff;
        const size_t chunk =
            remaining > (size_t{1} << 30) ? (size_t{1} << 30) : remaining;
        strm.next_in =
            reinterpret_cast<Bytef *>(const_cast<char *>(data + inOff));
        strm.avail_in = static_cast<uInt>(chunk);
        inOff += chunk;
        int ret = Z_OK;
        do
        {
            strm.next_out = reinterpret_cast<Bytef *>(buffer);
            strm.avail_out = static_cast<uInt>(sizeof(buffer));
            ret = inflate(&strm, Z_NO_FLUSH);
            const size_t produced = sizeof(buffer) - strm.avail_out;
            if (produced > 0)
            {
                if (produced > maxOutputSize - decoded.size())
                {
                    ok = false;
                    break;
                }
                decoded.append(buffer, produced);
            }
            if (ret == Z_STREAM_END)
            {
                streamEnd = true;
                break;
            }
            if (ret != Z_OK)
            {
                ok = false;
                break;
            }
        } while (strm.avail_out == 0 || strm.avail_in > 0);
    }
    if (inflateEnd(&strm) != Z_OK)
        ok = false;
    if (!ok || !streamEnd)
    {
        out.clear();
        return false;
    }
    out = std::move(decoded);
    return true;
}

static int formatHttpDate(char *buf, size_t len, const ultrantor::Date &date)
{
    static const char *const weekdays[] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const months[] = {"Jan",
                                         "Feb",
                                         "Mar",
                                         "Apr",
                                         "May",
                                         "Jun",
                                         "Jul",
                                         "Aug",
                                         "Sep",
                                         "Oct",
                                         "Nov",
                                         "Dec"};
    struct tm tm = date.tmStruct();
    return snprintf(buf,
                    len,
                    "%s, %02d %s %04d %02d:%02d:%02d GMT",
                    weekdays[tm.tm_wday],
                    tm.tm_mday,
                    months[tm.tm_mon],
                    tm.tm_year + 1900,
                    tm.tm_hour,
                    tm.tm_min,
                    tm.tm_sec);
}

char *getHttpFullDate(const ultrantor::Date &date)
{
    static thread_local int64_t lastSecond = 0;
    static thread_local char lastTimeString[128] = {0};
    auto nowSecond =
        date.microSecondsSinceEpoch() / ultrantor::Date::MICRO_SECONDS_PER_SEC;
    if (nowSecond == lastSecond)
    {
        return lastTimeString;
    }
    lastSecond = nowSecond;
    formatHttpDate(lastTimeString, sizeof(lastTimeString), date);
    return lastTimeString;
}

void dateToCustomFormattedString(const std::string &fmtStr,
                                 std::string &str,
                                 const ultrantor::Date &date)
{
    struct tm tm_LValue = date.tmStruct();
    std::stringstream Out;
    Out.imbue(std::locale{"C"});
    Out << std::put_time(&tm_LValue, fmtStr.c_str());
    str = Out.str();
}

const std::string &getHttpFullDateStr(const ultrantor::Date &date)
{
    static thread_local int64_t lastSecond = 0;
    static thread_local std::string lastTimeString;
    auto nowSecond =
        date.microSecondsSinceEpoch() / ultrantor::Date::MICRO_SECONDS_PER_SEC;
    if (nowSecond == lastSecond)
    {
        return lastTimeString;
    }
    lastSecond = nowSecond;
    lastTimeString.resize(128);
    int n = formatHttpDate(lastTimeString.data(), lastTimeString.size(), date);
    n = std::clamp(n, 0, static_cast<int>(lastTimeString.size() - 1));
    lastTimeString.resize(static_cast<size_t>(n));
    return lastTimeString;
}

ultrantor::Date getHttpDate(const std::string &httpFullDateString)
{
    static const std::array<const char *, 4> formats = {
        "%a, %d %b %Y %H:%M:%S",
        "%a, %d-%b-%y %H:%M:%S",
        "%a %b %d %H:%M:%S %Y",
        "%a, %d-%b-%Y %H:%M:%S",
    };
    struct tm tmptm;
    for (const char *format : formats)
    {
        if (strptime(httpFullDateString.c_str(), format, &tmptm) != NULL)
        {
            auto epoch = timegm(&tmptm);
            return ultrantor::Date(epoch * ultrantor::Date::MICRO_SECONDS_PER_SEC);
        }
    }
    LOG_WARN << "invalid datetime format: '" << httpFullDateString << "'";
    return ultrantor::Date((std::numeric_limits<int64_t>::max)());
}

std::string formattedString(const char *format, ...)
{
    if (format == nullptr)
    {
        return {};
    }
    std::string strBuffer(128, 0);
    va_list ap, backup_ap;
    va_start(ap, format);
    va_copy(backup_ap, ap);
    auto result = vsnprintf((char *)strBuffer.data(),
                            strBuffer.size(),
                            format,
                            backup_ap);
    va_end(backup_ap);
    if ((result >= 0) && ((std::string::size_type)result < strBuffer.size()))
    {
        strBuffer.resize(result);
    }
    else
    {
        while (true)
        {
            if (result < 0)
            {
                strBuffer.resize(strBuffer.size() * 2);
            }
            else
            {
                strBuffer.resize(result + 1);
            }

            va_copy(backup_ap, ap);
            auto result = vsnprintf((char *)strBuffer.data(),
                                    strBuffer.size(),
                                    format,
                                    backup_ap);
            va_end(backup_ap);

            if ((result >= 0) &&
                ((std::string::size_type)result < strBuffer.size()))
            {
                strBuffer.resize(result);
                break;
            }
        }
    }
    va_end(ap);
    return strBuffer;
}

int createPath(const std::string &path)
{
    if (path.empty())
        return 0;
    auto osPath{toNativePath(path)};
    if (osPath.back() != std::filesystem::path::preferred_separator)
        osPath.push_back(std::filesystem::path::preferred_separator);
    std::filesystem::path fsPath(osPath);
    std::error_code err;
    std::filesystem::create_directories(fsPath, err);
    if (err)
    {
        LOG_ERROR << "Error " << err.value() << " creating path " << osPath
                  << ": " << err.message();
        return -1;
    }
    return 0;
}
#ifdef USE_BROTLI
std::string brotliCompress(const char *data, const size_t ndata)
{
    std::string ret;
    if (ndata == 0)
        return ret;
    ret.resize(BrotliEncoderMaxCompressedSize(ndata));
    size_t encodedSize{ret.size()};
    auto r = BrotliEncoderCompress(5,
                                   BROTLI_DEFAULT_WINDOW,
                                   BROTLI_DEFAULT_MODE,
                                   ndata,
                                   (const uint8_t *)(data),
                                   &encodedSize,
                                   (uint8_t *)(ret.data()));
    if (r == BROTLI_FALSE)
        ret.resize(0);
    else
        ret.resize(encodedSize);
    return ret;
}

std::string brotliDecompress(const char *data, const size_t ndata)
{
    if (ndata == 0)
        return std::string(data, ndata);

    size_t availableIn = ndata;
    auto nextIn = (const uint8_t *)(data);
    auto decompressed = std::string(availableIn * 3, 0);
    size_t availableOut = decompressed.size();
    auto nextOut = (uint8_t *)(decompressed.data());
    size_t totalOut{0};
    bool done = false;
    auto s = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
    while (!done)
    {
        auto result = BrotliDecoderDecompressStream(
            s, &availableIn, &nextIn, &availableOut, &nextOut, &totalOut);
        if (result == BROTLI_DECODER_RESULT_SUCCESS)
        {
            decompressed.resize(totalOut);
            done = true;
        }
        else if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT)
        {
            assert(totalOut == decompressed.size());
            decompressed.resize(totalOut * 2);
            nextOut = (uint8_t *)(decompressed.data() + totalOut);
            availableOut = totalOut;
        }
        else
        {
            decompressed.resize(0);
            done = true;
        }
    }
    BrotliDecoderDestroyInstance(s);
    return decompressed;
}

bool brotliDecompressLimited(const char *data,
                             const size_t ndata,
                             const size_t maxOutputSize,
                             std::string &out)
{
    out.clear();
    if (data == nullptr)
        return false;
    if (ndata == 0)
        return true;
    auto state = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
    if (state == nullptr)
        return false;
    size_t availableIn = ndata;
    const uint8_t *nextIn = reinterpret_cast<const uint8_t *>(data);
    std::string decoded;
    uint8_t buffer[16384];
    bool ok = false;
    while (true)
    {
        uint8_t *nextOut = buffer;
        size_t availableOut = sizeof(buffer);
        const auto result = BrotliDecoderDecompressStream(state,
                                                          &availableIn,
                                                          &nextIn,
                                                          &availableOut,
                                                          &nextOut,
                                                          nullptr);
        const size_t produced = sizeof(buffer) - availableOut;
        if (produced > 0)
        {
            if (produced > maxOutputSize - decoded.size())
            {
                ok = false;
                break;
            }
            decoded.append(reinterpret_cast<const char *>(buffer), produced);
        }
        if (result == BROTLI_DECODER_RESULT_SUCCESS)
        {
            ok = true;
            break;
        }
        if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT)
        {
            if (availableIn == 0)
            {
                ok = false;
                break;
            }
            continue;
        }
        if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT)
        {
            continue;
        }
        ok = false;
        break;
    }
    BrotliDecoderDestroyInstance(state);
    if (!ok)
    {
        out.clear();
        return false;
    }
    out = std::move(decoded);
    return true;
}
#else
std::string brotliCompress(const char * , const size_t )
{
    LOG_ERROR << "If you do not have the brotli package installed, you cannot "
                 "use brotliCompress()";
    return std::string{};
}

std::string brotliDecompress(const char * , const size_t )
{
    LOG_ERROR << "If you do not have the brotli package installed, you cannot "
                 "use brotliDecompress()";
    return std::string{};
}

bool brotliDecompressLimited(const char *,
                             const size_t,
                             const size_t,
                             std::string &out)
{
    out.clear();
    return false;
}
#endif

#ifdef USE_ZSTD
std::string zstdCompress(const char *data, const size_t ndata)
{
    std::string ret;
    if (ndata == 0)
        return ret;
    ret.resize(ZSTD_compressBound(ndata));
    auto r = ZSTD_compress(ret.data(), ret.size(), data, ndata, 3);
    if (ZSTD_isError(r))
        ret.resize(0);
    else
        ret.resize(r);
    return ret;
}

std::string zstdDecompress(const char *data, const size_t ndata)
{
    if (ndata == 0)
        return std::string(data, ndata);

    auto stream = ZSTD_createDStream();
    if (!stream)
        return std::string();
    ZSTD_DCtx_setParameter(stream, ZSTD_d_windowLogMax, 23);

    std::string decompressed;
    std::string buffer(ZSTD_DStreamOutSize(), 0);
    ZSTD_inBuffer input = {data, ndata, 0};
    while (true)
    {
        ZSTD_outBuffer output = {buffer.data(), buffer.size(), 0};
        const size_t result = ZSTD_decompressStream(stream, &output, &input);
        if (ZSTD_isError(result))
        {
            decompressed.resize(0);
            break;
        }
        decompressed.append(buffer.data(), output.pos);
        if (input.pos < input.size)
        {
            continue;
        }
        if (result == 0)
        {
            break;
        }
        if (output.pos < output.size)
        {
            decompressed.resize(0);
            break;
        }
    }
    ZSTD_freeDStream(stream);
    return decompressed;
}

bool zstdDecompressLimited(const char *data,
                           const size_t ndata,
                           const size_t maxOutputSize,
                           std::string &out)
{
    out.clear();
    if (data == nullptr)
        return false;
    if (ndata == 0)
        return true;
    auto stream = ZSTD_createDStream();
    if (!stream)
        return false;
    ZSTD_DCtx_setParameter(stream, ZSTD_d_windowLogMax, 23);
    std::string decoded;
    std::string buffer(ZSTD_DStreamOutSize(), 0);
    ZSTD_inBuffer input = {data, ndata, 0};
    bool ok = true;
    bool done = false;
    while (!done)
    {
        ZSTD_outBuffer output = {buffer.data(), buffer.size(), 0};
        const size_t result = ZSTD_decompressStream(stream, &output, &input);
        if (ZSTD_isError(result))
        {
            ok = false;
            break;
        }
        if (output.pos > 0)
        {
            if (output.pos > maxOutputSize - decoded.size())
            {
                ok = false;
                break;
            }
            decoded.append(buffer.data(), output.pos);
        }
        if (result == 0)
        {
            done = true;
            break;
        }
        if (input.pos >= input.size && output.pos == 0)
        {
            ok = false;
            break;
        }
    }
    ZSTD_freeDStream(stream);
    if (!ok || !done)
    {
        out.clear();
        return false;
    }
    out = std::move(decoded);
    return true;
}
#else
std::string zstdCompress(const char * , const size_t )
{
    LOG_ERROR << "If you do not have the zstd package installed, you cannot "
                 "use zstdCompress()";
    return std::string{};
}

std::string zstdDecompress(const char * , const size_t )
{
    LOG_ERROR << "If you do not have the zstd package installed, you cannot "
                 "use zstdDecompress()";
    return std::string{};
}

bool zstdDecompressLimited(const char *,
                           const size_t,
                           const size_t,
                           std::string &out)
{
    out.clear();
    return false;
}
#endif

std::string getMd5(const char *data, const size_t dataLen)
{
    return ultrantor::utils::toHexString(ultrantor::utils::md5(data, dataLen));
}

std::string getSha1(const char *data, const size_t dataLen)
{
    return ultrantor::utils::toHexString(ultrantor::utils::sha1(data, dataLen));
}

std::string getSha256(const char *data, const size_t dataLen)
{
    return ultrantor::utils::toHexString(ultrantor::utils::sha256(data, dataLen));
}

std::string getSha3(const char *data, const size_t dataLen)
{
    return ultrantor::utils::toHexString(ultrantor::utils::sha3(data, dataLen));
}

std::string getBlake2b(const char *data, const size_t dataLen)
{
    return ultrantor::utils::toHexString(ultrantor::utils::blake2b(data, dataLen));
}

void replaceAll(std::string &s, const std::string &from, const std::string &to)
{
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos)
    {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

bool supportsTls() noexcept
{
    return ultrantor::utils::tlsBackend() != "None";
}

bool secureRandomBytes(void *ptr, size_t size)
{
    return ultrantor::utils::secureRandomBytes(ptr, size);
}

std::string secureRandomString(size_t size)
{
    if (size == 0)
        return std::string();

    std::string ret(size, 0);
    const std::string_view chars =
        "0123456789"
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz"
        "+-";
    assert(chars.size() == 64);
    thread_local ultrantor::utils::Hash256 hash;
    thread_local size_t i = 0;
    auto randByte = []() {
        if (i == 0)
        {
            bool ok = ultrantor::utils::secureRandomBytes(&hash, sizeof(hash));
            if (!ok)
                throw std::runtime_error(
                    "Failed to generate random bytes for secureRandomString");
        }
        unsigned char *hashBytes = reinterpret_cast<unsigned char *>(&hash);
        auto ret = hashBytes[i];
        i = (i + 1) % sizeof(hash);
        return ret;
    };

    for (size_t i = 0; i < size; ++i)
        ret[i] = chars[randByte() % 64];
    return ret;
}

namespace
{
constexpr size_t kMaxSecureTokenBytes = 1024;

std::string makeSecureRandomBytes(size_t byteCount, const char *context)
{
    std::string bytes(byteCount, '\0');
    if (!ultrantor::utils::secureRandomBytes(bytes.data(), bytes.size()))
    {
        throw std::runtime_error(
            std::string("Failed to generate random bytes for ") + context);
    }
    return bytes;
}
}

std::string getSecureTokenHex(size_t byteCount)
{
    if (byteCount == 0)
        return std::string();
    if (byteCount > kMaxSecureTokenBytes)
    {
        throw std::invalid_argument(
            "getSecureTokenHex: byteCount exceeds maximum of 1024 bytes");
    }
    const auto bytes = makeSecureRandomBytes(byteCount, "getSecureTokenHex");
    return binaryStringToHex(
        reinterpret_cast<const unsigned char *>(bytes.data()),
        bytes.size(),
        true);
}

std::string getSecureTokenBase64Url(size_t byteCount)
{
    if (byteCount == 0)
        return std::string();
    if (byteCount > kMaxSecureTokenBytes)
    {
        throw std::invalid_argument(
            "getSecureTokenBase64Url: byteCount exceeds maximum of 1024 "
            "bytes");
    }
    const auto bytes =
        makeSecureRandomBytes(byteCount, "getSecureTokenBase64Url");
    return base64Encode(
        reinterpret_cast<const unsigned char *>(bytes.data()),
        bytes.size(),
        true,
        false);
}

std::string hmacSha256(std::string_view key, std::string_view data)
{
#if defined(DROGON_UTILITIES_HAVE_OPENSSL_EVP_MAC)
    const char *keyData = key.empty() ? "" : key.data();
    const char *dataData = data.empty() ? "" : data.data();
    std::unique_ptr<EVP_MAC, decltype(&EVP_MAC_free)> mac(
        EVP_MAC_fetch(nullptr, "HMAC", nullptr), &EVP_MAC_free);
    std::unique_ptr<EVP_MAC_CTX, decltype(&EVP_MAC_CTX_free)> ctx(
        mac ? EVP_MAC_CTX_new(mac.get()) : nullptr, &EVP_MAC_CTX_free);
    if (!ctx)
    {
        throw std::runtime_error(
            "hmacSha256: failed to create OpenSSL HMAC context");
    }
    const OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(
            OSSL_MAC_PARAM_DIGEST, const_cast<char *>("SHA256"), 0),
        OSSL_PARAM_construct_end()};
    unsigned char out[EVP_MAX_MD_SIZE];
    size_t outLen = 0;
    if (EVP_MAC_init(ctx.get(),
                     reinterpret_cast<const unsigned char *>(keyData),
                     key.size(),
                     params) != 1 ||
        EVP_MAC_update(ctx.get(),
                       reinterpret_cast<const unsigned char *>(dataData),
                       data.size()) != 1 ||
        EVP_MAC_final(ctx.get(), out, &outLen, sizeof(out)) != 1)
    {
        throw std::runtime_error("hmacSha256: OpenSSL HMAC computation "
                                 "failed");
    }
    return std::string(reinterpret_cast<const char *>(out), outLen);
#else
    throw std::runtime_error(
        "hmacSha256 requires OpenSSL 3 (EVP_MAC) at build time");
#endif
}

std::string hmacSha256Hex(std::string_view key, std::string_view data)
{
    const auto mac = hmacSha256(key, data);
    return binaryStringToHex(
        reinterpret_cast<const unsigned char *>(mac.data()), mac.size(), true);
}

bool constantTimeEqual(std::string_view a, std::string_view b)
{
    const size_t common = (std::min)(a.size(), b.size());
    const char *aData = a.empty() ? "" : a.data();
    const char *bData = b.empty() ? "" : b.data();
    int diff = 0;
#if defined(DROGON_UTILITIES_HAVE_OPENSSL_EVP_MAC)
    if (common > 0)
        diff = CRYPTO_memcmp(aData, bData, common);
#else
    for (size_t i = 0; i < common; ++i)
    {
        const volatile unsigned char x =
            static_cast<unsigned char>(aData[i]);
        const volatile unsigned char y =
            static_cast<unsigned char>(bData[i]);
        diff |= static_cast<int>(x ^ y);
    }
#endif
    const size_t sizeDiff = a.size() ^ b.size();
    for (size_t i = 0; i < sizeof(size_t); ++i)
    {
        diff |= static_cast<int>((sizeDiff >> (i * 8)) & 0xffu);
    }
    return diff == 0;
}

namespace internal
{
const size_t fixedRandomNumber = []() {
    size_t res = 0;
    if (!utils::secureRandomBytes(&res, sizeof(res)))
    {
        LOG_ERROR << "Failed to generate random bytes for "
                     "fixedRandomNumber";
        abort();
    }
    return res;
}();
}

}
}
