// Minimal benchmark server for cinatra (header-only, C++20).
// Endpoints are identical to the other benchmark servers:
//   GET /hello        -> "Hello, World!" (text/plain)
//   GET /json         -> {"message":"Hello, World!"} (application/json)
//   GET /echo?q=...   -> echoes the q query parameter
// cinatra itself is fetched in CI; configure with
//   -DDROGON_CINATRA_DIR=<cinatra checkout>
#include <algorithm>
#include <string>
#include <thread>

#include <cinatra.hpp>

using namespace cinatra;

int main()
{
    const size_t threads =
        std::max(1u, std::thread::hardware_concurrency());
    coro_http_server server(threads, 8080);

    server.set_http_handler<GET>(
        "/hello",
        [](coro_http_request &, coro_http_response &resp) {
            resp.set_status_and_content(status_type::ok, "Hello, World!");
        });

    server.set_http_handler<GET>(
        "/json",
        [](coro_http_request &, coro_http_response &resp) {
            resp.add_header("Content-Type", "application/json");
            resp.set_status_and_content(status_type::ok,
                                        R"({"message":"Hello, World!"})");
        });

    server.set_http_handler<GET>(
        "/echo",
        [](coro_http_request &req, coro_http_response &resp) {
            resp.set_status_and_content(
                status_type::ok, std::string(req.get_query_value("q")));
        });

    server.sync_start();
    return 0;
}
