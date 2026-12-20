#pragma once

#include <ultrantor/utils/MsgBuffer.h>
#include <drogon/utils/Utilities.h>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <utility>
#include <drogon/HttpTypes.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace drogon
{

namespace internal
{
inline bool startsWith(const std::string_view &a, const std::string_view &b)
{
    if (a.size() < b.size())
    {
        return false;
    }
    for (size_t i = 0; i < b.size(); i++)
    {
        if (a[i] != b[i])
        {
            return false;
        }
    }
    return true;
}
inline char asciiToLowerChar(unsigned char c) noexcept
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a')
                                  : static_cast<char>(c);
}
inline void lowercaseAsciiInPlace(std::string &str)
{
    for (auto &c : str)
        c = asciiToLowerChar(static_cast<unsigned char>(c));
}
inline bool startsWithIgnoreCase(const std::string_view &a,
                                 const std::string_view &b)
{
    if (a.size() < b.size())
    {
        return false;
    }
    for (size_t i = 0; i < b.size(); i++)
    {
        const auto lhs = std::tolower(static_cast<unsigned char>(a[i]));
        const auto rhs = std::tolower(static_cast<unsigned char>(b[i]));
        if (lhs != rhs)
        {
            return false;
        }
    }
    return true;
}
inline bool containsIgnoreCase(const std::string_view &haystack,
                               const std::string_view &needle)
{
    if (needle.size() > haystack.size())
    {
        return false;
    }
    if (needle.empty())
    {
        return true;
    }
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i)
    {
        size_t j = 0;
        while (j < needle.size() &&
               asciiToLowerChar(static_cast<unsigned char>(haystack[i + j])) ==
                   asciiToLowerChar(
                       static_cast<unsigned char>(needle[j])))
        {
            ++j;
        }
        if (j == needle.size())
        {
            return true;
        }
    }
    return false;
}
inline std::pair<std::string_view, std::string_view> parseLine(
    const char *begin,
    const char *end)
{
    auto p = begin;
    while (p != end)
    {
        if (*p == ':')
        {
            if (p + 1 != end && *(p + 1) == ' ')
            {
                return std::make_pair(std::string_view(begin, p - begin),
                                      std::string_view(p + 2, end - p - 2));
            }
            else
            {
                return std::make_pair(std::string_view(begin, p - begin),
                                      std::string_view(p + 1, end - p - 1));
            }
        }
        ++p;
    }
    return std::make_pair(std::string_view(), std::string_view());
}

inline std::pair<std::string_view, std::string_view> parseHeaderLineSwar(
    const char *begin,
    const char *end)
{
    const char *p = begin;
    const uint64_t needle =
        uint64_t{0x0101010101010101ULL} *
        static_cast<uint64_t>(static_cast<unsigned char>(':'));
    while (end - p >= 8)
    {
        uint64_t word = 0;
        std::memcpy(&word, p, sizeof(word));
        const uint64_t x = word ^ needle;
        if (((x - uint64_t{0x0101010101010101ULL}) & ~x &
             uint64_t{0x8080808080808080ULL}) != 0)
        {
            for (int i = 0; i < 8; ++i)
            {
                if (p[i] != ':')
                    continue;
                const char *colon = p + i;
                if (colon + 1 != end && *(colon + 1) == ' ')
                {
                    return std::make_pair(
                        std::string_view(begin, colon - begin),
                        std::string_view(colon + 2, end - colon - 2));
                }
                return std::make_pair(
                    std::string_view(begin, colon - begin),
                    std::string_view(colon + 1, end - colon - 1));
            }
        }
        p += 8;
    }
    for (; p != end; ++p)
    {
        if (*p != ':')
            continue;
        if (p + 1 != end && *(p + 1) == ' ')
        {
            return std::make_pair(std::string_view(begin, p - begin),
                                  std::string_view(p + 2, end - p - 2));
        }
        return std::make_pair(std::string_view(begin, p - begin),
                              std::string_view(p + 1, end - p - 1));
    }
    return std::make_pair(std::string_view(), std::string_view());
}

struct HeaderParameter
{
    std::string_view name;
    std::string_view value;
    bool hasValue{false};
};
inline std::string_view headerValueBeforeParameters(std::string_view value)
{
    return value.substr(0, value.find(';'));
}
inline bool nextHeaderParameter(std::string_view &remaining,
                                HeaderParameter &parameter)
{
    if (remaining.empty())
        return false;
    size_t end = 0;
    bool quoted = false;
    for (; end < remaining.size(); ++end)
    {
        const char c = remaining[end];
        if (quoted && c == '\\' && end + 1 < remaining.size())
            ++end;
        else if (c == '"')
            quoted = !quoted;
        else if (c == ';' && !quoted)
            break;
    }
    if (quoted)
    {
        remaining = {};
        return false;
    }
    const auto item = utils::trim(remaining.substr(0, end));
    remaining = end == remaining.size() ? std::string_view{}
                                        : remaining.substr(end + 1);
    const auto equal = item.find('=');
    parameter.name = utils::trim(item.substr(0, equal));
    parameter.hasValue = equal != std::string_view::npos;
    parameter.value = parameter.hasValue ? utils::trim(item.substr(equal + 1))
                                         : std::string_view{};
    return true;
}

inline bool parseHeaderParameter(std::string_view headerValue,
                                 std::string_view parameterName,
                                 std::string_view &parameterValue)
{
    size_t pos = 0;
    while ((pos = headerValue.find(';', pos)) != std::string_view::npos)
    {
        ++pos;
        while (pos < headerValue.size() &&
               (headerValue[pos] == ' ' || headerValue[pos] == '\t'))
        {
            ++pos;
        }

        const bool matchingName =
            headerValue.compare(pos, parameterName.size(), parameterName) == 0;
        if (matchingName)
        {
            pos += parameterName.size();
            while (pos < headerValue.size() &&
                   (headerValue[pos] == ' ' || headerValue[pos] == '\t'))
                ++pos;
        }
        else
        {
            while (pos < headerValue.size() && headerValue[pos] != '=' &&
                   headerValue[pos] != ';')
                ++pos;
        }
        if (pos == headerValue.size() || headerValue[pos] != '=')
            continue;

        ++pos;
        while (pos < headerValue.size() &&
               (headerValue[pos] == ' ' || headerValue[pos] == '\t'))
        {
            ++pos;
        }

        auto valueBegin = pos;
        size_t valueEnd;
        if (pos < headerValue.size() && headerValue[pos] == '"')
        {
            valueBegin = ++pos;
            while (pos < headerValue.size() && headerValue[pos] != '"')
                pos +=
                    (headerValue[pos] == '\\' && pos + 1 < headerValue.size())
                        ? 2
                        : 1;
            if (pos >= headerValue.size())
            {
                return false;
            }
            valueEnd = pos;
            pos = valueEnd + 1;
        }
        else
        {
            valueEnd = headerValue.find(';', pos);
            if (valueEnd == std::string_view::npos)
            {
                valueEnd = headerValue.size();
            }
            pos = valueEnd;
            while (valueEnd > valueBegin && (headerValue[valueEnd - 1] == ' ' ||
                                             headerValue[valueEnd - 1] == '\t'))
            {
                --valueEnd;
            }
        }

        if (matchingName)
        {
            parameterValue =
                headerValue.substr(valueBegin, valueEnd - valueBegin);
            return true;
        }
    }
    return false;
}

inline bool parseMultipartBoundary(std::string_view contentType,
                                   std::string_view &boundary)
{
    constexpr std::string_view mediaType = "multipart/form-data";
    constexpr std::string_view boundaryName = "boundary";
    const auto semi = contentType.find(';');
    if (semi == std::string_view::npos)
        return false;
    const auto type = utils::trim(contentType.substr(0, semi));
    if (type.size() != mediaType.size() ||
        (type != mediaType && !startsWithIgnoreCase(type, mediaType)))
        return false;

    const auto isSpace = [](char c) { return c == ' ' || c == '\t'; };
    size_t pos = semi + 1;
    bool found = false;
    while (pos < contentType.size())
    {
        while (pos < contentType.size() && isSpace(contentType[pos]))
            ++pos;
        const auto nameBegin = pos;
        while (pos < contentType.size() && contentType[pos] != '=' &&
               contentType[pos] != ';')
            ++pos;
        if (pos == contentType.size() || contentType[pos] != '=')
            return false;

        auto nameEnd = pos;
        while (nameEnd > nameBegin && isSpace(contentType[nameEnd - 1]))
            --nameEnd;
        const bool isBoundary =
            nameEnd - nameBegin == boundaryName.size() &&
            startsWithIgnoreCase(contentType.substr(nameBegin,
                                                    nameEnd - nameBegin),
                                 boundaryName);

        ++pos;
        while (pos < contentType.size() && isSpace(contentType[pos]))
            ++pos;
        const bool quotedValue =
            pos < contentType.size() && contentType[pos] == '"';
        size_t valueBegin = pos;
        size_t valueEnd;
        if (quotedValue)
        {
            valueBegin = ++pos;
            while (pos < contentType.size())
            {
                if (contentType[pos] == '\\' && pos + 1 < contentType.size())
                    pos += 2;
                else if (contentType[pos] == '"')
                    break;
                else
                    ++pos;
            }
            if (pos == contentType.size())
                return false;
            valueEnd = pos++;
            while (pos < contentType.size() && isSpace(contentType[pos]))
                ++pos;
            if (pos < contentType.size() && contentType[pos] != ';')
                return false;
        }
        else
        {
            bool inQuotes = false;
            while (pos < contentType.size())
            {
                const char c = contentType[pos];
                if (inQuotes && c == '\\' && pos + 1 < contentType.size())
                    pos += 2;
                else if (c == '"')
                {
                    inQuotes = !inQuotes;
                    ++pos;
                }
                else if (c == ';' && !inQuotes)
                    break;
                else
                    ++pos;
            }
            if (inQuotes)
                return false;
            valueEnd = pos;
            while (valueEnd > valueBegin && isSpace(contentType[valueEnd - 1]))
                --valueEnd;
        }
        if (isBoundary)
        {
            const auto value =
                contentType.substr(valueBegin, valueEnd - valueBegin);
            if (found || value.empty() || value.size() > 70 ||
                value.back() == ' ')
                return false;
            for (const unsigned char c : value)
            {
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '\'' || c == '+' ||
                    c == '_' || c == '-' || c == '.')
                    continue;
                if (quotedValue &&
                    (c == '(' || c == ')' || c == ',' || c == '/' || c == ':' ||
                     c == '=' || c == '?' || c == ' '))
                    continue;
                return false;
            }
            boundary = value;
            found = true;
        }
        if (pos < contentType.size())
            ++pos;
    }
    return found;
}

}
class Cookie;

const std::string_view &contentTypeToMime(ContentType contentType);
const std::string_view &statusCodeToString(int code);
ContentType getContentType(const std::string &fileName);
ContentType parseContentType(const std::string_view &contentType);
FileType parseFileType(const std::string_view &fileExtension);
FileType getFileType(ContentType contentType);
void registerCustomExtensionMime(const std::string &ext,
                                 const std::string &mime);
const std::string_view fileNameToMime(const std::string &fileName);
std::pair<ContentType, const std::string_view> fileNameToContentTypeAndMime(
    const std::string &filename);

inline std::string_view getFileExtension(const std::string &fileName)
{
    auto pos = fileName.rfind('.');
    if (pos == std::string::npos)
        return "";
    return std::string_view(&fileName[pos + 1], fileName.length() - pos - 1);
}

const std::vector<std::string_view> &getFileExtensions(ContentType contentType);
bool isValidHeader(std::string_view field, std::string_view value);
bool isValidCookie(std::string_view key, std::string_view value);
bool isValidCookie(const Cookie &cookie);
bool parseContentLength(std::string_view value, size_t &length);
bool containsCRLF(std::string_view str);
std::optional<std::string> canonicalizePath(std::string_view path);

namespace internal
{
class HttpHeaderFieldIterator
{
  public:
    HttpHeaderFieldIterator(std::string_view value, char delimiter)
        : remaining_(value), delimiter_(delimiter)
    {
    }

    std::optional<std::string_view> next();

  private:
    std::string_view remaining_;
    char delimiter_;
    bool done_{false};
};
class HttpHeaderParameterIterator
{
  public:
    explicit HttpHeaderParameterIterator(HttpHeaderFieldIterator fields)
        : fields_(fields)
    {
    }

    std::optional<std::pair<std::string_view, std::string_view>> next();

  private:
    HttpHeaderFieldIterator fields_;
};
}

internal::HttpHeaderFieldIterator iterateHeaderField(std::string_view value);
std::pair<std::string_view, internal::HttpHeaderParameterIterator>
iterateHeaderParameters(std::string_view value);
bool containsHttpToken(std::string_view value, std::string_view token);

inline const std::vector<std::string_view> &getFileExtensions(
    const std::string_view &contentType)
{
    return getFileExtensions(parseContentType(contentType));
}

}
