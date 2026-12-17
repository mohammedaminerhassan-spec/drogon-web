#pragma once

#include <drogon/exports.h>
#include <ultrantor/utils/Date.h>
#include <ultrantor/utils/Funcs.h>
#include <ultrantor/utils/Utilities.h>
#include <ultrantor/utils/LogStream.h>
#include <memory>
#include <string>
#include <vector>
#include <set>
#include <limits>
#include <sstream>
#include <algorithm>
#include <filesystem>
#include <string_view>
#include <unordered_map>
#include <type_traits>
#include <array>
#include <cstddef>
#include <iterator>
#include <new>
#include <stdexcept>
#ifdef _WIN32
#include <time.h>
DROGON_EXPORT char *strptime(const char *s, const char *f, struct tm *tm);
DROGON_EXPORT time_t timegm(struct tm *tm);
#endif
namespace drogon
{
namespace internal
{
template <typename T, typename = void>
struct CanConvertFromStringStream : std::false_type
{
};

template <typename T>
struct CanConvertFromStringStream<
    T,
    std::void_t<decltype(std::declval<std::stringstream &>() >>
                         std::declval<T &>())>> : std::true_type
{
};

template <typename T>
struct CanConstructFromString : std::is_constructible<T, std::string>
{
};

template <typename T>
struct CanConvertFromString : std::is_assignable<T &, std::string>
{
};

}
DROGON_EXPORT const std::string_view &statusCodeToString(int code);

namespace utils
{
DROGON_EXPORT bool isInteger(std::string_view str);
DROGON_EXPORT bool isBase64(std::string_view str);
DROGON_EXPORT bool isValidUTF8(std::string_view str);
DROGON_EXPORT std::string genRandomString(int length);
DROGON_EXPORT std::string binaryStringToHex(const unsigned char *ptr,
                                            size_t length,
                                            bool lowerCase = false);
DROGON_EXPORT std::string hexToBinaryString(const char *ptr, size_t length);
DROGON_EXPORT std::vector<char> hexToBinaryVector(const char *ptr,
                                                  size_t length);

DROGON_EXPORT void binaryStringToHex(const char *ptr,
                                     size_t length,
                                     char *out,
                                     bool lowerCase = false);
inline std::vector<std::string> splitString(const std::string &str,
                                            const std::string &separator,
                                            bool acceptEmptyString = false)
{
    return ultrantor::splitString(str, separator, acceptEmptyString);
}
inline size_t utf8Length(std::string_view str)
{
    size_t length = 0;

    for (size_t i = 0; i < str.size();)
    {
        unsigned char ch = static_cast<unsigned char>(str[i]);

        if ((ch & 0b10000000) == 0)
        {
            ++i;
        }
        else if ((ch & 0b11100000) == 0b11000000 && i + 1 < str.size() &&
                 (static_cast<unsigned char>(str[i + 1]) & 0b11000000) ==
                     0b10000000)
        {
            i += 2;
        }
        else if ((ch & 0b11110000) == 0b11100000 && i + 2 < str.size() &&
                 (static_cast<unsigned char>(str[i + 1]) & 0b11000000) ==
                     0b10000000 &&
                 (static_cast<unsigned char>(str[i + 2]) & 0b11000000) ==
                     0b10000000)
        {
            i += 3;
        }
        else if ((ch & 0b11111000) == 0b11110000 && i + 3 < str.size() &&
                 (static_cast<unsigned char>(str[i + 1]) & 0b11000000) ==
                     0b10000000 &&
                 (static_cast<unsigned char>(str[i + 2]) & 0b11000000) ==
                     0b10000000 &&
                 (static_cast<unsigned char>(str[i + 3]) & 0b11000000) ==
                     0b10000000)
        {
            i += 4;
        }
        else
        {
            ++i;
        }

        ++length;
    }

    return length;
}

DROGON_EXPORT std::set<std::string> splitStringToSet(
    const std::string &str,
    const std::string &separator);
inline bool ci_equals(std::string_view str1, std::string_view str2)
{
    if (str1.size() != str2.size())
        return false;
    return std::equal(str1.begin(),
                      str1.end(),
                      str2.begin(),
                      [](unsigned char a, unsigned char b) {
                          return std::tolower(a) == std::tolower(b);
                      });
}
inline std::string_view &trim_inplace(std::string_view &str)
{
    auto pos = str.find_first_not_of(" \t");
    str.remove_prefix((std::min)(pos, str.size()));
    if (str.empty())
        return str;
    pos = str.find_last_not_of(" \t");
    str.remove_suffix(str.size() - pos - 1);
    return str;
}
inline std::string_view trim(std::string_view str)
{
    return trim_inplace(str);
}
inline std::string trim(std::string &&str)
{
    auto pos = str.find_last_not_of(" \t");
    if (pos == std::string::npos)
        return {};
    str.resize(pos + 1);
    pos = str.find_first_not_of(" \t");
    if (pos > 0)
        str.erase(0, pos);
    return str;
}
inline std::vector<std::string_view> splitStringView(
    std::string_view str,
    std::string_view separator,
    bool trimValues = true,
    bool acceptEmptyString = false)
{
    std::vector<std::string_view> result;
    if (separator.empty())
    {
        if (trimValues)
            trim_inplace(str);
        if (acceptEmptyString || !str.empty())
            result.push_back(str);
        return result;
    }
    size_t start = 0;
    size_t end = 0;
    while ((end = str.find(separator, start)) != std::string_view::npos)
    {
        auto token = str.substr(start, end - start);
        if (trimValues)
            trim_inplace(token);
        if (acceptEmptyString || !token.empty())
            result.push_back(token);
        start = end + separator.size();
    }
    auto token = str.substr(start);
    if (trimValues)
        trim_inplace(token);
    if (acceptEmptyString || !token.empty())
    {
        result.push_back(token);
    }
    return result;
}
inline std::set<std::string_view> splitStringViewToSet(
    std::string_view str,
    std::string_view separator,
    bool trimValues = true,
    bool acceptEmptyString = false)
{
    auto v = splitStringView(str, separator, trimValues, acceptEmptyString);
    return std::set<std::string_view>(v.begin(), v.end());
}
inline std::string joinStringViews(const std::vector<std::string_view> &strs,
                                   std::string_view separator)
{
    std::string result;
    for (std::string_view str : strs)
    {
        if (trim_inplace(str).empty())
            continue;
        if (!result.empty())
            result.append(separator);
        result.append(str);
    }
    return result;
}
inline std::string joinStringViews(const std::set<std::string_view> &strs,
                                   std::string_view separator)
{
    return joinStringViews(std::vector<std::string_view>{strs.begin(),
                                                         strs.end()},
                           separator);
}
DROGON_EXPORT std::string getUuid(bool lowercase = true);
constexpr size_t base64EncodedLength(size_t in_len, bool padded = true)
{
    return padded ? ((in_len + 3 - 1) / 3) * 4 : (in_len * 8 + 6 - 1) / 6;
}
DROGON_EXPORT void base64Encode(const unsigned char *bytesToEncode,
                                size_t inLen,
                                unsigned char *outputBuffer,
                                bool urlSafe = false,
                                bool padded = true);
inline std::string base64Encode(const unsigned char *bytesToEncode,
                                size_t inLen,
                                bool urlSafe = false,
                                bool padded = true)
{
    std::string ret;
    ret.resize(base64EncodedLength(inLen, padded));
    base64Encode(
        bytesToEncode, inLen, (unsigned char *)ret.data(), urlSafe, padded);
    return ret;
}
inline std::string base64Encode(std::string_view data,
                                bool urlSafe = false,
                                bool padded = true)
{
    return base64Encode((unsigned char *)data.data(),
                        data.size(),
                        urlSafe,
                        padded);
}
inline void base64EncodeUnpadded(const unsigned char *bytesToEncode,
                                 size_t inLen,
                                 unsigned char *outputBuffer,
                                 bool urlSafe = false)
{
    base64Encode(bytesToEncode, inLen, outputBuffer, urlSafe, false);
}
inline std::string base64EncodeUnpadded(const unsigned char *bytesToEncode,
                                        size_t inLen,
                                        bool urlSafe = false)
{
    return base64Encode(bytesToEncode, inLen, urlSafe, false);
}
inline std::string base64EncodeUnpadded(std::string_view data,
                                        bool urlSafe = false)
{
    return base64Encode(data, urlSafe, false);
}
constexpr size_t base64DecodedLength(size_t inLen)
{
    return (inLen * 3) / 4;
}
DROGON_EXPORT size_t base64Decode(const char *encodedString,
                                  size_t inLen,
                                  unsigned char *outputBuffer);
inline std::string base64Decode(std::string_view encodedString)
{
    auto inLen = encodedString.size();
    std::string ret;
    ret.resize(base64DecodedLength(inLen));
    ret.resize(
        base64Decode(encodedString.data(), inLen, (unsigned char *)ret.data()));
    return ret;
}

DROGON_EXPORT std::vector<char> base64DecodeToVector(
    std::string_view encodedString);
DROGON_EXPORT bool needUrlDecoding(const char *begin, const char *end);
DROGON_EXPORT std::string urlDecode(const char *begin, const char *end);

inline std::string urlDecode(const std::string &szToDecode)
{
    auto begin = szToDecode.data();
    return urlDecode(begin, begin + szToDecode.length());
}

inline std::string urlDecode(const std::string_view &szToDecode)
{
    auto begin = szToDecode.data();
    return urlDecode(begin, begin + szToDecode.length());
}
DROGON_EXPORT std::string urlDecodePath(const char *begin, const char *end);

inline std::string urlDecodePath(const std::string_view &szToDecode)
{
    auto begin = szToDecode.data();
    return urlDecodePath(begin, begin + szToDecode.length());
}

DROGON_EXPORT std::string urlEncode(const std::string &);
DROGON_EXPORT std::string urlEncodePath(const std::string &);
DROGON_EXPORT std::string urlEncodeComponent(const std::string &);
DROGON_EXPORT std::string getMd5(const char *data, const size_t dataLen);

inline std::string getMd5(const std::string &originalString)
{
    return getMd5(originalString.data(), originalString.length());
}
DROGON_EXPORT std::string getSha1(const char *data, const size_t dataLen);

inline std::string getSha1(const std::string &originalString)
{
    return getSha1(originalString.data(), originalString.length());
}
DROGON_EXPORT std::string getSha256(const char *data, const size_t dataLen);

inline std::string getSha256(const std::string &originalString)
{
    return getSha256(originalString.data(), originalString.length());
}
DROGON_EXPORT std::string getSha3(const char *data, const size_t dataLen);

inline std::string getSha3(const std::string &originalString)
{
    return getSha3(originalString.data(), originalString.length());
}
DROGON_EXPORT std::string getBlake2b(const char *data, const size_t dataLen);

inline std::string getBlake2b(const std::string &originalString)
{
    return getBlake2b(originalString.data(), originalString.length());
}
DROGON_EXPORT std::string gzipCompress(const char *data, const size_t ndata);
DROGON_EXPORT std::string gzipDecompress(const char *data, const size_t ndata);
DROGON_EXPORT std::string brotliCompress(const char *data, const size_t ndata);
DROGON_EXPORT std::string brotliDecompress(const char *data,
                                           const size_t ndata);
DROGON_EXPORT std::string zstdCompress(const char *data, const size_t ndata);
DROGON_EXPORT std::string zstdDecompress(const char *data, const size_t ndata);
// Bounded decompression for untrusted input. Returns false (leaving out
// empty) when the input is invalid or decodes to more than maxOutputSize
// bytes. Unlike the unbounded helpers above, a small compressed payload
// cannot expand without limit (decompression bomb).
DROGON_EXPORT bool gzipDecompressLimited(const char *data,
                                         const size_t ndata,
                                         const size_t maxOutputSize,
                                         std::string &out);
DROGON_EXPORT bool brotliDecompressLimited(const char *data,
                                           const size_t ndata,
                                           const size_t maxOutputSize,
                                           std::string &out);
DROGON_EXPORT bool zstdDecompressLimited(const char *data,
                                         const size_t ndata,
                                         const size_t maxOutputSize,
                                         std::string &out);
DROGON_EXPORT char *getHttpFullDate(
    const ultrantor::Date &date = ultrantor::Date::now());

DROGON_EXPORT const std::string &getHttpFullDateStr(
    const ultrantor::Date &date = ultrantor::Date::now());

DROGON_EXPORT void dateToCustomFormattedString(const std::string &fmtStr,
                                               std::string &str,
                                               const ultrantor::Date &date);
DROGON_EXPORT ultrantor::Date getHttpDate(const std::string &httpFullDateString);
DROGON_EXPORT std::string formattedString(const char *format, ...);
DROGON_EXPORT int createPath(const std::string &path);
inline std::string fromWidePath(const std::wstring &strPath)
{
    return ultrantor::utils::fromWidePath(strPath);
}
inline std::wstring toWidePath(const std::string &strUtf8Path)
{
    return ultrantor::utils::toWidePath(strUtf8Path);
}
#if defined(_WIN32) && !defined(__MINGW32__)
inline std::wstring toNativePath(const std::string &strPath)
{
    return ultrantor::utils::toNativePath(strPath);
}

inline const std::wstring &toNativePath(const std::wstring &strPath)
{
    return ultrantor::utils::toNativePath(strPath);
}
#else
inline const std::string &toNativePath(const std::string &strPath)
{
    return ultrantor::utils::toNativePath(strPath);
}

inline std::string toNativePath(const std::wstring &strPath)
{
    return ultrantor::utils::toNativePath(strPath);
}
#endif
inline const std::string &fromNativePath(const std::string &strPath)
{
    return ultrantor::utils::fromNativePath(strPath);
}
inline std::string fromNativePath(const std::wstring &strPath)
{
    return ultrantor::utils::fromNativePath(strPath);
}
DROGON_EXPORT void replaceAll(std::string &s,
                              const std::string &from,
                              const std::string &to);
DROGON_EXPORT bool secureRandomBytes(void *ptr, size_t size);
DROGON_EXPORT std::string secureRandomString(size_t size);
DROGON_EXPORT std::string getSecureTokenHex(size_t byteCount);
DROGON_EXPORT std::string getSecureTokenBase64Url(size_t byteCount);
DROGON_EXPORT std::string hmacSha256(std::string_view key,
                                     std::string_view data);
DROGON_EXPORT std::string hmacSha256Hex(std::string_view key,
                                        std::string_view data);
DROGON_EXPORT bool constantTimeEqual(std::string_view a, std::string_view b);

template <typename T>
T fromString(const std::string &p) noexcept(false)
{
    if constexpr (std::is_integral<T>::value && std::is_signed<T>::value)
    {
        std::size_t pos;
        auto v = std::stoll(p, &pos);
        if (pos != p.size())
            throw std::invalid_argument("Invalid value");
        if ((v < static_cast<long long>((std::numeric_limits<T>::min)())) ||
            (v > static_cast<long long>((std::numeric_limits<T>::max)())))
            throw std::out_of_range("Value out of range");
        return static_cast<T>(v);
    }
    else if constexpr (std::is_integral<T>::value &&
                       (!std::is_signed<T>::value))
    {
        std::size_t pos;
        auto v = std::stoull(p, &pos);
        if (pos != p.size())
            throw std::invalid_argument("Invalid value");
        if (v >
            static_cast<unsigned long long>((std::numeric_limits<T>::max)()))
            throw std::out_of_range("Value out of range");
        return static_cast<T>(v);
    }
    else if constexpr (std::is_floating_point<T>::value)
    {
        std::size_t pos;
        auto v = std::stold(p, &pos);
        if (pos != p.size())
            throw std::invalid_argument("Invalid value");
        if ((v <
             static_cast<long double>((std::numeric_limits<T>::lowest)())) ||
            (v > static_cast<long double>((std::numeric_limits<T>::max)())))
            throw std::out_of_range("Value out of range");
        return static_cast<T>(v);
    }
    else if constexpr (internal::CanConvertFromStringStream<T>::value)
    {
        T value{};
        if (!p.empty())
        {
            std::stringstream ss(p);
            ss.exceptions(std::ios_base::failbit);
            ss >> value;
            if (!ss.eof())
                throw std::runtime_error("Bad type conversion");
        }
        return value;
    }
    else
    {
        throw std::runtime_error("Bad type conversion");
    }
}

template <>
inline std::string fromString<std::string>(const std::string &p) noexcept(false)
{
    return p;
}

template <>
inline bool fromString<bool>(const std::string &p) noexcept(false)
{
    if (!p.empty() && std::all_of(p.begin(), p.end(), [](unsigned char c) {
            return std::isdigit(c);
        }))
        return (std::stoll(p) != 0);
    std::string l{p};
    std::transform(p.begin(), p.end(), l.begin(), [](unsigned char c) {
        return (char)tolower(c);
    });
    if (l == "true")
    {
        return true;
    }
    else if (l == "false")
    {
        return false;
    }
    throw std::runtime_error("Can't convert from string '" + p + "' to bool");
}

DROGON_EXPORT bool supportsTls() noexcept;

namespace internal
{
DROGON_EXPORT extern const size_t fixedRandomNumber;

struct SafeStringHash
{
    using is_transparent = void;
    size_t operator()(std::string_view str) const
    {
        const size_t A = 6665339;
        const size_t B = 2534641;
        size_t h = fixedRandomNumber;
        for (char ch : str)
            h = (h * A) ^ (ch * B);
        return h;
    }
    size_t operator()(const std::string &str) const
    {
        return (*this)(std::string_view(str));
    }
};
}
}
template <typename T>
class SafeStringMap
{
  public:
    using key_type = std::string;
    using mapped_type = T;
    using value_type = std::pair<const std::string, T>;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;

  private:
    using Entry = value_type;
    // Entries per allocation block. Pointer stability (the reason
    // for blocks) is preserved at any size; 16 entries per block
    // cuts block allocations fourfold vs. 4. Every use goes
    // through this constant, so no layout assumption depends on it.
    static constexpr size_t kBlockSize = 16;
    static constexpr size_t kInlinePtrs = 16;
    static constexpr size_type npos = static_cast<size_type>(-1);
    struct Block
    {
        Entry entries[kBlockSize];
    };
    struct TransparentStringEqual
    {
        using is_transparent = void;
        bool operator()(std::string_view lhs, std::string_view rhs) const
        {
            return lhs == rhs;
        }
    };
    using Index = std::unordered_map<std::string,
                                     std::pair<Entry *, size_type>,
                                     utils::internal::SafeStringHash,
                                     TransparentStringEqual>;

  public:
    template <bool IsConst>
    class Iterator
    {
        using MapType =
            std::conditional_t<IsConst, const SafeStringMap, SafeStringMap>;
        MapType *map_{nullptr};
        size_type index_{0};
        friend class SafeStringMap;
        template <bool>
        friend class Iterator;

      public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = std::pair<const std::string, T>;
        using difference_type = std::ptrdiff_t;
        using reference = std::conditional_t<IsConst,
                                             const value_type &,
                                             value_type &>;
        using pointer = std::conditional_t<IsConst,
                                           const value_type *,
                                           value_type *>;
        Iterator() = default;
        Iterator(MapType *map, size_type index)
            : map_(map), index_(index)
        {
        }
        template <bool B, std::enable_if_t<IsConst && !B, int> = 0>
        Iterator(const Iterator<B> &other)
            : map_(other.map_), index_(other.index_)
        {
        }
        reference operator*() const
        {
            Entry *entry = map_->ptrs_[index_];
            return static_cast<reference>(*entry);
        }
        pointer operator->() const
        {
            return &operator*();
        }
        Iterator &operator++()
        {
            ++index_;
            return *this;
        }
        Iterator operator++(int)
        {
            Iterator tmp(*this);
            ++index_;
            return tmp;
        }
        template <bool B>
        bool operator==(const Iterator<B> &other) const
        {
            return map_ == other.map_ && index_ == other.index_;
        }
        template <bool B>
        bool operator!=(const Iterator<B> &other) const
        {
            return !(*this == other);
        }
    };
    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;

    SafeStringMap() = default;
    SafeStringMap(const SafeStringMap &other)
    {
        for (size_type i = 0; i < other.size_; ++i)
            appendEntry(*other.ptrs_[i]);
    }
    SafeStringMap(SafeStringMap &&other) noexcept
    {
        moveFrom(other);
    }
    SafeStringMap &operator=(const SafeStringMap &other)
    {
        if (this != &other)
        {
            SafeStringMap tmp(other);
            swap(tmp);
        }
        return *this;
    }
    SafeStringMap &operator=(SafeStringMap &&other) noexcept
    {
        if (this != &other)
        {
            destroyBlocks();
            if (ptrs_ != inlinePtrs_.data())
                delete[] ptrs_;
            moveFrom(other);
        }
        return *this;
    }
    ~SafeStringMap()
    {
        destroyBlocks();
        if (ptrs_ != inlinePtrs_.data())
            delete[] ptrs_;
    }

    iterator begin() noexcept
    {
        return iterator{this, 0};
    }
    const_iterator begin() const noexcept
    {
        return const_iterator{this, 0};
    }
    const_iterator cbegin() const noexcept
    {
        return begin();
    }
    iterator end() noexcept
    {
        return iterator{this, size_};
    }
    const_iterator end() const noexcept
    {
        return const_iterator{this, size_};
    }
    const_iterator cend() const noexcept
    {
        return end();
    }

    iterator find(const key_type &key)
    {
        const size_type idx = findIndex(key);
        return idx == npos ? end() : iterator{this, idx};
    }
    const_iterator find(const key_type &key) const
    {
        const size_type idx = findIndex(key);
        return idx == npos ? end() : const_iterator{this, idx};
    }
    size_type count(const key_type &key) const
    {
        return findIndex(key) == npos ? 0 : 1;
    }
    // Heterogeneous lookup by string_view: no temporary std::string
    // key is constructed. Constrained to string_view so that
    // const char* / string-literal calls keep resolving to the
    // const key_type& overloads above (a plain string_view
    // overload would make those calls ambiguous).
    template <typename K,
              std::enable_if_t<std::is_same_v<std::decay_t<K>,
                                              std::string_view>,
                               int> = 0>
    iterator find(const K &key)
    {
        const size_type idx = findIndexView(key);
        return idx == npos ? end() : iterator{this, idx};
    }
    template <typename K,
              std::enable_if_t<std::is_same_v<std::decay_t<K>,
                                              std::string_view>,
                               int> = 0>
    const_iterator find(const K &key) const
    {
        const size_type idx = findIndexView(key);
        return idx == npos ? end() : const_iterator{this, idx};
    }
    template <typename K,
              std::enable_if_t<std::is_same_v<std::decay_t<K>,
                                              std::string_view>,
                               int> = 0>
    size_type count(const K &key) const
    {
        return findIndexView(key) == npos ? 0 : 1;
    }
    bool contains(const key_type &key) const
    {
        return findIndex(key) != npos;
    }
    template <typename K,
              std::enable_if_t<std::is_same_v<std::decay_t<K>,
                                              std::string_view>,
                               int> = 0>
    bool contains(const K &key) const
    {
        return findIndexView(key) != npos;
    }
    mapped_type &at(const key_type &key)
    {
        const size_type idx = findIndex(key);
        if (idx == npos)
            throw std::out_of_range("SafeStringMap::at");
        return ptrs_[idx]->second;
    }
    const mapped_type &at(const key_type &key) const
    {
        const size_type idx = findIndex(key);
        if (idx == npos)
            throw std::out_of_range("SafeStringMap::at");
        return ptrs_[idx]->second;
    }
    mapped_type &operator[](const key_type &key)
    {
        const size_type idx = findIndex(key);
        if (idx != npos)
            return ptrs_[idx]->second;
        return appendEntry(Entry(key, mapped_type{}))->second;
    }
    mapped_type &operator[](key_type &&key)
    {
        const size_type idx = findIndex(key);
        if (idx != npos)
            return ptrs_[idx]->second;
        return appendEntry(Entry(std::move(key), mapped_type{}))->second;
    }
    template <typename... Args>
    std::pair<iterator, bool> emplace(Args &&...args)
    {
        Entry candidate(std::forward<Args>(args)...);
        const size_type idx = findIndex(candidate.first);
        if (idx != npos)
            return {iterator{this, idx}, false};
        appendEntry(std::move(candidate));
        return {iterator{this, size_ - 1}, true};
    }
    std::pair<iterator, bool> insert(const value_type &value)
    {
        return emplace(value);
    }
    std::pair<iterator, bool> insert(value_type &&value)
    {
        return emplace(std::move(value));
    }
    size_type erase(const key_type &key)
    {
        const size_type idx = findIndex(key);
        if (idx == npos)
            return 0;
        removeAt(idx);
        return 1;
    }
    iterator erase(const_iterator position)
    {
        if (position.index_ >= size_)
            return end();
        const size_type idx = position.index_;
        removeAt(idx);
        return iterator{this, idx};
    }
    void clear()
    {
        for (size_type i = 0; i < size_; ++i)
            freeList_.push_back(ptrs_[i]);
        size_ = 0;
        index_.clear();
    }
    bool empty() const noexcept
    {
        return size_ == 0;
    }
    size_type size() const noexcept
    {
        return size_;
    }
    void reserve(size_type n)
    {
        ensurePtrCapacity(n);
        while (blocks_.size() * kBlockSize - size_ < n)
            blocks_.push_back(new Block);
        if (hashed_)
            index_.reserve(n);
    }
    void swap(SafeStringMap &other) noexcept
    {
        Entry **heapMine =
            ptrCapacity_ > kInlinePtrs ? ptrs_ : nullptr;
        Entry **heapOther =
            other.ptrCapacity_ > kInlinePtrs ? other.ptrs_ : nullptr;
        inlinePtrs_.swap(other.inlinePtrs_);
        std::swap(heapMine, heapOther);
        ptrs_ = heapMine != nullptr ? heapMine : inlinePtrs_.data();
        other.ptrs_ =
            heapOther != nullptr ? heapOther : other.inlinePtrs_.data();
        std::swap(ptrCapacity_, other.ptrCapacity_);
        std::swap(size_, other.size_);
        std::swap(hashed_, other.hashed_);
        blocks_.swap(other.blocks_);
        std::swap(fillBlock_, other.fillBlock_);
        std::swap(blockUsed_, other.blockUsed_);
        freeList_.swap(other.freeList_);
        index_.swap(other.index_);
    }
    bool operator==(const SafeStringMap &other) const
    {
        if (size_ != other.size_)
            return false;
        for (size_type i = 0; i < size_; ++i)
        {
            const size_type idx = other.findIndex(ptrs_[i]->first);
            if (idx == npos || !(other.ptrs_[idx]->second == ptrs_[i]->second))
                return false;
        }
        return true;
    }
    bool operator!=(const SafeStringMap &other) const
    {
        return !(*this == other);
    }

  private:
    std::vector<Block *> blocks_;
    size_type fillBlock_{0};
    size_type blockUsed_{0};
    std::array<Entry *, kInlinePtrs> inlinePtrs_{};
    Entry **ptrs_{inlinePtrs_.data()};
    size_type ptrCapacity_{kInlinePtrs};
    size_type size_{0};
    std::vector<Entry *> freeList_;
    Index index_;
    bool hashed_{false};

    void destroyBlocks()
    {
        for (Block *block : blocks_)
            delete block;
        blocks_.clear();
        fillBlock_ = 0;
        blockUsed_ = 0;
    }
    Entry *freshSlot()
    {
        if (!freeList_.empty())
        {
            Entry *entry = freeList_.back();
            freeList_.pop_back();
            return entry;
        }
        if (fillBlock_ >= blocks_.size())
            blocks_.push_back(new Block);
        if (blockUsed_ == kBlockSize)
        {
            ++fillBlock_;
            blockUsed_ = 0;
            if (fillBlock_ >= blocks_.size())
                blocks_.push_back(new Block);
        }
        return &blocks_[fillBlock_]->entries[blockUsed_++];
    }
    void ensurePtrCapacity(size_type need)
    {
        if (need <= ptrCapacity_)
            return;
        size_type newCapacity = ptrCapacity_ * 2;
        while (newCapacity < need)
            newCapacity *= 2;
        Entry **newPtrs = new Entry *[newCapacity];
        for (size_type i = 0; i < size_; ++i)
            newPtrs[i] = ptrs_[i];
        if (ptrs_ != inlinePtrs_.data())
            delete[] ptrs_;
        ptrs_ = newPtrs;
        ptrCapacity_ = newCapacity;
    }
    void promote()
    {
        index_.reserve(size_ * 2 + 1);
        for (size_type i = 0; i < size_; ++i)
        {
            index_.emplace(ptrs_[i]->first,
                           std::make_pair(ptrs_[i], i));
        }
        hashed_ = true;
    }
    template <typename U>
    Entry *appendEntry(U &&candidate)
    {
        ensurePtrCapacity(size_ + 1);
        Entry *slot = freshSlot();
        slot->~Entry();
        new (slot) Entry(std::forward<U>(candidate));
        ptrs_[size_] = slot;
        if (hashed_)
            index_.emplace(slot->first, std::make_pair(slot, size_));
        ++size_;
        if (!hashed_ && size_ > kInlinePtrs)
            promote();
        return slot;
    }
    size_type findIndex(const key_type &key) const
    {
        return findIndexView(key);
    }
    size_type findIndexView(std::string_view key) const
    {
        if (hashed_)
        {
            auto it = index_.find(key);
            return it == index_.end() ? npos
                                       : it->second.second;
        }
        for (size_type i = 0; i < size_; ++i)
        {
            if (ptrs_[i]->first == key)
                return i;
        }
        return npos;
    }
    void removeAt(size_type idx)
    {
        Entry *removed = ptrs_[idx];
        if (hashed_)
            index_.erase(removed->first);
        --size_;
        if (idx != size_)
        {
            ptrs_[idx] = ptrs_[size_];
            if (hashed_)
                index_[ptrs_[idx]->first].second = idx;
        }
        freeList_.push_back(removed);
    }
    void resetAfterMove() noexcept
    {
        blocks_.clear();
        fillBlock_ = 0;
        blockUsed_ = 0;
        ptrs_ = inlinePtrs_.data();
        ptrCapacity_ = kInlinePtrs;
        size_ = 0;
        hashed_ = false;
        freeList_.clear();
        index_.clear();
    }
    void moveFrom(SafeStringMap &other) noexcept
    {
        blocks_ = std::move(other.blocks_);
        fillBlock_ = other.fillBlock_;
        blockUsed_ = other.blockUsed_;
        if (other.ptrs_ == other.inlinePtrs_.data())
        {
            inlinePtrs_ = other.inlinePtrs_;
            ptrs_ = inlinePtrs_.data();
        }
        else
        {
            ptrs_ = other.ptrs_;
        }
        ptrCapacity_ = other.ptrCapacity_;
        size_ = other.size_;
        hashed_ = other.hashed_;
        freeList_ = std::move(other.freeList_);
        index_ = std::move(other.index_);
        other.resetAfterMove();
    }
};
}

namespace ultrantor
{
inline LogStream &operator<<(LogStream &ls, const std::filesystem::path &p)
{
    return ls << p.string();
}
}
