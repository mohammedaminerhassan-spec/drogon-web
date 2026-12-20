#pragma once

#if defined(DROGONX_HAS_OPENSSL)

#include <cstddef>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace drogonx::net {

enum class TlsRole { client, server };
enum class TlsStatus { complete, want_read, want_write, peer_closed, error };

struct TlsIoResult {
    TlsStatus status{TlsStatus::error};
    std::size_t bytes{0};
    int openssl_error{0};
};

class TlsSession;

class TlsContext final {
public:
    explicit TlsContext(TlsRole role, bool verify_peer = true)
        : role_(role), verify_peer_(verify_peer), context_(SSL_CTX_new(TLS_method())) {
        if (context_ == nullptr)
            throw_ssl_error("SSL_CTX_new");

        if (SSL_CTX_set_min_proto_version(context_, TLS1_2_VERSION) != 1) {
            SSL_CTX_free(context_);
            context_ = nullptr;
            throw_ssl_error("SSL_CTX_set_min_proto_version");
        }

        (void)SSL_CTX_set_options(context_, SSL_OP_NO_COMPRESSION |
                                            SSL_OP_NO_RENEGOTIATION);
        (void)SSL_CTX_set_mode(context_, SSL_MODE_ENABLE_PARTIAL_WRITE |
                                         SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

        if (role_ == TlsRole::client && verify_peer_) {
            SSL_CTX_set_verify(context_, SSL_VERIFY_PEER, nullptr);
            if (SSL_CTX_set_default_verify_paths(context_) != 1) {
                SSL_CTX_free(context_);
                context_ = nullptr;
                throw_ssl_error("SSL_CTX_set_default_verify_paths");
            }
        } else if (role_ == TlsRole::server && verify_peer_) {
            SSL_CTX_set_verify(context_,
                               SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                               nullptr);
        } else {
            SSL_CTX_set_verify(context_, SSL_VERIFY_NONE, nullptr);
        }
    }

    ~TlsContext() {
        if (context_ != nullptr)
            SSL_CTX_free(context_);
    }

    TlsContext(const TlsContext &) = delete;
    TlsContext &operator=(const TlsContext &) = delete;

    TlsContext(TlsContext &&other) noexcept
        : role_(other.role_), verify_peer_(other.verify_peer_),
          context_(std::exchange(other.context_, nullptr)) {}

    TlsContext &operator=(TlsContext &&other) noexcept {
        if (this != &other) {
            if (context_ != nullptr)
                SSL_CTX_free(context_);
            role_ = other.role_;
            verify_peer_ = other.verify_peer_;
            context_ = std::exchange(other.context_, nullptr);
        }
        return *this;
    }

    void set_server_identity(X509 *certificate, EVP_PKEY *private_key) {
        if (role_ != TlsRole::server)
            throw std::logic_error("server identity requires a server TLS context");
        if (certificate == nullptr || private_key == nullptr)
            throw std::invalid_argument("TLS certificate and private key are required");
        if (SSL_CTX_use_certificate(context_, certificate) != 1 ||
            SSL_CTX_use_PrivateKey(context_, private_key) != 1 ||
            SSL_CTX_check_private_key(context_) != 1)
            throw_ssl_error("install TLS server identity");
    }

    void add_trusted_certificate(X509 *certificate) {
        if (role_ != TlsRole::client || !verify_peer_)
            throw std::logic_error(
                "trusted certificates require a verifying client TLS context");
        if (certificate == nullptr)
            throw std::invalid_argument("trusted certificate is null");
        X509_STORE *store = SSL_CTX_get_cert_store(context_);
        if (store == nullptr || X509_STORE_add_cert(store, certificate) != 1)
            throw_ssl_error("add trusted TLS certificate");
    }

    [[nodiscard]] TlsRole role() const noexcept { return role_; }
    [[nodiscard]] bool verifies_peer() const noexcept { return verify_peer_; }
    [[nodiscard]] SSL_CTX *native_handle() const noexcept { return context_; }

private:
    [[noreturn]] static void throw_ssl_error(const char *operation) {
        const unsigned long code = ERR_get_error();
        char buffer[256]{};
        if (code != 0)
            ERR_error_string_n(code, buffer, sizeof(buffer));
        throw std::runtime_error(std::string{operation} + ": " +
            (code != 0 ? buffer : "OpenSSL failure"));
    }

    TlsRole role_;
    bool verify_peer_;
    SSL_CTX *context_{nullptr};

    friend class TlsSession;
};

class TlsSession final {
public:
    TlsSession(const TlsContext &context, int socket_fd,
               std::string_view peer_name = {})
        : role_(context.role_), verify_peer_(context.verify_peer_),
          ssl_(SSL_new(context.context_)) {
        if (ssl_ == nullptr)
            throw_ssl_error("SSL_new");
        if (SSL_set_fd(ssl_, socket_fd) != 1) {
            SSL_free(ssl_);
            ssl_ = nullptr;
            throw_ssl_error("SSL_set_fd");
        }

        if (role_ == TlsRole::client) {
            SSL_set_connect_state(ssl_);
            if (verify_peer_ && peer_name.empty()) {
                SSL_free(ssl_);
                ssl_ = nullptr;
                throw std::invalid_argument(
                    "peer name is required when TLS certificate verification is enabled");
            }
            if (!peer_name.empty()) {
                if (peer_name.find('\0') != std::string_view::npos) {
                    SSL_free(ssl_);
                    ssl_ = nullptr;
                    throw std::invalid_argument("TLS peer name contains NUL");
                }
                const std::string host{peer_name};
                ASN1_OCTET_STRING *ip_address = a2i_IPADDRESS(host.c_str());
                unsigned char ipv6_address[16] = {};
                // a2i_IPADDRESS parses IPv4 only; fall back to inet_pton so
                // IPv6 literals get IP-SAN verification instead of being
                // misrouted through the DNS hostname path.
                const bool ipv6_literal =
                    ip_address == nullptr &&
                    inet_pton(AF_INET6, host.c_str(), ipv6_address) == 1;
                if (ip_address != nullptr || ipv6_literal) {
                    if (verify_peer_) {
#if defined(OPENSSL_VERSION_NUMBER) && \
    (OPENSSL_VERSION_NUMBER >= 0x30200000L)
                        const auto ip_length =
                            ip_address != nullptr
                                ? ASN1_STRING_get_length(ip_address)
                                : 0;
#else
                        const auto ip_length =
                            ip_address != nullptr
                                ? ASN1_STRING_length(ip_address)
                                : 0;
#endif
                        const bool ip_set =
                            ip_address != nullptr
                                ? X509_VERIFY_PARAM_set1_ip(
                                      SSL_get0_param(ssl_),
                                      ASN1_STRING_get0_data(ip_address),
                                      static_cast<std::size_t>(ip_length)) == 1
                                : X509_VERIFY_PARAM_set1_ip(
                                      SSL_get0_param(ssl_), ipv6_address,
                                      sizeof(ipv6_address)) == 1;
                        if (!ip_set) {
                            if (ip_address != nullptr)
                                ASN1_OCTET_STRING_free(ip_address);
                            SSL_free(ssl_);
                            ssl_ = nullptr;
                            throw_ssl_error("configure TLS IP address verification");
                        }
                    }
                    if (ip_address != nullptr)
                        ASN1_OCTET_STRING_free(ip_address);
                } else {
                    ERR_clear_error();
                    if (SSL_set_tlsext_host_name(ssl_, host.c_str()) != 1 ||
                        (verify_peer_ &&
                         X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl_),
                                                     host.c_str(), 0) != 1)) {
                        SSL_free(ssl_);
                        ssl_ = nullptr;
                        throw_ssl_error("configure TLS DNS peer name");
                    }
                }
            }
        } else {
            SSL_set_accept_state(ssl_);
        }
    }

    ~TlsSession() {
        if (ssl_ != nullptr)
            SSL_free(ssl_);
    }

    TlsSession(const TlsSession &) = delete;
    TlsSession &operator=(const TlsSession &) = delete;

    TlsSession(TlsSession &&other) noexcept
        : role_(other.role_), verify_peer_(other.verify_peer_),
          ssl_(std::exchange(other.ssl_, nullptr)) {}

    TlsSession &operator=(TlsSession &&other) noexcept {
        if (this != &other) {
            if (ssl_ != nullptr)
                SSL_free(ssl_);
            role_ = other.role_;
            verify_peer_ = other.verify_peer_;
            ssl_ = std::exchange(other.ssl_, nullptr);
        }
        return *this;
    }

    [[nodiscard]] TlsIoResult handshake() noexcept {
        const int result = SSL_do_handshake(ssl_);
        return result == 1 ? TlsIoResult{TlsStatus::complete, 0, 0}
                           : classify(result, 0);
    }

    [[nodiscard]] TlsIoResult read(std::span<std::byte> output) noexcept {
        std::size_t bytes = 0;
        const int result = SSL_read_ex(ssl_, output.data(), output.size(), &bytes);
        return result == 1 ? TlsIoResult{TlsStatus::complete, bytes, 0}
                           : classify(result, bytes);
    }

    [[nodiscard]] TlsIoResult write(std::span<const std::byte> input) noexcept {
        std::size_t bytes = 0;
        const int result = SSL_write_ex(ssl_, input.data(), input.size(), &bytes);
        return result == 1 ? TlsIoResult{TlsStatus::complete, bytes, 0}
                           : classify(result, bytes);
    }

    [[nodiscard]] TlsIoResult shutdown() noexcept {
        const int result = SSL_shutdown(ssl_);
        if (result == 1)
            return {TlsStatus::complete, 0, 0};
        if (result == 0)
            return {TlsStatus::want_read, 0, 0};
        return classify(result, 0);
    }

    [[nodiscard]] bool handshake_complete() const noexcept {
        return SSL_is_init_finished(ssl_) == 1;
    }

    [[nodiscard]] long verification_result() const noexcept {
        return SSL_get_verify_result(ssl_);
    }

    [[nodiscard]] SSL *native_handle() const noexcept { return ssl_; }

    [[nodiscard]] static std::string last_error_string() {
        const unsigned long code = ERR_get_error();
        if (code == 0)
            return "no OpenSSL error queued";
        char buffer[256]{};
        ERR_error_string_n(code, buffer, sizeof(buffer));
        return buffer;
    }

private:
    [[nodiscard]] TlsIoResult classify(int result, std::size_t bytes) noexcept {
        const int error = SSL_get_error(ssl_, result);
        if (error == SSL_ERROR_WANT_READ)
            return {TlsStatus::want_read, bytes, error};
        if (error == SSL_ERROR_WANT_WRITE)
            return {TlsStatus::want_write, bytes, error};
        if (error == SSL_ERROR_ZERO_RETURN)
            return {TlsStatus::peer_closed, bytes, error};
        return {TlsStatus::error, bytes, error};
    }

    [[noreturn]] static void throw_ssl_error(const char *operation) {
        const unsigned long code = ERR_get_error();
        char buffer[256]{};
        if (code != 0)
            ERR_error_string_n(code, buffer, sizeof(buffer));
        throw std::runtime_error(std::string{operation} + ": " +
            (code != 0 ? buffer : "OpenSSL failure"));
    }

    TlsRole role_;
    bool verify_peer_;
    SSL *ssl_{nullptr};
};

}
#endif
