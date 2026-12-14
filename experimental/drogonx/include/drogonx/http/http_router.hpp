#pragma once

#include <drogonx/http/request_parser.hpp>
#include <drogonx/http/response_writer.hpp>
#include <drogonx/net/radix_router.hpp>

#include <cstddef>
#include <deque>
#include <span>
#include <string_view>

namespace drogonx::http {

// Exact method/path HTTP router. Query strings are excluded from path matching.
// Routes are registered before the server starts; lookup is allocation-free.
// Route storage uses deque so route context pointers remain stable as routes grow.
template <std::size_t MaxHeaders = 64,
          std::size_t MaxHeaderBytes = 16 * 1024,
          std::size_t MaxBodyBytes = 48 * 1024>
class HttpRouter final {
public:
    using Request = RequestView<MaxHeaders, MaxHeaderBytes, MaxBodyBytes>;
    using Handler = bool (*)(void *, const Request &, std::span<char>,
                             std::size_t &, bool keep_alive) noexcept;

private:
    struct RouteEntry {
        Handler handler{nullptr};
        void *context{nullptr};
    };

    static void route_marker(void *) noexcept {}

public:
    HttpRouter() = default;
    HttpRouter(const HttpRouter &) = delete;
    HttpRouter &operator=(const HttpRouter &) = delete;

    [[nodiscard]] bool add(std::string_view method, std::string_view path,
                           Handler handler, void *context = nullptr) {
        if (handler == nullptr || !detail::valid_token(method) ||
            !valid_path(path))
            return false;

        routes_.push_back({handler, context});
        RouteEntry *entry = &routes_.back();
        try {
            if (!index_.add(method, path, &HttpRouter::route_marker, entry)) {
                routes_.pop_back();
                return false;
            }
        } catch (...) {
            routes_.pop_back();
            throw;
        }
        return true;
    }

    [[nodiscard]] bool handle(const Request &request, std::span<char> output,
                              std::size_t &response_size,
                              bool keep_alive) const noexcept {
        response_size = 0;
        const std::string_view path = route_path(request.target);
        const auto match = index_.find(request.method, path);
        if (match) {
            const auto *entry = static_cast<const RouteEntry *>(match.context);
            if (entry != nullptr && entry->handler != nullptr)
                return entry->handler(entry->context, request, output,
                                      response_size, keep_alive);
        }

        ResponseWriter writer{output};
        constexpr std::string_view body = "Not Found";
        if (writer.write(404, "Not Found", {},
                         body, keep_alive) != WriteStatus::complete)
            return false;
        response_size = writer.size();
        return true;
    }

    [[nodiscard]] std::size_t route_count() const noexcept {
        return index_.route_count();
    }

    [[nodiscard]] static bool dispatch(void *context, const Request &request,
                                        std::span<char> output,
                                        std::size_t &response_size,
                                        bool keep_alive) noexcept {
        if (context == nullptr) {
            response_size = 0;
            return false;
        }
        return static_cast<HttpRouter *>(context)->handle(
            request, output, response_size, keep_alive);
    }

private:
    [[nodiscard]] static std::string_view route_path(
        std::string_view target) noexcept {
        const std::size_t query = target.find('?');
        return target.substr(0, query);
    }

    [[nodiscard]] static bool valid_path(std::string_view path) noexcept {
        return !path.empty() && path.front() == '/' &&
               path.find('?') == std::string_view::npos &&
               path.find('#') == std::string_view::npos;
    }

    net::RadixRouter index_;
    std::deque<RouteEntry> routes_;
};

} // namespace drogonx::http
