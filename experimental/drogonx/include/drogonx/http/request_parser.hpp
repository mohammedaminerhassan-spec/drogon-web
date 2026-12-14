#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

namespace drogonx::http
{

enum class ParseStatus
{
    complete,
    need_more,
    malformed,
    header_too_large,
    too_many_headers,
    body_too_large,
    chunked_body,
    unsupported_transfer_encoding
};

struct HeaderView
{
    std::string_view name;
    std::string_view value;
};

template <std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 32 * 1024,
          std::size_t MaxBodyBytes = 8 * 1024 * 1024>
struct RequestView
{
    std::string_view method;
    std::string_view target;
    std::string_view version;
    std::array<HeaderView, MaxHeaders> headers{};
    std::size_t header_count{0};
    std::string_view body;
    std::size_t consumed_bytes{0};

    [[nodiscard]] std::string_view header(std::string_view key) const noexcept
    {
        for (std::size_t i = 0; i < header_count; ++i)
            if (ascii_iequals(headers[i].name, key))
                return headers[i].value;
        return {};
    }

    [[nodiscard]] static constexpr std::size_t max_header_bytes() noexcept
    {
        return MaxHeaderBytes;
    }

  private:
    [[nodiscard]] static constexpr unsigned char lower(unsigned char c) noexcept
    {
        return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
    }

    [[nodiscard]] static bool ascii_iequals(std::string_view a,
                                             std::string_view b) noexcept
    {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (lower(static_cast<unsigned char>(a[i])) !=
                lower(static_cast<unsigned char>(b[i])))
                return false;
        return true;
    }

    template <std::size_t, std::size_t, std::size_t>
    friend struct ParseResult;
};

template <std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 32 * 1024,
          std::size_t MaxBodyBytes = 8 * 1024 * 1024>
struct ParseResult
{
    ParseStatus status{ParseStatus::need_more};
    RequestView<MaxHeaders, MaxHeaderBytes, MaxBodyBytes> request{};
};

namespace detail
{
[[nodiscard]] inline constexpr bool is_token_char(unsigned char c) noexcept
{
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
        (c >= 'a' && c <= 'z'))
        return true;
    switch (c)
    {
        case '!': case '#': case '$': case '%': case '&': case '\'': case '*':
        case '+': case '-': case '.': case '^': case '_': case '`': case '|':
        case '~':
            return true;
        default:
            return false;
    }
}

[[nodiscard]] inline bool valid_token(std::string_view value) noexcept
{
    if (value.empty())
        return false;
    for (const unsigned char c : value)
        if (!is_token_char(c))
            return false;
    return true;
}

[[nodiscard]] inline bool valid_field_value(std::string_view value) noexcept
{
    for (const unsigned char c : value)
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            return false;
    return true;
}

[[nodiscard]] inline bool iequals(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        const auto lower = [](unsigned char c) {
            return c >= 'A' && c <= 'Z'
                       ? static_cast<unsigned char>(c + ('a' - 'A'))
                       : c;
        };
        if (lower(static_cast<unsigned char>(a[i])) !=
            lower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

[[nodiscard]] inline std::string_view trim_ows(std::string_view value) noexcept
{
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
        value.remove_suffix(1);
    return value;
}

[[nodiscard]] inline bool parse_decimal(std::string_view value,
                                        std::size_t &result) noexcept
{
    if (value.empty())
        return false;
    std::size_t parsed = 0;
    for (const char c : value)
    {
        if (c < '0' || c > '9')
            return false;
        const std::size_t digit = static_cast<std::size_t>(c - '0');
        if (parsed > (std::numeric_limits<std::size_t>::max() - digit) / 10)
            return false;
        parsed = parsed * 10 + digit;
    }
    result = parsed;
    return true;
}
} // namespace detail

// Parses one complete HTTP/1.x request from a caller-owned input buffer.
// All returned fields are string_views into that buffer: no heap allocation,
// copying, or mutation occurs. The caller must retain the input storage while
// using the returned RequestView. Chunked requests are returned with status
// chunked_body so the bounded per-connection decoder can consume their body.
template <std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 32 * 1024,
          std::size_t MaxBodyBytes = 8 * 1024 * 1024>
[[nodiscard]] inline ParseResult<MaxHeaders, MaxHeaderBytes, MaxBodyBytes>
parse_request(std::string_view input) noexcept
{
    using Result = ParseResult<MaxHeaders, MaxHeaderBytes, MaxBodyBytes>;
    using Request = RequestView<MaxHeaders, MaxHeaderBytes, MaxBodyBytes>;

    Result result;
    const std::size_t header_end = input.find("\r\n\r\n");
    if (header_end == std::string_view::npos)
    {
        result.status = input.size() > MaxHeaderBytes
                            ? ParseStatus::header_too_large
                            : ParseStatus::need_more;
        return result;
    }

    const std::size_t header_size = header_end + 4;
    if (header_size > MaxHeaderBytes)
    {
        result.status = ParseStatus::header_too_large;
        return result;
    }

    Request request;
    const std::size_t first_line_end = input.find("\r\n");
    if (first_line_end == std::string_view::npos || first_line_end > header_end)
    {
        result.status = ParseStatus::malformed;
        return result;
    }

    const std::string_view request_line = input.substr(0, first_line_end);
    const std::size_t first_space = request_line.find(' ');
    const std::size_t second_space =
        first_space == std::string_view::npos
            ? std::string_view::npos
            : request_line.find(' ', first_space + 1);
    if (first_space == std::string_view::npos || second_space == std::string_view::npos ||
        first_space == 0 || second_space == first_space + 1 ||
        request_line.find(' ', second_space + 1) != std::string_view::npos)
    {
        result.status = ParseStatus::malformed;
        return result;
    }

    request.method = request_line.substr(0, first_space);
    request.target = request_line.substr(first_space + 1, second_space - first_space - 1);
    request.version = request_line.substr(second_space + 1);
    bool target_valid = !request.target.empty();
    for (const unsigned char c : request.target)
        if (c <= 0x20 || c == 0x7f)
            target_valid = false;
    if (!detail::valid_token(request.method) || !target_valid ||
        (request.version != "HTTP/1.0" && request.version != "HTTP/1.1"))
    {
        result.status = ParseStatus::malformed;
        return result;
    }

    bool content_length_seen = false;
    bool transfer_encoding_seen = false;
    bool host_seen = false;
    std::size_t content_length = 0;
    std::size_t cursor = first_line_end + 2;
    while (cursor < header_end)
    {
        const std::size_t line_end = input.find("\r\n", cursor);
        if (line_end == std::string_view::npos || line_end > header_end ||
            line_end == cursor)
        {
            result.status = ParseStatus::malformed;
            return result;
        }

        const std::string_view line = input.substr(cursor, line_end - cursor);
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0 ||
            !detail::valid_token(line.substr(0, colon)))
        {
            result.status = ParseStatus::malformed;
            return result;
        }
        if (request.header_count == MaxHeaders)
        {
            result.status = ParseStatus::too_many_headers;
            return result;
        }

        const std::string_view name = line.substr(0, colon);
        const std::string_view value = detail::trim_ows(line.substr(colon + 1));
        if (!detail::valid_field_value(value))
        {
            result.status = ParseStatus::malformed;
            return result;
        }

        if (detail::iequals(name, "content-length"))
        {
            if (content_length_seen || transfer_encoding_seen ||
                !detail::parse_decimal(value, content_length))
            {
                result.status = ParseStatus::malformed;
                return result;
            }
            content_length_seen = true;
        }
        else if (detail::iequals(name, "transfer-encoding"))
        {
            if (transfer_encoding_seen || content_length_seen)
            {
                result.status = ParseStatus::malformed;
                return result;
            }
            if (!detail::iequals(value, "chunked"))
            {
                result.status = ParseStatus::unsupported_transfer_encoding;
                return result;
            }
            transfer_encoding_seen = true;
        }
        else if (detail::iequals(name, "host"))
        {
            if (host_seen || value.empty())
            {
                result.status = ParseStatus::malformed;
                return result;
            }
            host_seen = true;
        }

        request.headers[request.header_count++] = {name, value};
        cursor = line_end + 2;
    }

    if (request.version == "HTTP/1.1" && !host_seen)
    {
        result.status = ParseStatus::malformed;
        return result;
    }
    if (transfer_encoding_seen)
    {
        request.consumed_bytes = header_size;
        result.request = request;
        result.status = ParseStatus::chunked_body;
        return result;
    }
    if (content_length > MaxBodyBytes)
    {
        result.status = ParseStatus::body_too_large;
        return result;
    }
    if (content_length > input.size() - header_size)
    {
        result.status = ParseStatus::need_more;
        return result;
    }

    request.body = input.substr(header_size, content_length);
    request.consumed_bytes = header_size + content_length;
    result.request = request;
    result.status = ParseStatus::complete;
    return result;
}

} // namespace drogonx::http
