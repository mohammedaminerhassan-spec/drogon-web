#pragma once

#include <drogonx/http/request_parser.hpp>

#include <cstddef>
#include <limits>
#include <string_view>

namespace drogonx::http {

enum class ResponseParseStatus {
    complete,
    need_more,
    malformed,
    header_too_large,
    too_many_headers,
    body_too_large,
    chunked_body,
    unsupported_transfer_encoding
};

template <std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 32 * 1024,
          std::size_t MaxBodyBytes = 8 * 1024 * 1024>
struct ResponseView {
    std::string_view version;
    unsigned status_code{0};
    std::string_view reason;
    std::array<HeaderView, MaxHeaders> headers{};
    std::size_t header_count{0};
    std::string_view body;
    std::size_t consumed_bytes{0};

    [[nodiscard]] std::string_view header(std::string_view key) const noexcept {
        for (std::size_t i = 0; i < header_count; ++i)
            if (detail::iequals(headers[i].name, key))
                return headers[i].value;
        return {};
    }
};

template <std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 32 * 1024,
          std::size_t MaxBodyBytes = 8 * 1024 * 1024>
struct ResponseParseResult {
    ResponseParseStatus status{ResponseParseStatus::need_more};
    ResponseView<MaxHeaders, MaxHeaderBytes, MaxBodyBytes> response{};
};

// Parses a single HTTP/1.x response. Content-Length responses preserve pipelined
// bytes. Close-delimited responses are complete only once eof=true. For HEAD
// requests, pass response_to_head=true so representation Content-Length is not
// mistaken for a response body. Chunked transfer coding is returned as chunked_body for bounded decoding.
template <std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 32 * 1024,
          std::size_t MaxBodyBytes = 8 * 1024 * 1024>
[[nodiscard]] inline ResponseParseResult<MaxHeaders, MaxHeaderBytes, MaxBodyBytes>
parse_response(std::string_view input, bool response_to_head = false,
               bool eof = false) noexcept {
    using Result = ResponseParseResult<MaxHeaders, MaxHeaderBytes, MaxBodyBytes>;
    using View = ResponseView<MaxHeaders, MaxHeaderBytes, MaxBodyBytes>;
    Result result;

    const std::size_t header_end = input.find("\r\n\r\n");
    if (header_end == std::string_view::npos) {
        result.status = input.size() > MaxHeaderBytes
                            ? ResponseParseStatus::header_too_large
                            : (eof ? ResponseParseStatus::malformed
                                   : ResponseParseStatus::need_more);
        return result;
    }
    const std::size_t header_size = header_end + 4;
    if (header_size > MaxHeaderBytes) {
        result.status = ResponseParseStatus::header_too_large;
        return result;
    }

    const std::size_t line_end = input.find("\r\n");
    if (line_end == std::string_view::npos || line_end > header_end) {
        result.status = ResponseParseStatus::malformed;
        return result;
    }
    const std::string_view status_line = input.substr(0, line_end);
    if (status_line.size() < 13 ||
        (status_line.substr(0, 8) != "HTTP/1.0" &&
         status_line.substr(0, 8) != "HTTP/1.1") ||
        status_line[8] != ' ' || status_line[12] != ' ') {
        result.status = ResponseParseStatus::malformed;
        return result;
    }

    unsigned status_code = 0;
    for (std::size_t i = 9; i < 12; ++i) {
        const char c = status_line[i];
        if (c < '0' || c > '9') {
            result.status = ResponseParseStatus::malformed;
            return result;
        }
        status_code = status_code * 10 + static_cast<unsigned>(c - '0');
    }
    if (status_code < 100 || status_code > 599) {
        result.status = ResponseParseStatus::malformed;
        return result;
    }

    View response;
    response.version = status_line.substr(0, 8);
    response.status_code = status_code;
    response.reason = status_line.substr(13);
    if (!detail::valid_field_value(response.reason)) {
        result.status = ResponseParseStatus::malformed;
        return result;
    }

    bool content_length_seen = false;
    bool transfer_encoding_seen = false;
    std::size_t content_length = 0;
    std::size_t cursor = line_end + 2;
    while (cursor < header_end) {
        const std::size_t field_end = input.find("\r\n", cursor);
        if (field_end == std::string_view::npos || field_end > header_end ||
            field_end == cursor) {
            result.status = ResponseParseStatus::malformed;
            return result;
        }
        const auto field = input.substr(cursor, field_end - cursor);
        const std::size_t colon = field.find(':');
        if (colon == std::string_view::npos || colon == 0 ||
            !detail::valid_token(field.substr(0, colon))) {
            result.status = ResponseParseStatus::malformed;
            return result;
        }
        if (response.header_count == MaxHeaders) {
            result.status = ResponseParseStatus::too_many_headers;
            return result;
        }

        const auto name = field.substr(0, colon);
        const auto value = detail::trim_ows(field.substr(colon + 1));
        if (!detail::valid_field_value(value)) {
            result.status = ResponseParseStatus::malformed;
            return result;
        }
        if (detail::iequals(name, "content-length")) {
            if (content_length_seen || transfer_encoding_seen ||
                !detail::parse_decimal(value, content_length)) {
                result.status = ResponseParseStatus::malformed;
                return result;
            }
            content_length_seen = true;
        } else if (detail::iequals(name, "transfer-encoding")) {
            if (transfer_encoding_seen || content_length_seen) {
                result.status = ResponseParseStatus::malformed;
                return result;
            }
            if (!detail::iequals(value, "chunked")) {
                result.status = ResponseParseStatus::unsupported_transfer_encoding;
                return result;
            }
            transfer_encoding_seen = true;
        }
        response.headers[response.header_count++] = {name, value};
        cursor = field_end + 2;
    }

    const bool informational = status_code >= 100 && status_code < 200;
    const bool no_content = status_code == 204;
    const bool not_modified = status_code == 304;
    const bool no_body = response_to_head || informational || no_content || not_modified;
    if ((informational || no_content) &&
        (content_length_seen || transfer_encoding_seen)) {
        result.status = ResponseParseStatus::malformed;
        return result;
    }
    if (no_body) {
        response.consumed_bytes = header_size;
        result.response = response;
        result.status = ResponseParseStatus::complete;
        return result;
    }
    if (transfer_encoding_seen) {
        response.consumed_bytes = header_size;
        result.response = response;
        result.status = ResponseParseStatus::chunked_body;
        return result;
    }


    if (content_length_seen) {
        if (content_length > MaxBodyBytes) {
            result.status = ResponseParseStatus::body_too_large;
            return result;
        }
        const std::size_t available = input.size() - header_size;
        if (content_length > available) {
            result.status = eof ? ResponseParseStatus::malformed
                                : ResponseParseStatus::need_more;
            return result;
        }
        response.body = input.substr(header_size, content_length);
        response.consumed_bytes = header_size + content_length;
    } else {
        const std::size_t body_size = input.size() - header_size;
        if (!eof) {
            result.status = ResponseParseStatus::need_more;
            return result;
        }
        if (body_size > MaxBodyBytes) {
            result.status = ResponseParseStatus::body_too_large;
            return result;
        }
        response.body = input.substr(header_size);
        response.consumed_bytes = input.size();
    }

    result.response = response;
    result.status = ResponseParseStatus::complete;
    return result;
}

} // namespace drogonx::http
