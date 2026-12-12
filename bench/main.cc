#include <drogon/WebSocketConnection.h>
#include <drogon/WebSocketController.h>
#include <drogon/drogon.h>
#include <json/json.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace drogon_bench_detail
{

bool parseUnsigned(const char *arg, unsigned long &value)
{
    if (arg == nullptr || *arg == '\0')
    {
        return false;
    }
    char *end = nullptr;
    const unsigned long parsed = std::strtoul(arg, &end, 10);
    if (end == arg || *end != '\0')
    {
        return false;
    }
    value = parsed;
    return true;
}

std::string resolveStaticFilePath()
{
    if (const char *env = std::getenv("DROGON_BENCH_STATIC_FILE");
        env != nullptr && *env != '\0')
    {
        return env;
    }

    std::vector<std::string> candidates{"static.txt", "bench/static.txt"};

    std::error_code ec;
    const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec)
    {
        const auto exeDir = exe.parent_path();
        candidates.push_back((exeDir / "static.txt").string());
        candidates.push_back((exeDir / ".." / "static.txt").string());
    }

    for (const auto &candidate : candidates)
    {
        std::error_code existsEc;
        if (std::filesystem::exists(candidate, existsEc))
        {
            return candidate;
        }
    }
    return "bench/static.txt";
}

}
class WsEchoController : public drogon::WebSocketController<WsEchoController>
{
  public:
    void handleNewMessage(const drogon::WebSocketConnectionPtr &conn,
                          std::string &&message,
                          const drogon::WebSocketMessageType &type) override
    {
        if (conn == nullptr)
        {
            return;
        }
        if (type == drogon::WebSocketMessageType::Text ||
            type == drogon::WebSocketMessageType::Binary)
        {
            conn->send(std::string_view(message.data(), message.size()), type);
        }
    }

    void handleNewConnection(const drogon::HttpRequestPtr &,
                             const drogon::WebSocketConnectionPtr &) override
    {
    }

    void handleConnectionClosed(const drogon::WebSocketConnectionPtr &) override
    {
    }

    WS_PATH_LIST_BEGIN
    WS_PATH_ADD("/ws-echo");
    WS_PATH_LIST_END
};

int main(int argc, char *argv[])
{
    unsigned long portValue = 8080;
    if (argc > 1 && !drogon_bench_detail::parseUnsigned(argv[1], portValue))
    {
        std::cerr << "usage: drogon_bench [port] [threads]\n";
        return 2;
    }
    if (portValue == 0 || portValue > 65535)
    {
        std::cerr << "drogon_bench: port must be in 1..65535\n";
        return 2;
    }
    const auto port = static_cast<std::uint16_t>(portValue);

    std::size_t threadNum = std::thread::hardware_concurrency();
    if (argc > 2)
    {
        unsigned long threadsArg = 0;
        if (!drogon_bench_detail::parseUnsigned(argv[2], threadsArg) ||
            threadsArg == 0)
        {
            std::cerr << "usage: drogon_bench [port] [threads>0]\n";
            return 2;
        }
        threadNum = static_cast<std::size_t>(threadsArg);
    }
    const std::string staticPath = drogon_bench_detail::resolveStaticFilePath();

    auto &app = drogon::app();
    app.setThreadNum(threadNum);
    app.addListener("127.0.0.1", port);

    app.registerHandler(
        "/",
        [](const drogon::HttpRequestPtr &,
           std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeCode(drogon::CT_TEXT_PLAIN);
            resp->setBody(std::string{"hello"});
            callback(resp);
        },
        {drogon::Get});

    app.registerHandler(
        "/health",
        [](const drogon::HttpRequestPtr &,
           std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeCode(drogon::CT_TEXT_PLAIN);
            resp->setBody(std::string{"ok"});
            callback(resp);
        },
        {drogon::Get});

    app.registerHandler(
        "/json",
        [](const drogon::HttpRequestPtr &,
           std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
            Json::Value json;
            json["hello"] = "world";
            callback(drogon::HttpResponse::newHttpJsonResponse(json));
        },
        {drogon::Get});

    app.registerHandler(
        "/json-echo",
        [](const drogon::HttpRequestPtr &req,
           std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
            const auto &jsonPtr = req->getJsonObject();
            if (jsonPtr == nullptr)
            {
                Json::Value error;
                error["error"] = "invalid or missing JSON body";
                error["detail"] = req->getJsonError();
                auto resp = drogon::HttpResponse::newHttpJsonResponse(error);
                resp->setStatusCode(drogon::k400BadRequest);
                callback(resp);
                return;
            }
            callback(drogon::HttpResponse::newHttpJsonResponse(*jsonPtr));
        },
        {drogon::Post});

    app.registerHandler(
        "/static",
        [staticPath](const drogon::HttpRequestPtr &req,
                     std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
            std::error_code ec;
            if (!std::filesystem::exists(staticPath, ec))
            {
                auto resp = drogon::HttpResponse::newHttpResponse();
                resp->setStatusCode(drogon::k404NotFound);
                resp->setContentTypeCode(drogon::CT_TEXT_PLAIN);
                resp->setBody(std::string{"static.txt not found: "} +
                              staticPath);
                callback(resp);
                return;
            }
            callback(drogon::HttpResponse::newFileResponse(
                staticPath, "", drogon::CT_NONE, "", req));
        },
        {drogon::Get});

    std::cout << "drogon_bench listening on 127.0.0.1:" << port
              << " threads="
              << (threadNum == 0 ? std::string{"0 (=CPU cores)"}
                                  : std::to_string(threadNum))
              << " static=" << staticPath << std::endl;

    app.run();
    return 0;
}
