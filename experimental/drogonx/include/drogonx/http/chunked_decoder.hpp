#pragma once
#include <cstddef>
#include <limits>
#include <span>
#include <string_view>

namespace drogonx::http {
enum class ChunkedStatus { complete, need_more, malformed, body_too_large, forbidden_trailer };
struct ChunkedResult {
    ChunkedStatus status{ChunkedStatus::need_more};
    std::size_t decoded_bytes{0};
    std::size_t consumed_bytes{0};
};

namespace detail {
[[nodiscard]] inline int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + c - 'a';
    if (c >= 'A' && c <= 'F') return 10 + c - 'A';
    return -1;
}
[[nodiscard]] inline bool valid_trailer_name(std::string_view name) noexcept {
    if (name.empty()) return false;
    for (const unsigned char c : name) {
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                           (c >= 'A' && c <= 'Z');
        if (!alnum && c != '!' && c != '#' && c != '$' && c != '%' && c != '&' &&
            c != '\'' && c != '*' && c != '+' && c != '-' && c != '.' &&
            c != '^' && c != '_' && c != 96 && c != '|' && c != '~') return false;
    }
    return true;
}
[[nodiscard]] inline bool forbidden_trailer(std::string_view name) noexcept {
    constexpr std::string_view forbidden[] = {"content-length", "transfer-encoding", "host", "trailer"};
    for (const auto key : forbidden) {
        if (name.size() != key.size()) continue;
        bool equal = true;
        for (std::size_t i = 0; i < name.size(); ++i) {
            unsigned char c = static_cast<unsigned char>(name[i]);
            if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + 32);
            if (c != static_cast<unsigned char>(key[i])) { equal = false; break; }
        }
        if (equal) return true;
    }
    return false;
}
} // namespace detail

// Decodes a complete chunked body to bounded caller storage. Input may contain
// pipelined bytes after the terminal trailer block; consumed_bytes marks its end.
// On need_more, call again with the full accumulated body input.
[[nodiscard]] inline ChunkedResult decode_chunked(std::string_view input,
    std::span<std::byte> output, std::size_t max_body_bytes) noexcept {
    std::size_t cursor = 0;
    std::size_t written = 0;
    for (;;) {
        const std::size_t line_end = input.find("\r\n", cursor);
        if (line_end == std::string_view::npos) return {ChunkedStatus::need_more, written, 0};
        const auto line = input.substr(cursor, line_end - cursor);
        const std::size_t extension = line.find(';');
        const auto size_text = line.substr(0, extension);
        if (size_text.empty()) return {ChunkedStatus::malformed, written, 0};

        std::size_t chunk_size = 0;
        for (const char c : size_text) {
            const int digit = detail::hex_value(c);
            if (digit < 0 || chunk_size >
                (std::numeric_limits<std::size_t>::max() - static_cast<std::size_t>(digit)) / 16)
                return {ChunkedStatus::malformed, written, 0};
            chunk_size = chunk_size * 16 + static_cast<std::size_t>(digit);
        }
        if (extension != std::string_view::npos)
            for (const unsigned char c : line.substr(extension + 1))
                if (c < 0x20 || c == 0x7f) return {ChunkedStatus::malformed, written, 0};
        cursor = line_end + 2;

        if (chunk_size == 0) {
            for (;;) {
                const std::size_t trailer_end = input.find("\r\n", cursor);
                if (trailer_end == std::string_view::npos)
                    return {ChunkedStatus::need_more, written, 0};
                if (trailer_end == cursor)
                    return {ChunkedStatus::complete, written, trailer_end + 2};
                const auto trailer = input.substr(cursor, trailer_end - cursor);
                const std::size_t colon = trailer.find(':');
                if (colon == std::string_view::npos ||
                    !detail::valid_trailer_name(trailer.substr(0, colon)))
                    return {ChunkedStatus::malformed, written, 0};
                if (detail::forbidden_trailer(trailer.substr(0, colon)))
                    return {ChunkedStatus::forbidden_trailer, written, 0};
                for (const unsigned char c : trailer.substr(colon + 1))
                    if ((c < 0x20 && c != '\t') || c == 0x7f)
                        return {ChunkedStatus::malformed, written, 0};
                cursor = trailer_end + 2;
            }
        }
        if (written > max_body_bytes || chunk_size > max_body_bytes - written ||
            written > output.size() || chunk_size > output.size() - written)
            return {ChunkedStatus::body_too_large, written, 0};
        if (cursor > input.size() || chunk_size > input.size() - cursor ||
            input.size() - cursor - chunk_size < 2)
            return {ChunkedStatus::need_more, written, 0};
        for (std::size_t i = 0; i < chunk_size; ++i)
            output[written + i] = static_cast<std::byte>(static_cast<unsigned char>(input[cursor + i]));
        written += chunk_size;
        cursor += chunk_size;
        if (input[cursor] != '\r' || input[cursor + 1] != '\n')
            return {ChunkedStatus::malformed, written, 0};
        cursor += 2;
    }
}
} // namespace drogonx::http
