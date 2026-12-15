#pragma once
#include <drogonx/http/request_parser.hpp>
#include <drogonx/http/chunked_decoder.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <span>
#include <string_view>

namespace drogonx::http {
enum class ConnectionStatus {
    need_more, request_ready, input_full, malformed, body_too_large,
    headers_too_large, too_many_headers, response_pending, response_complete
};

// Bounded HTTP/1 connection state. It owns fixed request/response buffers and
// copies at most the configured capacity. It handles Content-Length requests,
// pipelined request boundaries and partial non-blocking writes. Socket I/O,
// timeouts, chunked decoding and connection policy remain transport responsibilities.
template <std::size_t RxCapacity = 64 * 1024,
          std::size_t TxCapacity = 64 * 1024,
          std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 16 * 1024>
class Http1Connection final {
    static_assert(RxCapacity > MaxHeaderBytes, "receive buffer must fit headers");
    static constexpr std::size_t max_body = RxCapacity - MaxHeaderBytes;
    using Parse = ParseResult<MaxHeaders, MaxHeaderBytes, max_body>;
public:
    [[nodiscard]] ConnectionStatus feed(std::span<const char> input) noexcept {
        if (input.size() > RxCapacity - rx_size_)
            return ConnectionStatus::input_full;
        if (!input.empty()) {
            std::memcpy(rx_.data() + rx_size_, input.data(), input.size());
            rx_size_ += input.size();
        }
        if (response_pending_) return ConnectionStatus::response_pending;
        return parse_current();
    }

    [[nodiscard]] const RequestView<MaxHeaders, MaxHeaderBytes, max_body> *request() const noexcept {
        return parse_.status == ParseStatus::complete ? &parse_.request : nullptr;
    }

    [[nodiscard]] bool begin_response(std::span<const char> response) noexcept {
        if (response_pending_ || parse_.status != ParseStatus::complete ||
            response.size() > TxCapacity)
            return false;
        if (!response.empty())
            std::memcpy(tx_.data(), response.data(), response.size());
        tx_size_ = response.size();
        tx_offset_ = 0;
        response_pending_ = true;
        return true;
    }

    [[nodiscard]] std::span<const char> pending_output() const noexcept {
        if (!response_pending_) return {};
        return {tx_.data() + tx_offset_, tx_size_ - tx_offset_};
    }

    [[nodiscard]] bool consume_output(std::size_t bytes) noexcept {
        if (!response_pending_ || bytes > tx_size_ - tx_offset_)
            return false;
        tx_offset_ += bytes;
        return tx_offset_ == tx_size_;
    }

    // Call after every response byte has been accepted by the socket.
    [[nodiscard]] ConnectionStatus complete_response() noexcept {
        if (!response_pending_ || tx_offset_ != tx_size_)
            return ConnectionStatus::response_pending;
        const std::size_t consumed = parse_.request.consumed_bytes;
        if (consumed > rx_size_) return ConnectionStatus::malformed;
        const std::size_t remaining = rx_size_ - consumed;
        if (remaining != 0)
            std::memmove(rx_.data(), rx_.data() + consumed, remaining);
        rx_size_ = remaining;
        tx_size_ = tx_offset_ = 0;
        response_pending_ = false;
        parse_ = {};
        return parse_current();
    }

    [[nodiscard]] std::size_t buffered_input() const noexcept { return rx_size_; }
    [[nodiscard]] std::size_t pending_output_bytes() const noexcept {
        return response_pending_ ? tx_size_ - tx_offset_ : 0;
    }
    [[nodiscard]] bool response_pending() const noexcept { return response_pending_; }
    // Light reset for slot reuse: clears sizes/flags and the parse
    // result only. The fixed rx_/tx_/decoded_body_ arrays are left
    // untouched (their stale bytes are never read beyond the sizes
    // tracked here), avoiding a full-array zero-fill of up to
    // ~180KB per accept/close that whole-object assignment caused.
    void reset() noexcept {
        rx_size_ = 0;
        tx_size_ = 0;
        tx_offset_ = 0;
        response_pending_ = false;
        parse_ = {};
    }
    [[nodiscard]] static constexpr std::size_t receive_capacity() noexcept { return RxCapacity; }
    [[nodiscard]] static constexpr std::size_t transmit_capacity() noexcept { return TxCapacity; }

private:
    [[nodiscard]] ConnectionStatus parse_current() noexcept {
        parse_ = parse_request<MaxHeaders, MaxHeaderBytes, max_body>(
            std::string_view{rx_.data(), rx_size_});
        switch (parse_.status) {
            case ParseStatus::complete: return ConnectionStatus::request_ready;
            case ParseStatus::need_more: return ConnectionStatus::need_more;
            case ParseStatus::header_too_large: return ConnectionStatus::headers_too_large;
            case ParseStatus::too_many_headers: return ConnectionStatus::too_many_headers;
            case ParseStatus::body_too_large: return ConnectionStatus::body_too_large;
            case ParseStatus::chunked_body: return decode_chunked_body();
            case ParseStatus::malformed:
            case ParseStatus::unsupported_transfer_encoding:
                return ConnectionStatus::malformed;
        }
        return ConnectionStatus::malformed;
    }

    [[nodiscard]] ConnectionStatus decode_chunked_body() noexcept {
        const std::size_t body_offset = parse_.request.consumed_bytes;
        if (body_offset > rx_size_)
            return ConnectionStatus::malformed;
        auto output = std::span<std::byte>{
            reinterpret_cast<std::byte *>(decoded_body_.data()), decoded_body_.size()};
        const auto decoded = decode_chunked(
            std::string_view{rx_.data() + body_offset, rx_size_ - body_offset},
            output, max_body);
        switch (decoded.status) {
            case ChunkedStatus::complete:
                parse_.request.body = std::string_view{
                    decoded_body_.data(), decoded.decoded_bytes};
                parse_.request.consumed_bytes = body_offset + decoded.consumed_bytes;
                parse_.status = ParseStatus::complete;
                return ConnectionStatus::request_ready;
            case ChunkedStatus::need_more:
                return ConnectionStatus::need_more;
            case ChunkedStatus::body_too_large:
                return ConnectionStatus::body_too_large;
            case ChunkedStatus::malformed:
            case ChunkedStatus::forbidden_trailer:
                return ConnectionStatus::malformed;
        }
        return ConnectionStatus::malformed;
    }

    std::array<char, RxCapacity> rx_{};
    std::array<char, TxCapacity> tx_{};
    std::array<char, max_body> decoded_body_{};
    std::size_t rx_size_{0};
    std::size_t tx_size_{0};
    std::size_t tx_offset_{0};
    bool response_pending_{false};
    Parse parse_{};
};
} // namespace drogonx::http
