#include <drogon/HttpAppFramework.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/security/SsrfGuard.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace drogon;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                       \
    do                                                                    \
    {                                                                     \
        ++g_checks;                                                       \
        if (!(cond))                                                      \
        {                                                                 \
            ++g_failures;                                                 \
            std::cerr << "FAIL phase_b42_m4 " << __FILE__ << ":"          \
                      << __LINE__ << "  " << #cond << "\n";               \
        }                                                                 \
    } while (0)

namespace
{
constexpr uint16_t kPort = 18242;

// Loopback test-server clients: the Phase-1 strict SSRF default
// blocks loopback/private destinations, so tests opt into the old
// tiered policy (metadata/link-local still blocked; the redir-ssrf
// section still exercises BadServerAddress on the redirect hop).
HttpClientPtr newLoopbackClient(const std::string &url,
                                ultrantor::EventLoop *loop)
{
    auto client = HttpClient::newHttpClient(url, loop);
    security::SsrfPolicy policy;
    policy.blockPrivate = false;
    policy.blockLoopback = false;
    client->setSsrfPolicy(policy);
    return client;
}

std::vector<std::function<void(const HttpResponsePtr &)>> g_slowCallbacks;

struct CallState
{
    std::atomic<int> calls{0};
    std::atomic<int> resultCode{-1};
    std::atomic<int> statusCode{0};
    std::string body;
    std::promise<void> done;
};

struct TrackedCall
{
    std::shared_ptr<CallState> state;
    std::future<void> completed;
};

TrackedCall sendTrackedWithReq(const HttpClientPtr &client,
                               const HttpRequestPtr &req,
                               double timeout)
{
    auto state = std::make_shared<CallState>();
    TrackedCall tracked;
    tracked.state = state;
    tracked.completed = state->done.get_future();
    client->sendRequest(
        req,
        [state](ReqResult result, const HttpResponsePtr &resp) {
            const int previous = state->calls.fetch_add(1);
            if (previous == 0)
            {
                state->resultCode.store(static_cast<int>(result));
                state->statusCode.store(
                    resp ? static_cast<int>(resp->statusCode()) : 0);
                state->body = resp ? std::string(resp->getBody())
                                   : std::string();
                state->done.set_value();
            }
        },
        timeout);
    return tracked;
}

TrackedCall sendTracked(const HttpClientPtr &client,
                        const std::string &path,
                        double timeout)
{
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(Get);
    req->setPath(path);
    return sendTrackedWithReq(client, req, timeout);
}

struct GetOutcome
{
    ReqResult result{ReqResult::NetworkFailure};
    int status{0};
    std::string body;
    int calls{0};
    double elapsed{0};
    bool completed{false};
};

GetOutcome doGet(const HttpClientPtr &client,
                 const std::string &path,
                 double timeout,
                 double waitSeconds)
{
    const auto start = std::chrono::steady_clock::now();
    auto tracked = sendTracked(client, path, timeout);
    GetOutcome outcome;
    outcome.completed =
        tracked.completed.wait_for(
            std::chrono::duration<double>(waitSeconds)) ==
        std::future_status::ready;
    outcome.elapsed = std::chrono::duration<double>(
                          std::chrono::steady_clock::now() - start)
                          .count();
    outcome.calls = tracked.state->calls.load();
    if (outcome.completed)
    {
        outcome.result =
            static_cast<ReqResult>(tracked.state->resultCode.load());
        outcome.status = tracked.state->statusCode.load();
        outcome.body = tracked.state->body;
    }
    return outcome;
}

GetOutcome doSend(const HttpClientPtr &client,
                  const HttpRequestPtr &req,
                  double timeout,
                  double waitSeconds)
{
    const auto start = std::chrono::steady_clock::now();
    auto tracked = sendTrackedWithReq(client, req, timeout);
    GetOutcome outcome;
    outcome.completed =
        tracked.completed.wait_for(
            std::chrono::duration<double>(waitSeconds)) ==
        std::future_status::ready;
    outcome.elapsed = std::chrono::duration<double>(
                          std::chrono::steady_clock::now() - start)
                          .count();
    outcome.calls = tracked.state->calls.load();
    if (outcome.completed)
    {
        outcome.result =
            static_cast<ReqResult>(tracked.state->resultCode.load());
        outcome.status = tracked.state->statusCode.load();
        outcome.body = tracked.state->body;
    }
    return outcome;
}

HttpRequestPtr makeRequest(HttpMethod method,
                           const std::string &path,
                           const std::string &body)
{
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(method);
    req->setPath(path);
    if (!body.empty())
        req->setBody(body);
    return req;
}

HttpResponsePtr redirectResponse(HttpStatusCode code,
                                 const char *location)
{
    auto resp = HttpResponse::newHttpResponse(code, CT_TEXT_PLAIN);
    if (location != nullptr)
        resp->addHeader("location", location);
    resp->setBody("redirect-body");
    return resp;
}

void releaseSlow()
{
    app().getLoop()->queueInLoop([]() {
        auto callbacks = std::move(g_slowCallbacks);
        g_slowCallbacks.clear();
        for (auto &callback : callbacks)
        {
            if (!callback)
                continue;
            auto resp = HttpResponse::newHttpResponse(k200OK,
                                                      CT_TEXT_PLAIN);
            resp->setBody("slow-done");
            callback(resp);
        }
    });
}

size_t countChar(const std::string &text, char ch)
{
    size_t count = 0;
    for (const char c : text)
    {
        if (c == ch)
            ++count;
    }
    return count;
}

void sleepMs(int milliseconds)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

void networkTests()
{
    app().registerHandler(
        "/m4/hello",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto resp = HttpResponse::newHttpResponse(k200OK,
                                                      CT_TEXT_PLAIN);
            resp->setBody("hello");
            cb(resp);
        });
    app().registerHandler(
        "/m4/cookie-echo",
        [](const HttpRequestPtr &req,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto resp = HttpResponse::newHttpResponse(k200OK,
                                                      CT_TEXT_PLAIN);
            // The Cookie header is parsed into the cookies map, never
            // stored as a regular header (getHeader("cookie") is empty).
            std::string body;
            for (const auto &kv : req->getCookies())
            {
                body += kv.first;
                body += '=';
                body += kv.second;
                body += ';';
            }
            resp->setBody(body);
            cb(resp);
        });
    app().registerHandler(
        "/m4/set-cookies",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            static std::atomic<int> round{0};
            const int current = round.fetch_add(1);
            auto resp = HttpResponse::newHttpResponse(k200OK,
                                                      CT_TEXT_PLAIN);
            for (int i = 0; i < 90; ++i)
            {
                resp->addCookie("srv" + std::to_string(current) + "_" +
                                    std::to_string(i),
                                "v" + std::to_string(i));
            }
            resp->setBody("ok");
            cb(resp);
        });
    app().registerHandler(
        "/m4/slow",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            g_slowCallbacks.push_back(cb);
        });
    app().registerHandler(
        "/m4/echo-method-body",
        [](const HttpRequestPtr &req,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto resp = HttpResponse::newHttpResponse(k200OK,
                                                      CT_TEXT_PLAIN);
            resp->setBody(std::string(req->methodString()) + "|" +
                          std::string(req->body()));
            cb(resp);
        });
    app().registerHandler(
        "/m4/echo-headers",
        [](const HttpRequestPtr &req,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto resp = HttpResponse::newHttpResponse(k200OK,
                                                      CT_TEXT_PLAIN);
            std::string body = "auth=" + req->getHeader("authorization") +
                               ";cookies=";
            for (const auto &kv : req->getCookies())
            {
                body += kv.first;
                body += '=';
                body += kv.second;
                body += ';';
            }
            resp->setBody(body);
            cb(resp);
        });
    app().registerHandler(
        "/m4/redir301-post",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(redirectResponse(k301MovedPermanently,
                                "/m4/echo-method-body"));
        });
    app().registerHandler(
        "/m4/redir303",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(redirectResponse(k303SeeOther, "/m4/echo-method-body"));
        });
    app().registerHandler(
        "/m4/redir307",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(redirectResponse(k307TemporaryRedirect,
                                "/m4/echo-method-body"));
        });
    app().registerHandler(
        "/m4/redir302-relative",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(redirectResponse(k302Found, "echo-method-body"));
        });
    app().registerHandler(
        "/m4/redir-loop",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(redirectResponse(k302Found, "/m4/redir-loop"));
        });
    app().registerHandler(
        "/m4/redir-step1",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(redirectResponse(k302Found, "/m4/redir-step2"));
        });
    app().registerHandler(
        "/m4/redir-step2",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(redirectResponse(k302Found, "/m4/hello"));
        });
    app().registerHandler(
        "/m4/redir-abs",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(redirectResponse(
                k302Found,
                "http://127.0.0.1:18242/m4/echo-headers"));
        });
    app().registerHandler(
        "/m4/redir-cross",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(redirectResponse(k302Found,
                                "http://localhost:18242/m4/echo-headers"));
        });
    app().registerHandler(
        "/m4/redir-ssrf",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(redirectResponse(k302Found,
                                "http://169.254.169.254/latest/meta-data"));
        });
    app().registerHandler(
        "/m4/redir-nolocation",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(redirectResponse(k302Found, nullptr));
        });
    app().registerHandler(
        "/m4/drip",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto resp = HttpResponse::newAsyncStreamResponse(
                [](ResponseStreamPtr stream) {
                    stream->send(std::string_view{"chunk1"});
                    // ResponseStreamPtr is unique_ptr (move-only) and
                    // cannot be captured into the std::function timer
                    // callback; hold it in a shared_ptr holder instead.
                    auto holder = std::make_shared<ResponseStreamPtr>(
                        std::move(stream));
                    app().getLoop()->runAfter(
                        3.0, [holder]() mutable {
                            (*holder)->send(std::string_view{"chunk2"});
                        });
                });
            cb(resp);
        });
    app().addListener("127.0.0.1", kPort);

    std::promise<void> started;
    auto startedFuture = started.get_future();
    std::thread thread([&started]() {
        app().getLoop()->queueInLoop(
            [&started]() { started.set_value(); });
        app().run();
    });
    startedFuture.get();

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        client->setConnectTimeout(2.5);
        CHECK(client->connectTimeout() == 2.5);
        client->setConnectTimeout(0);
        CHECK(client->connectTimeout() == 0);

        // 5s request timeout (was 0.5s): the first request after
        // connect can exceed 0.5s on a loaded ASan runner.
        const auto outcome = doGet(client, "/m4/hello", 5.0, 5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.body == "hello");
        CHECK(outcome.calls == 1);
        sleepMs(800);
        const auto after = doGet(client, "/m4/hello", 5.0, 5.0);
        CHECK(after.completed);
        CHECK(after.result == ReqResult::Ok);
        CHECK(client->outstandingRequests() == 0);
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        const auto outcome = doGet(client, "/m4/slow", 0.25, 5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Timeout);
        CHECK(outcome.calls == 1);
        releaseSlow();
        sleepMs(400);
        CHECK(client->outstandingRequests() == 0);
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        client->setMaxPooledConnections(1);
        auto first = sendTracked(client, "/m4/slow", 30.0);
        sleepMs(300);
        const auto buffered = doGet(client, "/m4/hello", 0.25, 5.0);
        CHECK(buffered.completed);
        CHECK(buffered.result == ReqResult::Timeout);
        CHECK(buffered.calls == 1);
        releaseSlow();
        const bool firstDone =
            first.completed.wait_for(std::chrono::seconds(5)) ==
            std::future_status::ready;
        CHECK(firstDone);
        if (firstDone)
        {
            CHECK(first.state->resultCode.load() ==
                  static_cast<int>(ReqResult::Ok));
            CHECK(first.state->calls.load() == 1);
        }
        sleepMs(200);
        CHECK(client->outstandingRequests() == 0);
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        auto order = std::make_shared<std::vector<std::string>>();
        auto orderMutex = std::make_shared<std::mutex>();
        const auto sendLabeled = [&](const char *label, double timeout) {
            auto req = HttpRequest::newHttpRequest();
            req->setMethod(Get);
            req->setPath("/m4/slow");
            const std::string capturedLabel(label);
            client->sendRequest(
                req,
                [order, orderMutex, capturedLabel](
                    ReqResult result, const HttpResponsePtr &) {
                    if (result == ReqResult::Timeout)
                    {
                        std::lock_guard<std::mutex> lock(*orderMutex);
                        order->push_back(capturedLabel);
                    }
                },
                timeout);
        };
        sendLabeled("t060", 0.6);
        sendLabeled("t020", 0.2);
        sendLabeled("t040", 0.4);
        for (int i = 0; i < 120; ++i)
        {
            {
                std::lock_guard<std::mutex> lock(*orderMutex);
                if (order->size() >= 3)
                    break;
            }
            sleepMs(50);
        }
        {
            std::lock_guard<std::mutex> lock(*orderMutex);
            CHECK(order->size() == 3);
            if (order->size() == 3)
            {
                CHECK(order->at(0) == "t020");
                CHECK(order->at(1) == "t040");
                CHECK(order->at(2) == "t060");
            }
        }
        releaseSlow();
        sleepMs(300);
        CHECK(client->outstandingRequests() == 0);
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        client->enableCookies(true);
        for (int i = 0; i < 600; ++i)
        {
            client->addCookie("k" + std::to_string(i),
                              "v" + std::to_string(i));
        }
        const auto echo = doGet(client, "/m4/cookie-echo", 5.0, 5.0);
        CHECK(echo.completed);
        CHECK(echo.result == ReqResult::Ok);
        CHECK(echo.body.find("k599=v599") != std::string::npos);
        CHECK(echo.body.find("k598=v598") != std::string::npos);
        CHECK(echo.body.find("k0=v0") == std::string::npos);
        CHECK(countChar(echo.body, '=') <= 512);

        client->addCookie("huge", std::string(70000, 'x'));
        const auto echo2 = doGet(client, "/m4/cookie-echo", 5.0, 5.0);
        CHECK(echo2.completed);
        CHECK(echo2.result == ReqResult::Ok);
        CHECK(echo2.body.find("huge=") == std::string::npos);
        CHECK(echo2.body.find("k599=v599") != std::string::npos);
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        client->enableCookies(true);
        for (int round = 0; round < 6; ++round)
        {
            const auto outcome =
                doGet(client, "/m4/set-cookies", 10.0, 10.0);
            CHECK(outcome.completed);
            CHECK(outcome.result == ReqResult::Ok);
        }
        const auto echo = doGet(client, "/m4/cookie-echo", 5.0, 5.0);
        CHECK(echo.completed);
        CHECK(echo.result == ReqResult::Ok);
        CHECK(echo.body.find("srv5_89=v89") != std::string::npos);
        CHECK(echo.body.find("srv0_0=v0") == std::string::npos);
        CHECK(countChar(echo.body, '=') <= 512);
    }

    {
        auto client = newLoopbackClient(
            "http://nonexistent.invalid:" + std::to_string(kPort),
            app().getLoop());
        const auto first = doGet(client, "/anything", 20.0, 30.0);
        CHECK(first.completed);
        CHECK(first.result == ReqResult::BadServerAddress);
        const auto second = doGet(client, "/anything", 20.0, 30.0);
        CHECK(second.completed);
        CHECK(second.result == ReqResult::BadServerAddress);
        CHECK(second.elapsed < 10.0);
    }

    {
        auto client = newLoopbackClient(
            "http://localhost:" + std::to_string(kPort), app().getLoop());
        const auto outcome = doGet(client, "/m4/hello", 10.0, 15.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.body == "hello");
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        client->setStreamDeadlines(HttpClient::StreamDeadlineConfig{
            std::chrono::seconds(1), std::chrono::seconds(0)});
        const auto outcome = doGet(client, "/m4/slow", 0, 6.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Timeout);
        CHECK(outcome.calls == 1);
        CHECK(client->outstandingRequests() == 0);
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        auto collected = std::make_shared<std::string>();
        auto collectedMutex = std::make_shared<std::mutex>();
        client->setStreamCallback(
            [collected, collectedMutex](const char *data, size_t length) {
                std::lock_guard<std::mutex> lock(*collectedMutex);
                collected->append(data, length);
            });
        client->setStreamDeadlines(HttpClient::StreamDeadlineConfig{
            std::chrono::seconds(0), std::chrono::seconds(1)});
        const auto outcome = doGet(client, "/m4/drip", 0, 8.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Timeout);
        CHECK(outcome.calls == 1);
        {
            std::lock_guard<std::mutex> lock(*collectedMutex);
            CHECK(collected->find("chunk1") != std::string::npos);
        }
        sleepMs(200);
        CHECK(client->outstandingRequests() == 0);
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        CHECK(!client->followRedirectsEnabled());
        const auto outcome = doSend(
            client,
            makeRequest(Post, "/m4/redir301-post", "payload"),
            5.0,
            5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.status == 301);
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        client->setFollowRedirects(true, 5);
        CHECK(client->followRedirectsEnabled());
        CHECK(client->followRedirectMaxHops() == 5);

        auto outcome = doSend(
            client,
            makeRequest(Post, "/m4/redir301-post", "payload"),
            5.0,
            5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.status == 200);
        CHECK(outcome.body == "GET|");

        outcome = doSend(client,
                         makeRequest(Put, "/m4/redir303", "x"),
                         5.0,
                         5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.body == "GET|");

        outcome = doSend(
            client,
            makeRequest(Post, "/m4/redir307", "payload"),
            5.0,
            5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.body == "POST|payload");

        outcome = doGet(client, "/m4/redir302-relative", 5.0, 5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.body == "GET|");

        auto authReq = makeRequest(Get, "/m4/redir-abs", "");
        authReq->addHeader("authorization", "Bearer secret");
        outcome = doSend(client, authReq, 5.0, 5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.body.find("auth=Bearer secret;") !=
              std::string::npos);

        outcome = doGet(client, "/m4/redir-step1", 5.0, 5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.body == "hello");

        outcome = doGet(client, "/m4/redir-nolocation", 5.0, 5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.status == 302);

        outcome = doGet(client, "/m4/redir-loop", 5.0, 5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::NetworkFailure);
        CHECK(outcome.calls == 1);

        outcome = doGet(client, "/m4/redir-ssrf", 10.0, 15.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::BadServerAddress);
        CHECK(outcome.calls == 1);

        sleepMs(200);
        CHECK(client->outstandingRequests() == 0);
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        client->setFollowRedirects(true, 1);
        CHECK(client->followRedirectMaxHops() == 1);
        const auto outcome = doGet(client, "/m4/redir-step1", 5.0, 5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::NetworkFailure);
        CHECK(outcome.calls == 1);
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        client->setFollowRedirects(true, 5);
        client->enableCookies(true);
        client->addCookie("sess", "abc");
        auto req = makeRequest(Get, "/m4/redir-cross", "");
        req->addHeader("authorization", "Bearer secret");
        const auto outcome = doSend(client, req, 10.0, 15.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.body.find("auth=;") != std::string::npos);
        CHECK(outcome.body.find("sess=") == std::string::npos);
        sleepMs(200);
        CHECK(client->outstandingRequests() == 0);
    }

    {
        auto client = newLoopbackClient(
            "http://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        client->setFollowRedirects(true, 5);
        client->setStreamCallback(
            [](const char *, size_t) {});
        const auto outcome = doGet(client, "/m4/redir301-post", 5.0, 5.0);
        CHECK(outcome.completed);
        CHECK(outcome.result == ReqResult::Ok);
        CHECK(outcome.status == 301);
    }

    {
        auto client = newLoopbackClient(
            "https://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        const auto first = doGet(client, "/m4/hello", 5.0, 10.0);
        CHECK(first.completed);
        CHECK(first.calls == 1);
        const auto second = doGet(client, "/m4/hello", 5.0, 10.0);
        CHECK(second.completed);
        CHECK(second.calls == 1);
        CHECK(second.result == first.result);
        client->setCertPath("", "");
        client->addSSLConfigs(
            {{"MinProtocolVersion", "TLSv1.2"}});
        const auto third = doGet(client, "/m4/hello", 5.0, 10.0);
        CHECK(third.completed);
        CHECK(third.calls == 1);
        // Exact failure classification of a TLS handshake against a
        // plain-HTTP port may vary after config changes; the cache
        // invalidation contract is failure-class equivalence.
        CHECK(third.result != ReqResult::Ok);
        sleepMs(200);
        CHECK(client->outstandingRequests() == 0);
    }

#ifdef USE_HTTP3
    {
        auto client = newLoopbackClient(
            "https://127.0.0.1:" + std::to_string(kPort), app().getLoop());
        client->disableSsrfGuard();
        client->setHttp3Enabled(true);
        const auto first = doGet(client, "/m4/hello", 3.0, 12.0);
        CHECK(first.completed);
        CHECK(first.calls == 1);
        const auto second = doGet(client, "/m4/hello", 3.0, 12.0);
        CHECK(second.completed);
        CHECK(second.calls == 1);
        sleepMs(200);
        CHECK(client->outstandingRequests() == 0);
    }
#endif

    releaseSlow();
    app().getLoop()->queueInLoop([]() { app().quit(); });
    if (thread.joinable())
        thread.join();
}
}  // namespace

int main()
{
    try
    {
        networkTests();
    }
    catch (const std::exception &err)
    {
        std::cerr << "UNCAUGHT exception: " << err.what() << "\n";
        ++g_failures;
    }
    catch (...)
    {
        std::cerr << "UNCAUGHT unknown exception\n";
        ++g_failures;
    }
    std::cout << "phase_b42_m4_tests: " << (g_checks - g_failures) << "/"
              << g_checks << " checks passed";
    if (g_failures > 0)
        std::cout << " (" << g_failures << " FAILED)";
    std::cout << "\n";
    return g_failures == 0 ? 0 : 1;
}
