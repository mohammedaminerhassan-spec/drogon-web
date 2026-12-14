#pragma once
#include <array>
#include <cstddef>
#include <span>
#include <string_view>

namespace drogonx::http {
struct ResponseHeaderView { std::string_view name; std::string_view value; };
enum class WriteStatus { complete, invalid_status, invalid_header, unsupported_framing, output_too_small };

// Writes one complete HTTP/1.x response into caller-owned storage.
// No heap allocation is performed. Content-Length is derived from body.size().
class ResponseWriter final {
public:
    explicit ResponseWriter(std::span<char> output) noexcept : output_(output) {}

    [[nodiscard]] WriteStatus write(unsigned status, std::string_view reason,
        std::span<const ResponseHeaderView> headers, std::string_view body, bool keep_alive = true) noexcept {
        size_ = 0;
        if (status < 100 || status > 599 || !safe_text(reason))
            return WriteStatus::invalid_status;
        if (!append("HTTP/1.1 ") || !append_decimal(status) || !append(" ") ||
            !append(reason) || !append("\r\n"))
            return WriteStatus::output_too_small;

        for (const auto &header : headers) {
            if (!valid_name(header.name) || !safe_text(header.value))
                return WriteStatus::invalid_header;
            if (iequals(header.name, "content-length") ||
                iequals(header.name, "transfer-encoding") ||
                iequals(header.name, "connection"))
                return WriteStatus::unsupported_framing;
            if (!append(header.name) || !append(": ") || !append(header.value) ||
                !append("\r\n"))
                return WriteStatus::output_too_small;
        }
        if (!append("Content-Length: ") || !append_decimal(body.size()) ||
            !append(keep_alive ? "\r\nConnection: keep-alive\r\n\r\n" : "\r\nConnection: close\r\n\r\n") || !append(body))
            return WriteStatus::output_too_small;
        return WriteStatus::complete;
    }

    [[nodiscard]] std::span<const char> bytes() const noexcept { return {output_.data(), size_}; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

private:
    [[nodiscard]] bool append(std::string_view value) noexcept {
        if (value.size() > output_.size() - size_) return false;
        for (const char c : value) output_[size_++] = c;
        return true;
    }
    [[nodiscard]] bool append_decimal(std::size_t value) noexcept {
        std::array<char, 3 * sizeof(std::size_t) + 1> digits{};
        std::size_t count = 0;
        do { digits[count++] = static_cast<char>('0' + value % 10); value /= 10; }
        while (value != 0);
        if (count > output_.size() - size_) return false;
        while (count != 0) output_[size_++] = digits[--count];
        return true;
    }
    [[nodiscard]] static constexpr bool token_char(unsigned char c) noexcept {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z')) return true;
        switch (c) {
            case '!': case '#': case '$': case '%': case '&': case '\'': case '*':
            case '+': case '-': case '.': case '^': case '_': case 96: case '|':
            case '~': return true;
            default: return false;
        }
    }
    [[nodiscard]] static bool valid_name(std::string_view name) noexcept {
        if (name.empty()) return false;
        for (const unsigned char c : name) if (!token_char(c)) return false;
        return true;
    }
    [[nodiscard]] static bool safe_text(std::string_view value) noexcept {
        for (const unsigned char c : value)
            if (c == '\r' || c == '\n' || c == 0 || c == 0x7f) return false;
        return true;
    }
    [[nodiscard]] static bool iequals(std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            const auto lower = [](unsigned char c) {
                return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + 32) : c;
            };
            if (lower(static_cast<unsigned char>(a[i])) !=
                lower(static_cast<unsigned char>(b[i]))) return false;
        }
        return true;
    }
    std::span<char> output_;
    std::size_t size_{0};
};
} // namespace drogonx::http
