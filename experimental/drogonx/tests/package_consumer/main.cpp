#include <drogonx/db/postgres_connection.hpp>
#include <drogonx/db/sqlite_connection.hpp>
#include <drogonx/http/http_router.hpp>
#include <drogonx/http/http1_client_pool.hpp>
#include <drogonx/http/http1_server.hpp>
#include <drogonx/http/http1_server_group.hpp>
#include <drogonx/json/simdjson_adapter.hpp>
#include <drogonx/runtime/bounded_spsc_queue.hpp>

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <span>

namespace {

using Router = drogonx::http::HttpRouter<>;
using ServerGroup = drogonx::http::Http1ServerGroup<8, 8192, 8192, 16, 2048>;

bool route_handler(void *, const Router::Request &,
                   std::span<char> output, std::size_t &response_size,
                   bool keep_alive) noexcept {
    drogonx::http::ResponseWriter writer{output};
    if (writer.write(200, "OK", {}, "package-ok", keep_alive) !=
        drogonx::http::WriteStatus::complete)
        return false;
    response_size = writer.size();
    return true;
}

} // namespace

int main() {
    static_assert(sizeof(ServerGroup) > 0);
    drogonx::runtime::BoundedSpscQueue<std::uint32_t, 8> queue;
    if (!queue.try_push(42))
        return 1;
    std::uint32_t value = 0;
    if (!queue.try_pop(value) || value != 42)
        return 2;

    Router router;
    if (!router.add("GET", "/package", &route_handler) ||
        router.route_count() != 1)
        return 3;

    drogonx::http::Http1ClientPool<2, 8192, 8192, 16, 2048> clients;
    auto client_lease = clients.acquire_for(std::chrono::milliseconds{10});
    if (!client_lease || clients.capacity() != 2 || clients.available() != 1)
        return 7;

#if defined(DROGONX_HAS_SIMDJSON)
    drogonx::json::DomParser parser;
    auto parsed = parser.parse(R"({"installed":true})");
    simdjson::dom::element document;
    bool installed = false;
    if (parsed.get(document) != simdjson::SUCCESS ||
        document["installed"].get(installed) != simdjson::SUCCESS ||
        !installed)
        return 4;
#endif

#if defined(DROGONX_HAS_OPENSSL)
    const auto role = drogonx::net::TlsRole::client;
    if (role != drogonx::net::TlsRole::client)
        return 5;
#endif

#if defined(DROGONX_HAS_LIBPQ)
    drogonx::db::PostgresParam parameter{"1", false};
    if (parameter.value != "1")
        return 6;
#endif

#if defined(DROGONX_HAS_SQLITE3)
    constexpr int sqlite_available = 1;
#else
    constexpr int sqlite_available = 0;
#endif
    (void)sqlite_available;
    return 0;
}
