// Minimal in-memory CRUD example over HTTP + JSON.
//
// Build with -DDROGON_BUILD_EXAMPLES=ON, run on 127.0.0.1:8080
// (or the port given as argv[1]):
//   POST   /items        {"name":"apple","qty":3}   -> 201 {"id":1,...}
//   GET    /items                                  -> 200 [...]
//   GET    /item?id=1                              -> 200 {...} | 404
//   PUT    /item         {"id":1,"qty":5}            -> 200 {...} | 404
//   DELETE /item?id=1                              -> 204 | 404
//
// Handlers only use public framework APIs. The store is process-local
// and guarded by a mutex because handlers may run on IO threads.

#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/JsonValue.h>

#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>

namespace
{
struct Store
{
    std::mutex mutex;
    std::map<std::int64_t, drogon::JsonValue> items;
    std::int64_t nextId{1};
};

drogon::HttpResponsePtr jsonError(drogon::HttpStatusCode status,
                                  const std::string &message)
{
    drogon::JsonValue body(drogon::JsonValue::Type::Object);
    body["error"] = drogon::JsonValue(message);
    auto resp = drogon::HttpResponse::newHttpJsonResponse(std::move(body));
    resp->setStatusCode(status);
    return resp;
}

bool parseId(const drogon::HttpRequestPtr &req, std::int64_t &id)
{
    const std::string &text = req->getParameter("id");
    if (text.empty())
        return false;
    try
    {
        std::size_t consumed = 0;
        const long long value = std::stoll(text, &consumed);
        if (consumed != text.size())
            return false;
        id = static_cast<std::int64_t>(value);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

drogon::JsonValue makeItem(std::int64_t id, const std::string &name,
                           std::int64_t qty)
{
    drogon::JsonValue item(drogon::JsonValue::Type::Object);
    item["id"] = drogon::JsonValue(id);
    item["name"] = drogon::JsonValue(name);
    item["qty"] = drogon::JsonValue(qty);
    return item;
}
} // namespace

int main(int argc, char *argv[])
{
    const int port = argc > 1 ? std::atoi(argv[1]) : 8080;
    auto &app = drogon::app();
    auto store = std::make_shared<Store>();

    app.addListener("127.0.0.1", static_cast<unsigned short>(port));

    app.registerHandler(
        "/items",
        [store](const drogon::HttpRequestPtr &req,
                std::function<void(const drogon::HttpResponsePtr &)> &&cb) {
            if (req->method() == drogon::Post)
            {
                const auto &json = req->getJsonObject();
                if (!json || !json->isObject() || !json->isMember("name") ||
                    !(*json)["name"].isString())
                {
                    cb(jsonError(drogon::k400BadRequest,
                                 "expected JSON object with string field "
                                 "\"name\""));
                    return;
                }
                std::int64_t qty = 0;
                if (json->isMember("qty"))
                {
                    if (!(*json)["qty"].isIntegral())
                    {
                        cb(jsonError(drogon::k400BadRequest,
                                     "field \"qty\" must be an integer"));
                        return;
                    }
                    qty = (*json)["qty"].asInt64();
                }
                drogon::JsonValue created;
                {
                    std::lock_guard<std::mutex> lock(store->mutex);
                    const std::int64_t id = store->nextId++;
                    created = makeItem(id, (*json)["name"].asString(), qty);
                    store->items[id] = created;
                }
                auto resp =
                    drogon::HttpResponse::newHttpJsonResponse(std::move(created));
                resp->setStatusCode(drogon::k201Created);
                cb(resp);
                return;
            }
            if (req->method() == drogon::Get)
            {
                drogon::JsonValue list(drogon::JsonValue::Type::Array);
                std::lock_guard<std::mutex> lock(store->mutex);
                for (const auto &entry : store->items)
                    list.append(JsonValue(entry.second));
                cb(drogon::HttpResponse::newHttpJsonResponse(std::move(list)));
                return;
            }
            cb(jsonError(drogon::k405MethodNotAllowed,
                         "method not allowed on /items"));
        },
        {drogon::Get, drogon::Post});

    app.registerHandler(
        "/item",
        [store](const drogon::HttpRequestPtr &req,
                std::function<void(const drogon::HttpResponsePtr &)> &&cb) {
            if (req->method() == drogon::Get ||
                req->method() == drogon::Delete)
            {
                std::int64_t id = 0;
                if (!parseId(req, id))
                {
                    cb(jsonError(drogon::k400BadRequest,
                                 "query parameter \"id\" must be an integer"));
                    return;
                }
                std::lock_guard<std::mutex> lock(store->mutex);
                auto it = store->items.find(id);
                if (it == store->items.end())
                {
                    cb(jsonError(drogon::k404NotFound, "item not found"));
                    return;
                }
                if (req->method() == drogon::Delete)
                {
                    store->items.erase(it);
                    auto resp = drogon::HttpResponse::newHttpResponse();
                    resp->setStatusCode(drogon::k204NoContent);
                    cb(resp);
                    return;
                }
                cb(drogon::HttpResponse::newHttpJsonResponse(it->second));
                return;
            }
            if (req->method() == drogon::Put)
            {
                const auto &json = req->getJsonObject();
                if (!json || !json->isObject() || !json->isMember("id") ||
                    !(*json)["id"].isIntegral())
                {
                    cb(jsonError(drogon::k400BadRequest,
                                 "expected JSON object with integer field "
                                 "\"id\""));
                    return;
                }
                const std::int64_t id = (*json)["id"].asInt64();
                std::lock_guard<std::mutex> lock(store->mutex);
                auto it = store->items.find(id);
                if (it == store->items.end())
                {
                    cb(jsonError(drogon::k404NotFound, "item not found"));
                    return;
                }
                if (json->isMember("name"))
                {
                    if (!(*json)["name"].isString())
                    {
                        cb(jsonError(drogon::k400BadRequest,
                                     "field \"name\" must be a string"));
                        return;
                    }
                    it->second["name"] = (*json)["name"];
                }
                if (json->isMember("qty"))
                {
                    if (!(*json)["qty"].isIntegral())
                    {
                        cb(jsonError(drogon::k400BadRequest,
                                     "field \"qty\" must be an integer"));
                        return;
                    }
                    it->second["qty"] = (*json)["qty"];
                }
                cb(drogon::HttpResponse::newHttpJsonResponse(it->second));
                return;
            }
            cb(jsonError(drogon::k405MethodNotAllowed,
                         "method not allowed on /item"));
        },
        {drogon::Get, drogon::Put, drogon::Delete});

    app.registerHandler(
        "/",
        [](const drogon::HttpRequestPtr &,
           std::function<void(const drogon::HttpResponsePtr &)> &&cb) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setBody("crud_smoke: POST/GET /items, GET/PUT/DELETE /item?id=N\n");
            cb(resp);
        },
        {drogon::Get});

    std::printf("crud_smoke listening on 127.0.0.1:%d\n", port);
    std::fflush(stdout);
    app.run();
    return 0;
}
