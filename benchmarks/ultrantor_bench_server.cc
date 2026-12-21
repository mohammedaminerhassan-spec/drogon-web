// Minimal direct ultrantor::http::HttpServer benchmark server (no Drogon
// framework layer, no ORM/Redis/plugins linked). Measures the raw networking
// engine with the exact same endpoints as bench_server.cc / cinatra_server.cc:
//   GET /hello        -> "Hello, World!" (text/plain)
//   GET /json         -> {"message":"Hello, World!"} (application/json)
//   GET /echo?q=...   -> echoes the q query parameter
#include <ultrantor/http/HttpServer.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <string_view>
#include <thread>

namespace
{
std::size_t readThreadCount()
{
    if (const char *env = std::getenv("BENCH_THREADS"))
    {
        const long val = std::strtol(env, nullptr, 10);
        if (val > 0)
            return static_cast<std::size_t>(val);
    }
    return std::max<std::size_t>(1, std::thread::hardware_concurrency());
}

std::string_view queryParam(std::string_view query,
                            std::string_view key) noexcept
{
    std::size_t pos = 0;
    while (pos < query.size())
    {
        const std::size_t amp = query.find('&', pos);
        const std::string_view pair =
            query.substr(pos,
                         amp == std::string_view::npos ? query.size() - pos
                                                       : amp - pos);
        const std::size_t eq = pair.find('=');
        if (eq != std::string_view::npos && pair.substr(0, eq) == key)
            return pair.substr(eq + 1);
        if (amp == std::string_view::npos)
            break;
        pos = amp + 1;
    }
    return {};
}
} // namespace

int main()
{
    const std::size_t threads = readThreadCount();

    ultrantor::EventLoop loop;
    ultrantor::InetAddress addr("127.0.0.1", 8080);
    ultrantor::http::HttpServer server(
        &loop, addr, "UltrantorBenchServer", true, true);
    if (threads > 1)
    {
        server.setIoLoopNum(threads);
    }
    server.setDateHeaderEnabled(true);

    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/hello",
        [](const ultrantor::http::HttpRequestView &,
           ultrantor::http::HttpResponseWriter &writer) {
            writer.sendText("Hello, World!");
        });

    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/json",
        [](const ultrantor::http::HttpRequestView &,
           ultrantor::http::HttpResponseWriter &writer) {
            writer.sendJson(R"({"message":"Hello, World!"})");
        });

    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/echo",
        [](const ultrantor::http::HttpRequestView &req,
           ultrantor::http::HttpResponseWriter &writer) {
            writer.sendText(queryParam(req.query, "q"));
        });

    server.start();
    loop.loop();
    return 0;
}
