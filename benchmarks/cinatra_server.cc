// Minimal benchmark server for cinatra (header-only, C++20).
// Endpoints are identical to the other benchmark servers:
//   GET /hello        -> "Hello, World!" (text/plain)
//   GET /json         -> {"message":"Hello, World!"} (application/json)
//   GET /echo?q=...   -> echoes the q query parameter
// cinatra itself is fetched in CI; configure with
//   -DDROGON_CINATRA_DIR=<cinatra checkout>
#include <algorithm>
#include <cstdlib>
#include <string>
#include <thread>
#include <unordered_map>

#include <cinatra.hpp>

#include "ai_common.h"

using namespace cinatra;
using async_simple::coro::Lazy;

int main()
{
    size_t threads = std::max(1u, std::thread::hardware_concurrency());
    if (const char *env = std::getenv("BENCH_THREADS"))
    {
        const long val = std::strtol(env, nullptr, 10);
        if (val > 0)
            threads = static_cast<size_t>(val);
    }
    // Bind explicitly to 127.0.0.1 to match drogon/ultrantor. Keep Cinatra's
    // internal cpu_affinity=false because io_context_pool hardcodes CPU_SET(i)
    // starting at core 0, which would collide with taskset pinning (e.g. 2,3).
    coro_http_server server(threads, 8080, "127.0.0.1", false);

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

    server.set_http_handler<GET>(
        "/ai",
        [](coro_http_request &req, coro_http_response &resp) -> Lazy<void> {
            coro_http_client client(req.get_conn()->get_executor());
#ifdef CINATRA_ENABLE_SSL
            client.init_ssl();
#endif
            std::unordered_map<std::string, std::string> headers{
                {"Authorization", "Bearer " + ai_bench::config().apiKey}};
            auto data = co_await client.async_post(ai_bench::url(),
                                                   ai_bench::requestBody(),
                                                   req_content_type::json,
                                                   headers);
            if (data.net_err)
            {
                resp.set_status_and_content(status_type::bad_gateway,
                                            "ai upstream error");
                co_return;
            }
            resp.set_status_and_content(
                status_type::ok, ai_bench::extractContent(data.resp_body));
        });

    server.sync_start();
    return 0;
}
