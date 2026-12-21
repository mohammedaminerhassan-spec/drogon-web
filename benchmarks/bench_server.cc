// Minimal benchmark server used by the Drogon vs Actix Web comparison.
// Keep the endpoints identical to the Actix counterpart (actix-server repo):
//   GET /hello        -> "Hello, World!" (text/plain)
//   GET /json         -> {"message":"Hello, World!"} (application/json)
//   GET /echo?q=...   -> echoes the q query parameter
#include <drogon/drogon.h>

#include <cstdlib>
#include <memory>

#include "ai_common.h"

using namespace drogon;

int main()
{
    app().registerHandler(
        "/hello",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&callback) {
            auto resp = HttpResponse::newHttpResponse();
            resp->setContentTypeCode(CT_TEXT_PLAIN);
            resp->setBody("Hello, World!");
            callback(resp);
        });

    app().registerHandler(
        "/json",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&callback) {
            auto resp = HttpResponse::newHttpResponse();
            resp->setContentTypeCode(CT_APPLICATION_JSON);
            resp->setBody(R"({"message":"Hello, World!"})");
            callback(resp);
        });

    app().registerHandler(
        "/echo",
        [](const HttpRequestPtr &req,
           std::function<void(const HttpResponsePtr &)> &&callback) {
            auto resp = HttpResponse::newHttpResponse();
            resp->setContentTypeCode(CT_TEXT_PLAIN);
            resp->setBody(req->getParameter("q"));
            callback(resp);
        });

    app().registerHandler(
        "/ai",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&callback) {
            // One pooled client per event-loop thread: keeps the TLS
            // connection to the model endpoint alive between requests.
            static thread_local HttpClientPtr client;
            if (!client)
            {
                client = HttpClient::newHttpClient(
                    ai_bench::config().baseUrl,
                    ultrantor::EventLoop::getEventLoopOfCurrentThread());
            }
            auto req = HttpRequest::newHttpRequest();
            req->setMethod(Post);
            req->setPath("/v1/chat/completions");
            req->addHeader("authorization",
                           "Bearer " + ai_bench::config().apiKey);
            req->setContentTypeCode(CT_APPLICATION_JSON);
            req->setBody(ai_bench::requestBody());
            client->sendRequest(
                req,
                [callback = std::move(callback)](
                    ReqResult result, const HttpResponsePtr &resp) {
                    auto out = HttpResponse::newHttpResponse();
                    if (result != ReqResult::Ok || !resp)
                    {
                        out->setStatusCode(k502BadGateway);
                        out->setBody("ai upstream error");
                    }
                    else
                    {
                        out->setBody(
                            ai_bench::extractContent(resp->body()));
                    }
                    callback(out);
                },
                30.0);
        });

    // 0 == one event-loop thread per CPU core (same policy as Actix
    // HttpServer::workers(0)). Honor BENCH_THREADS when pinned via taskset.
    size_t threads = 0;
    if (const char *env = std::getenv("BENCH_THREADS"))
    {
        const long val = std::strtol(env, nullptr, 10);
        if (val > 0)
            threads = static_cast<size_t>(val);
    }
    app().enableReusePort(true);
    app().addListener("127.0.0.1", 8080).setThreadNum(threads).run();
    return 0;
}
