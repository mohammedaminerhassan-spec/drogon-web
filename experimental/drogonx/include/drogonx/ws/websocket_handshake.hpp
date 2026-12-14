#pragma once

#if defined(DROGONX_HAS_OPENSSL)

#include <array>
#include <cstddef>
#include <span>
#include <string_view>

#include <openssl/evp.h>

#include <drogonx/http/request_parser.hpp>

namespace drogonx::ws {

[[nodiscard]] inline std::string_view trim_ows(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
        value.remove_suffix(1);
    return value;
}

[[nodiscard]] inline bool ascii_iequals(std::string_view left,
                                        std::string_view right) noexcept {
    if (left.size() != right.size())
        return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        unsigned char a = static_cast<unsigned char>(left[i]);
        unsigned char b = static_cast<unsigned char>(right[i]);
        if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a + 32);
        if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + 32);
        if (a != b)
            return false;
    }
    return true;
}

[[nodiscard]] inline bool contains_token(std::string_view value,
                                         std::string_view wanted) noexcept {
    while (!value.empty()) {
        const std::size_t comma = value.find(',');
        const std::string_view token = trim_ows(value.substr(
            0, comma == std::string_view::npos ? value.size() : comma));
        if (ascii_iequals(token, wanted))
            return true;
        if (comma == std::string_view::npos)
            break;
        value.remove_prefix(comma + 1);
    }
    return false;
}

[[nodiscard]] inline bool valid_websocket_key(std::string_view key) noexcept {
    if (key.size() != 24 || key[22] != '=' || key[23] != '=')
        return false;

    for (std::size_t i = 0; i < 22; ++i) {
        const unsigned char c = static_cast<unsigned char>(key[i]);
        const bool valid = (c >= 'A' && c <= 'Z') ||
                           (c >= 'a' && c <= 'z') ||
                           (c >= '0' && c <= '9') ||
                           c == '+' || c == '/';
        if (!valid)
            return false;
    }

    std::array<unsigned char, 24> decoded{};
    const int decoded_size = EVP_DecodeBlock(
        decoded.data(), reinterpret_cast<const unsigned char *>(key.data()),
        static_cast<int>(key.size()));
    if (decoded_size != 18)
        return false;

    std::array<char, 25> canonical{};
    const int encoded_size = EVP_EncodeBlock(
        reinterpret_cast<unsigned char *>(canonical.data()), decoded.data(), 16);
    return encoded_size == 24 &&
           std::string_view{canonical.data(), 24} == key;
}

template <typename Output>
inline void copy_into(Output &output, std::size_t offset,
                      std::string_view value) noexcept {
    for (std::size_t i = 0; i < value.size(); ++i)
        output[offset + i] = value[i];
}

enum class HandshakeStatus {
    accepted,
    invalid_method,
    invalid_version,
    invalid_upgrade,
    invalid_connection,
    invalid_websocket_version,
    duplicate_required_header,
    invalid_key,
    crypto_error,
    output_too_small
};

struct HandshakeResult {
    HandshakeStatus status{HandshakeStatus::invalid_upgrade};
    std::size_t response_bytes{0};
    std::array<char, 29> accept_value{};
};

// RFC 6455 HTTP/1.1 opening handshake. The server validates the mandatory
// fields, rejects duplicate singleton security headers, computes the SHA-1/Base64
// accept value, and writes a complete 101 response to caller-owned storage.
// Subprotocol and extension negotiation are left to the application.
template <std::size_t MaxHeaders, std::size_t MaxHeaderBytes,
          std::size_t MaxBodyBytes>
[[nodiscard]] inline HandshakeResult write_websocket_handshake(
    const http::RequestView<MaxHeaders, MaxHeaderBytes, MaxBodyBytes> &request,
    std::span<char> output) noexcept {
    HandshakeResult result;

    if (request.method != "GET") {
        result.status = HandshakeStatus::invalid_method;
        return result;
    }
    if (request.version != "HTTP/1.1") {
        result.status = HandshakeStatus::invalid_version;
        return result;
    }
    if (!request.body.empty()) {
        result.status = HandshakeStatus::invalid_upgrade;
        return result;
    }

    std::string_view websocket_key;
    std::string_view websocket_version;
    std::string_view upgrade;
    unsigned key_count = 0;
    unsigned version_count = 0;
    unsigned upgrade_count = 0;
    bool has_connection_upgrade = false;

    for (std::size_t i = 0; i < request.header_count; ++i) {
        const auto name = request.headers[i].name;
        const auto value = request.headers[i].value;
        if (ascii_iequals(name, "sec-websocket-key")) {
            websocket_key = value;
            ++key_count;
        } else if (ascii_iequals(name, "sec-websocket-version")) {
            websocket_version = value;
            ++version_count;
        } else if (ascii_iequals(name, "upgrade")) {
            upgrade = value;
            ++upgrade_count;
        } else if (ascii_iequals(name, "connection") &&
                   contains_token(value, "upgrade")) {
            has_connection_upgrade = true;
        }
    }

    if (key_count > 1 || version_count > 1 || upgrade_count > 1) {
        result.status = HandshakeStatus::duplicate_required_header;
        return result;
    }
    if (upgrade_count != 1 || !ascii_iequals(upgrade, "websocket")) {
        result.status = HandshakeStatus::invalid_upgrade;
        return result;
    }
    if (!has_connection_upgrade) {
        result.status = HandshakeStatus::invalid_connection;
        return result;
    }
    if (version_count != 1 || websocket_version != "13") {
        result.status = HandshakeStatus::invalid_websocket_version;
        return result;
    }
    if (key_count != 1 || !valid_websocket_key(websocket_key)) {
        result.status = HandshakeStatus::invalid_key;
        return result;
    }

    constexpr std::string_view guid =
        "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::array<char, 64> source{};
    copy_into(source, 0, websocket_key);
    copy_into(source, websocket_key.size(), guid);

    std::array<unsigned char, 20> digest{};
    unsigned digest_size = 0;
    if (EVP_Digest(source.data(), websocket_key.size() + guid.size(),
                   digest.data(), &digest_size, EVP_sha1(), nullptr) != 1 ||
        digest_size != digest.size()) {
        result.status = HandshakeStatus::crypto_error;
        return result;
    }

    const int encoded = EVP_EncodeBlock(
        reinterpret_cast<unsigned char *>(result.accept_value.data()),
        digest.data(), static_cast<int>(digest.size()));
    if (encoded != 28) {
        result.status = HandshakeStatus::crypto_error;
        return result;
    }

    constexpr std::string_view prefix =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: ";
    constexpr std::string_view suffix = "\r\n\r\n";
    constexpr std::size_t total = prefix.size() + 28 + suffix.size();
    if (output.size() < total) {
        result.status = HandshakeStatus::output_too_small;
        return result;
    }

    std::size_t cursor = 0;
    copy_into(output, cursor, prefix);
    cursor += prefix.size();
    copy_into(output, cursor,
              std::string_view{result.accept_value.data(), 28});
    cursor += 28;
    copy_into(output, cursor, suffix);
    cursor += suffix.size();

    result.status = HandshakeStatus::accepted;
    result.response_bytes = cursor;
    return result;
}

} // namespace drogonx::ws
#endif // DROGONX_HAS_OPENSSL
