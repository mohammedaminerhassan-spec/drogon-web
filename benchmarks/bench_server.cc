// Minimal benchmark server used by the Drogon vs Actix Web comparison.
// Keep the endpoints identical to the Actix counterpart (actix-server repo):
//   GET /hello        -> "Hello, World!" (text/plain)
//   GET /json         -> {"message":"Hello, World!"} (application/json)
//   GET /echo?q=...   -> echoes the q query parameter
#include <drogon/drogon.h>

using namespace drogon;

int main()
{
    app().registerHandler(
        "/hello",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&callback) {
            auto resp = HttpResponse::newHttpResponse();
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
            resp->setBody(req->getParameter("q"));
            callback(resp);
        });

    // 0 == one event-loop thread per CPU core (same policy as Actix
    // HttpServer::workers(0)).
    app().addListener("127.0.0.1", 8080).setThreadNum(0).run();
    return 0;
}
