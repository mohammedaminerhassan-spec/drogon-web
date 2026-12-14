#pragma once

#include <drogonx/http/request_parser.hpp>

#include <array>
#include <cstddef>
#include <span>
#include <string_view>

namespace drogonx::http {
enum class RequestWriteStatus {
    complete, invalid_method, invalid_target, invalid_host,
    invalid_header, unsupported_framing, output_too_small
};

// Fixed-buffer HTTP/1.1 request serializer. Host and Content-Length are generated
// by this class, so callers cannot accidentally create conflicting framing fields.
class RequestWriter final {
public:
    explicit RequestWriter(std::span<char> output) noexcept : output_(output) {}

    [[nodiscard]] RequestWriteStatus write(
        std::string_view method, std::string_view target, std::string_view host,
        std::span<const HeaderView> headers, std::string_view body,
        bool keep_alive = true) noexcept {
        size_ = 0;
        if (!detail::valid_token(method))
            return RequestWriteStatus::invalid_method;
        if (target.empty())
            return RequestWriteStatus::invalid_target;
        for (const unsigned char c : target)
            if (c <= 0x20 || c == 0x7f)
                return RequestWriteStatus::invalid_target;
        if (host.empty() || !safe_text(host))
            return RequestWriteStatus::invalid_host;
        for (const unsigned char c : host)
            if (c <= 0x20 || c == 0x7f)
                return RequestWriteStatus::invalid_host;

        if (!append(method) || !append(" ") || !append(target) ||
            !append(" HTTP/1.1\r\nHost: ") || !append(host) || !append("\r\n"))
            return RequestWriteStatus::output_too_small;

        for (const auto &header : headers) {
            if (!detail::valid_token(header.name) || !safe_text(header.value))
                return RequestWriteStatus::invalid_header;
            if (detail::iequals(header.name, "host") ||
                detail::iequals(header.name, "content-length") ||
                detail::iequals(header.name, "transfer-encoding") ||
                detail::iequals(header.name, "connection"))
                return RequestWriteStatus::unsupported_framing;
            if (!append(header.name) || !append(": ") || !append(header.value) ||
                !append("\r\n"))
                return RequestWriteStatus::output_too_small;
        }

        if (!append("Content-Length: ") || !append_decimal(body.size()) ||
            !append(keep_alive ? "\r\nConnection: keep-alive\r\n\r\n"
                               : "\r\nConnection: close\r\n\r\n") ||
            !append(body))
            return RequestWriteStatus::output_too_small;
        return RequestWriteStatus::complete;
    }

    [[nodiscard]] std::span<const char> bytes() const noexcept {
        return {output_.data(), size_};
    }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

private:
    [[nodiscard]] bool append(std::string_view text) noexcept {
        if (text.size() > output_.size() - size_) return false;
        for (const char c : text) output_[size_++] = c;
        return true;
    }
    [[nodiscard]] bool append_decimal(std::size_t value) noexcept {
        std::array<char, 3 * sizeof(std::size_t) + 1> digits{};
        std::size_t count = 0;
        do {
            digits[count++] = static_cast<char>('0' + value % 10);
            value /= 10;
        } while (value != 0);
        if (count > output_.size() - size_) return false;
        while (count != 0) output_[size_++] = digits[--count];
        return true;
    }
    [[nodiscard]] static bool safe_text(std::string_view value) noexcept {
        for (const unsigned char c : value)
            if ((c < 0x20 && c != '\t') || c == 0x7f)
                return false;
        return true;
    }

    std::span<char> output_;
    std::size_t size_{0};
};
} // namespace drogonx::http
