// drogon_bench - reproducible benchmark driver for drogon-web.
//
// Modes:
//   server    HTTP/1.1 + WebSocket echo server used as the bench target.
//             Endpoints: GET / -> "ok", GET /json, POST /echo (body echo),
//             POST /upload (counts body bytes), GET /big?bytes=N,
//             WS /echo (echoes every message back with the same type).
//   client    Async HTTP client load generator against any HTTP server
//             (drogon, nginx, ... on the same host): fixed total requests,
//             bounded in-flight window, latency percentiles, errors,
//             process peak RSS and CPU time.
//   wsclient  Ping-pong WebSocket load generator (send next message only
//             after the echo of the previous one, per connection).
//   db        SQLite3 ORM throughput: sync inserts, primary-key selects
//             and transactional batch inserts, each timed separately.
//   redis     Redis SET/GET throughput through the sync client API.
//
// Every mode prints one "key=value" summary block at the end so results
// can be captured and compared across runs and machines. Numbers are
// only meaningful for identical hardware, compiler, payload and load;
// see benchmarks/README.md.

#include <drogon/drogon.h>
#include <drogon/WebSocketClient.h>
#include <drogon/WebSocketConnection.h>
#include <drogon/WebSocketController.h>
#include <drogon/security/SsrfGuard.h>
#include <drogon/config.h>
#include <ultrantor/http/HttpClient.h>
#include <ultrantor/http/HttpServer.h>
#include <ultrantor/net/EventLoopThread.h>
#include <ultrantor/net/EventLoopThreadPool.h>
#include <ultrantor/net/InetAddress.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if USE_SQLITE3
#include <drogon/orm/DbClient.h>
#endif
#if defined(USE_REDIS)
#include <drogon/nosql/RedisClient.h>
#endif
#if defined(__linux__)
#include <sys/resource.h>
#endif

namespace
{

using Clock = std::chrono::steady_clock;

struct Options
{
    std::string mode{"client"};
    std::string host{"127.0.0.1"};
    uint16_t port{18080};
    std::string path{"/"};
    std::string method{"GET"};
    std::string body;
    size_t bodySize{0};
    long long requests{10000};
    // -1 selects the default: min(1000, requests/10) warmup requests.
    long long warmup{-1};
    long long concurrency{50};
    long long loops{4};
    long long clients{10};
    long long messages{1000};
    long long ops{10000};
    double timeoutSeconds{30.0};
    size_t threads{0};
    std::string dbFile{"drogon_bench.db"};
};

Options parseOptions(int argc, char *argv[])
{
    Options opt;
    if (argc > 1)
        opt.mode = argv[1];
    for (int i = 2; i < argc; ++i)
    {
        std::string_view arg{argv[i]};
        const auto eq = arg.find('=');
        if (eq == std::string_view::npos)
            continue;
        const std::string_view key = arg.substr(0, eq);
        const std::string_view value = arg.substr(eq + 1);
        auto setStr = [&value](std::string &dst) { dst.assign(value); };
        if (key == "--host")
            setStr(opt.host);
        else if (key == "--port")
            opt.port = static_cast<uint16_t>(std::stoul(std::string{value}));
        else if (key == "--path")
            setStr(opt.path);
        else if (key == "--method")
            setStr(opt.method);
        else if (key == "--body")
            setStr(opt.body);
        else if (key == "--body-size")
            opt.bodySize = std::stoull(std::string{value});
        else if (key == "--warmup")
            opt.warmup = std::stoll(std::string{value});
        else if (key == "--requests")
            opt.requests = std::stoll(std::string{value});
        else if (key == "--request")
            opt.requests = std::stoll(std::string{value});
        else if (key == "--concurrency")
            opt.concurrency = std::stoll(std::string{value});
        else if (key == "--loops")
            opt.loops = std::stoll(std::string{value});
        else if (key == "--clients")
            opt.clients = std::stoll(std::string{value});
        else if (key == "--messages")
            opt.messages = std::stoll(std::string{value});
        else if (key == "--ops")
            opt.ops = std::stoll(std::string{value});
        else if (key == "--timeout")
            opt.timeoutSeconds = std::stod(std::string{value});
        else if (key == "--threads")
            opt.threads = std::stoull(std::string{value});
        else if (key == "--file" || key == "--db")
            setStr(opt.dbFile);
    }
    if (opt.bodySize > 0)
        opt.body.assign(opt.bodySize, 'x');
    else if (!opt.body.empty())
        opt.bodySize = opt.body.size();
    return opt;
}

void printResourceUsage(const char *label)
{
#if defined(__linux__)
    struct rusage ru {};
    if (getrusage(RUSAGE_SELF, &ru) == 0)
    {
        const double cpuSeconds =
            ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 +
            ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
        std::printf("%s.peak_rss_kb=%ld\n", label, ru.ru_maxrss);
        std::printf("%s.cpu_seconds=%.3f\n", label, cpuSeconds);
    }
#else
    std::printf("%s.peak_rss_kb=n/a\n", label);
    std::printf("%s.cpu_seconds=n/a\n", label);
#endif
}

void printPercentiles(const char *label,
                      const std::vector<uint64_t> &latenciesUs,
                      double elapsedSeconds,
                      long long total,
                      long long errors)
{
    std::vector<uint64_t> sorted = latenciesUs;
    std::sort(sorted.begin(), sorted.end());
    auto pct = [&sorted](double p) -> uint64_t {
        if (sorted.empty())
            return 0;
        size_t idx = static_cast<size_t>(p * static_cast<double>(
                                              sorted.size() - 1));
        return sorted[idx];
    };
    const double rps =
        elapsedSeconds > 0 ? static_cast<double>(total) / elapsedSeconds : 0;
    std::printf("%s.requests=%lld\n", label, total);
    std::printf("%s.errors=%lld\n", label, errors);
    std::printf("%s.elapsed_seconds=%.3f\n", label, elapsedSeconds);
    std::printf("%s.requests_per_second=%.1f\n", label, rps);
    std::printf("%s.latency_us.p50=%llu\n", label,
                static_cast<unsigned long long>(pct(0.50)));
    std::printf("%s.latency_us.p95=%llu\n", label,
                static_cast<unsigned long long>(pct(0.95)));
    std::printf("%s.latency_us.p99=%llu\n", label,
                static_cast<unsigned long long>(pct(0.99)));
    std::printf("%s.latency_us.max=%llu\n", label,
                static_cast<unsigned long long>(
                    sorted.empty() ? 0 : sorted.back()));
    printResourceUsage(label);
    std::fflush(stdout);
}

uint64_t elapsedUs(Clock::time_point start, Clock::time_point end)
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(end - start)
            .count());
}

// ---------------------------------------------------------------- server

class BenchWsController : public drogon::WebSocketController<BenchWsController>
{
  public:
    void handleNewMessage(const drogon::WebSocketConnectionPtr &conn,
                          std::string &&message,
                          const drogon::WebSocketMessageType &type) override
    {
        const auto echoType =
            type == drogon::WebSocketMessageType::Binary
                ? drogon::WebSocketMessageType::Binary
                : drogon::WebSocketMessageType::Text;
        conn->send(std::string_view{message}, echoType);
    }
    void handleNewConnection(const drogon::HttpRequestPtr &,
                             const drogon::WebSocketConnectionPtr &) override
    {
    }
    void handleConnectionClosed(
        const drogon::WebSocketConnectionPtr &) override
    {
    }

    WS_PATH_LIST_BEGIN
    WS_PATH_ADD("/echo");
    WS_PATH_LIST_END
};

int runServer(const Options &opt)
{
    auto &app = drogon::app();
    const size_t threads = opt.threads == 0
                               ? std::max<size_t>(
                                     2,
                                     std::thread::hardware_concurrency())
                               : opt.threads;
    app.setThreadNum(threads);
    app.enableReusePort();
    // Media-upload measurements exceed the 1 MiB default body cap.
    app.setClientMaxBodySize(256 * 1024 * 1024);
    app.setClientMaxMemoryBodySize(256 * 1024 * 1024);
    app.addListener("0.0.0.0", opt.port);

    app.registerHandler(
        "/",
        [](const drogon::HttpRequestPtr &,
           std::function<void(const drogon::HttpResponsePtr &)> &&cb) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setBody("ok");
            cb(resp);
        },
        {drogon::Get});
    app.registerHandler(
        "/json",
        [](const drogon::HttpRequestPtr &,
           std::function<void(const drogon::HttpResponsePtr &)> &&cb) {
            drogon::JsonValue body(drogon::JsonValue::Type::Object);
            body["hello"] = drogon::JsonValue("world");
            body["n"] = drogon::JsonValue(42);
            cb(drogon::HttpResponse::newHttpJsonResponse(std::move(body)));
        },
        {drogon::Get});
    app.registerHandler(
        "/echo",
        [](const drogon::HttpRequestPtr &req,
           std::function<void(const drogon::HttpResponsePtr &)> &&cb) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setBody(std::string{req->getBody()});
            cb(resp);
        },
        {drogon::Post, drogon::Put});
    app.registerHandler(
        "/upload",
        [](const drogon::HttpRequestPtr &req,
           std::function<void(const drogon::HttpResponsePtr &)> &&cb) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeString("text/plain");
            resp->setBody(std::to_string(req->getBody().size()));
            cb(resp);
        },
        {drogon::Post, drogon::Put});
    app.registerHandler(
        "/big",
        [](const drogon::HttpRequestPtr &req,
           std::function<void(const drogon::HttpResponsePtr &)> &&cb) {
            size_t bytes = 1024;
            try
            {
                const std::string text = req->getParameter("bytes");
                if (!text.empty())
                    bytes = std::stoull(text);
            }
            catch (...)
            {
            }
            bytes = (std::min)(bytes, static_cast<size_t>(16 * 1024 * 1024));
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setBody(std::string(bytes, 'x'));
            cb(resp);
        },
        {drogon::Get});

    std::printf("drogon_bench server listening port=%u threads=%zu\n",
                static_cast<unsigned>(opt.port),
                threads);
    std::fflush(stdout);
    app.run();
    return 0;
}

// ---------------------------------------------------------------- client

struct HttpClientState
{
    std::atomic<long long> issued{0};
    std::atomic<long long> completed{0};
    std::atomic<long long> errors{0};
    std::vector<uint64_t> latenciesUs;
    std::vector<Clock::time_point> starts;
    long long total{0};
    long long window{1};
    drogon::HttpClientPtr client;
    ultrantor::EventLoop *loop{nullptr};
    std::string path;
    drogon::HttpMethod method{drogon::Get};
    std::string body;
    double timeoutSeconds{30.0};
    std::shared_ptr<std::promise<void>> done;
};

void issueMore(const std::shared_ptr<HttpClientState> &st)
{
    while (true)
    {
        const long long issued = st->issued.load(std::memory_order_relaxed);
        const long long completed =
            st->completed.load(std::memory_order_relaxed);
        if (issued >= st->total || issued - completed >= st->window)
            return;
        const long long seq =
            st->issued.fetch_add(1, std::memory_order_relaxed);
        if (seq >= st->total)
            return;
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(st->method);
        const auto qpos = st->path.find('?');
        if (qpos == std::string::npos)
        {
            req->setPath(st->path);
        }
        else
        {
            req->setPath(st->path.substr(0, qpos));
            const std::string query = st->path.substr(qpos + 1);
            size_t start = 0;
            while (start < query.size())
            {
                const auto amp = query.find('&', start);
                const std::string pair =
                    query.substr(start, amp == std::string::npos
                                            ? std::string::npos
                                            : amp - start);
                const auto eq = pair.find('=');
                if (eq != std::string::npos)
                {
                    req->setQueryParameter(pair.substr(0, eq),
                                           pair.substr(eq + 1));
                }
                if (amp == std::string::npos)
                    break;
                start = amp + 1;
            }
        }
        if (!st->body.empty())
            // HttpRequest::setBody(const std::string &) copies into
            // the request; no string_view body API exists. st->body
            // outlives every issued request (st is held by each
            // callback until completion), so a future view-based
            // setter could drop this per-request copy safely.
            req->setBody(st->body);
        // Stamp after bench-side request construction so latency
        // excludes generator overhead; client queueing inside
        // sendRequest is included.
        st->starts[static_cast<size_t>(seq)] = Clock::now();
        st->client->sendRequest(
            req,
            [st, seq](drogon::ReqResult result,
                      const drogon::HttpResponsePtr &resp) {
                const auto us = elapsedUs(
                    st->starts[static_cast<size_t>(seq)], Clock::now());
                st->latenciesUs[static_cast<size_t>(seq)] = us;
                if (result != drogon::ReqResult::Ok || !resp ||
                    resp->statusCode() != drogon::HttpStatusCode::k200OK)
                {
                    st->errors.fetch_add(1, std::memory_order_relaxed);
                }
                const long long doneNow =
                    st->completed.fetch_add(1, std::memory_order_acq_rel) + 1;
                if (doneNow >= st->total)
                {
                    // Signal completion only; the worker thread stops
                    // the loop after destroying the client (whose
                    // destructor queues work on the loop).
                    st->done->set_value();
                    return;
                }
                issueMore(st);
            },
            st->timeoutSeconds);
    }
}

drogon::HttpMethod benchMethod(const std::string &method)
{
    if (method == "POST")
        return drogon::Post;
    if (method == "PUT")
        return drogon::Put;
    if (method == "DELETE")
        return drogon::Delete;
    if (method == "HEAD")
        return drogon::Head;
    return drogon::Get;
}

int runClient(const Options &opt)
{
    // One worker = one loop thread + one HttpClient (this mirrors
    // drogon_ctl/press.cc). A single client object is capped by its
    // connection pool (8 by default) and one loop thread, which would
    // make the bench measure the client instead of the server.
    const long long loopCount = (std::max)(1LL, opt.loops);
    struct WorkerOutcome
    {
        std::vector<uint64_t> latenciesUs;
        long long errors{0};
    };
    // Warmup is issued and discarded before the timed phase so
    // thread/loop startup, connection establishment and pool ramp
    // do not contaminate the reported numbers. Default total:
    // min(1000, requests/10); --warmup=N overrides (0 disables).
    const long long totalWarmup =
        opt.warmup >= 0 ? opt.warmup
                        : (std::min)(1000LL, opt.requests / 10);
    std::vector<long long> quotas;
    std::vector<long long> warmupQuotas;
    for (long long i = 0; i < loopCount; ++i)
    {
        const long long quota =
            opt.requests / loopCount + (i < opt.requests % loopCount ? 1 : 0);
        const long long warmupQuota =
            totalWarmup / loopCount +
            (i < totalWarmup % loopCount ? 1 : 0);
        if (quota > 0)
        {
            quotas.push_back(quota);
            warmupQuotas.push_back(warmupQuota);
        }
    }
    if (quotas.empty())
    {
        quotas.push_back(0);
        warmupQuotas.push_back(0);
    }
    const long long workers = static_cast<long long>(quotas.size());
    const long long windowPerWorker =
        (std::max)(1LL, (opt.concurrency + workers - 1) / workers);

    // Timed-phase barrier: every worker finishes warmup, then the
    // last arrival stamps phaseStart and releases all workers.
    std::mutex barrierMutex;
    std::condition_variable barrierCv;
    long long barrierArrived{0};
    Clock::time_point phaseStart{};

    std::vector<WorkerOutcome> outcomes(quotas.size());
    std::vector<std::thread> threads;
    for (size_t w = 0; w < quotas.size(); ++w)
    {
        threads.emplace_back([&opt,
                              &outcomes,
                              &warmupQuotas,
                              &barrierMutex,
                              &barrierCv,
                              &barrierArrived,
                              &phaseStart,
                              w,
                              windowPerWorker,
                              quotas,
                               workers]() {
            // Declaration order is lifetime order: elt is declared first
            // so it is destroyed LAST. HttpClientImpl's destructor calls
            // queueInLoop on its loop, so the client state must die
            // before the loop thread (ASan heap-use-after-free otherwise).
            ultrantor::EventLoopThread elt{"drogon-bench-client"};
            auto st = std::make_shared<HttpClientState>();
            st->total = quotas[w];
            st->window = windowPerWorker;
            st->path = opt.path;
            st->body = opt.body;
            st->timeoutSeconds = opt.timeoutSeconds;
            st->method = benchMethod(opt.method);
            elt.run();
            st->loop = elt.getLoop();
            st->client = drogon::HttpClient::newHttpClient(opt.host, opt.port,
                                                           false, st->loop);
            const auto pooled = static_cast<size_t>(
                (std::max)(8LL, windowPerWorker + 4));
            st->client->setMaxPooledConnections(pooled);
            // Benchmark targets are operator-configured loopback
            // servers; opt into the tiered policy explicitly (the
            // strict SSRF default would block every request).
            {
                drogon::security::SsrfPolicy benchPolicy;
                benchPolicy.blockPrivate = false;
                benchPolicy.blockLoopback = false;
                st->client->setSsrfPolicy(benchPolicy);
            }
            st->client->setMaxIdleConnections((std::max)(size_t{4},
                                                         pooled / 2));
            // One full run (warmup or timed) on this worker's loop:
            // resets all counters/timers, issues exactly quota
            // requests, blocks until the last one completes.
            const auto runPhase = [st](long long quota) {
                if (quota == 0)
                    return;
                st->total = quota;
                st->issued.store(0, std::memory_order_relaxed);
                st->completed.store(0, std::memory_order_relaxed);
                st->errors.store(0, std::memory_order_relaxed);
                st->latenciesUs.assign(static_cast<size_t>(quota), 0);
                st->starts.assign(static_cast<size_t>(quota),
                                  Clock::now());
                st->done = std::make_shared<std::promise<void>>();
                auto doneFuture = st->done->get_future();
                st->loop->queueInLoop([st]() { issueMore(st); });
                doneFuture.get();
            };
            runPhase(warmupQuotas[w]);
            {
                std::unique_lock<std::mutex> lock(barrierMutex);
                if (++barrierArrived == workers)
                    phaseStart = Clock::now();
                barrierCv.notify_all();
                barrierCv.wait(lock, [&barrierArrived, workers]() {
                    return barrierArrived == workers;
                });
            }
            runPhase(quotas[w]);
            outcomes[w].latenciesUs = std::move(st->latenciesUs);
            outcomes[w].errors = st->errors.load();
            // Destroy client and state while the loop is still running
            // (their destructors queue work on it), then stop the loop.
            // elt is declared first, so joining happens at scope exit.
            st->client.reset();
            st.reset();
            elt.getLoop()->quit();
        });
    }
    for (auto &thread : threads)
        thread.join();
    // Timed window starts at the post-warmup barrier release, not
    // at thread spawn.
    const double elapsed =
        std::chrono::duration<double>(Clock::now() - phaseStart).count();

    std::vector<uint64_t> allLatencies;
    allLatencies.reserve(static_cast<size_t>(opt.requests));
    long long errors = 0;
    for (auto &outcome : outcomes)
    {
        errors += outcome.errors;
        allLatencies.insert(allLatencies.end(),
                            outcome.latenciesUs.begin(),
                            outcome.latenciesUs.end());
    }
    std::printf("http.client.warmup_requests=%lld\n", totalWarmup);
    std::printf(
        "http.client.methodology=warmup-excluded separate-process "
        "client/server; same-host runs contend for cores - pin cores "
        "or use separate hosts for publication-grade numbers\n");
    printPercentiles("http.client", allLatencies, elapsed, opt.requests,
                     errors);
    return errors == 0 ? 0 : 1;
}

// ---------------------------------------------------------------- wsclient

struct WsState
{
    long long perConnection{0};
    long long totalClients{0};
    std::atomic<long long> finishedConnections{0};
    std::atomic<long long> errors{0};
    std::atomic<bool> signalled{false};
    // Written only on the client loop thread; read after the watchdog
    // thread has been joined.
    std::vector<uint64_t> latenciesUs;
    ultrantor::EventLoop *loop{nullptr};
    std::shared_ptr<std::promise<void>> done;
};

struct WsConnectionState
{
    // Anchors the client object for the whole connection lifetime.
    drogon::WebSocketClientPtr client;
    drogon::WebSocketConnectionPtr conn;
    long long sent{0};
    long long received{0};
    Clock::time_point lastSend;
    bool finished{false};
};

void wsSendNext(const std::shared_ptr<WsConnectionState> &cs,
                const std::shared_ptr<WsState> &st)
{
    if (cs->finished || !cs->conn || cs->sent >= st->perConnection)
        return;
    cs->lastSend = Clock::now();
    ++cs->sent;
    static const std::string payload(64, 'x');
    cs->conn->send(std::string_view{payload},
                   drogon::WebSocketMessageType::Text);
}

void wsSignalDoneIfComplete(const std::shared_ptr<WsState> &st)
{
    if (st->finishedConnections.load(std::memory_order_acquire) >=
            st->totalClients &&
        !st->signalled.exchange(true, std::memory_order_acq_rel))
    {
        // Signal only; runWsClient stops the loop after teardown.
        st->done->set_value();
    }
}

void wsFinishConnection(const std::shared_ptr<WsConnectionState> &cs,
                        const std::shared_ptr<WsState> &st,
                        bool failed)
{
    if (cs->finished)
        return;
    cs->finished = true;
    if (failed)
        st->errors.fetch_add(1, std::memory_order_relaxed);
    if (cs->conn)
        cs->conn->shutdown();
    st->finishedConnections.fetch_add(1, std::memory_order_acq_rel);
    wsSignalDoneIfComplete(st);
}

int runWsClient(const Options &opt)
{
    // elt declared first so it is destroyed last: WebSocketClient
    // teardown may queue work on the loop, which must outlive it.
    ultrantor::EventLoopThread elt{"drogon-bench-ws"};
    auto st = std::make_shared<WsState>();
    st->perConnection = opt.messages;
    st->totalClients = opt.clients;
    st->done = std::make_shared<std::promise<void>>();
    st->latenciesUs.reserve(static_cast<size_t>(opt.clients * opt.messages));

    elt.run();
    st->loop = elt.getLoop();
    auto doneFuture = st->done->get_future();
    const auto wallStart = Clock::now();

    std::vector<std::shared_ptr<WsConnectionState>> allStates;
    for (long long i = 0; i < opt.clients; ++i)
    {
        auto cs = std::make_shared<WsConnectionState>();
        allStates.push_back(cs);
        auto wsClient = drogon::WebSocketClient::newWebSocketClient(
            opt.host, opt.port, false, st->loop);
        cs->client = wsClient;
        wsClient->setMessageHandler(
            [cs, st](std::string &&,
                     const drogon::WebSocketClientPtr &,
                     const drogon::WebSocketMessageType &) {
                if (cs->finished)
                    return;
                st->latenciesUs.push_back(
                    elapsedUs(cs->lastSend, Clock::now()));
                ++cs->received;
                if (cs->received >= st->perConnection)
                {
                    wsFinishConnection(cs, st, false);
                    return;
                }
                wsSendNext(cs, st);
            });
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath(opt.path.empty() ? "/echo" : opt.path);
        wsClient->connectToServer(
            req,
            [cs, st](drogon::ReqResult result,
                     const drogon::HttpResponsePtr &,
                     const drogon::WebSocketClientPtr &connected) {
                if (result != drogon::ReqResult::Ok || !connected)
                {
                    wsFinishConnection(cs, st, true);
                    return;
                }
                cs->conn = connected->getConnection();
                wsSendNext(cs, st);
            });
    }

    // Completion is signalled by the last finishing connection on the
    // loop thread. This watchdog only bounds the run: if the overall
    // timeout expires first, it records one error and ends the run.
    std::thread watchdog([st, opt, wallStart]() {
        while (!st->signalled.load(std::memory_order_acquire))
        {
            const double elapsed =
                std::chrono::duration<double>(Clock::now() - wallStart)
                    .count();
            if (elapsed > opt.timeoutSeconds)
            {
                st->errors.fetch_add(1, std::memory_order_relaxed);
                if (!st->signalled.exchange(true, std::memory_order_acq_rel))
                {
                    st->done->set_value();
                }
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });

    doneFuture.get();
    watchdog.join();
    const double elapsed =
        std::chrono::duration<double>(Clock::now() - wallStart).count();
    auto latenciesUs = std::move(st->latenciesUs);
    const long long total = static_cast<long long>(latenciesUs.size());
    const long long errors = st->errors.load();
    // Stop clients and release per-connection state while the loop is
    // still running, then stop the loop itself.
    for (auto &cs : allStates)
    {
        if (cs->client)
            cs->client->stop();
    }
    allStates.clear();
    st.reset();
    elt.getLoop()->quit();
    std::printf(
        "websocket.client.methodology=single client loop thread; "
        "same-host runs contend for cores - pin cores or use "
        "separate hosts for publication-grade numbers\n");
    printPercentiles("websocket.client", latenciesUs, elapsed, total,
                     errors);
    return errors == 0 ? 0 : 1;
}

// ---------------------------------------------------------------- db

int runDb(const Options &opt)
{
#if USE_SQLITE3
    const auto wallStart = Clock::now();
    auto client = drogon::orm::DbClient::newSqlite3Client(opt.dbFile, 1);
    client->execSqlSync("DROP TABLE IF EXISTS drogon_bench");
    client->execSqlSync(
        "CREATE TABLE drogon_bench(id INTEGER PRIMARY KEY, v TEXT NOT NULL)");

    const auto t0 = Clock::now();
    for (long long i = 0; i < opt.ops; ++i)
    {
        client->execSqlSync("INSERT INTO drogon_bench(id,v) VALUES(?,?)",
                            static_cast<int64_t>(i), std::string("value"));
    }
    const double insertSecs =
        std::chrono::duration<double>(Clock::now() - t0).count();
    std::printf("db.sqlite.insert_sync.ops=%lld\n", opt.ops);
    std::printf("db.sqlite.insert_sync.per_second=%.1f\n",
                insertSecs > 0 ? static_cast<double>(opt.ops) / insertSecs
                               : 0.0);

    const auto t1 = Clock::now();
    long long found = 0;
    for (long long i = 0; i < opt.ops; ++i)
    {
        auto rows = client->execSqlSync(
            "SELECT v FROM drogon_bench WHERE id=?", static_cast<int64_t>(i));
        if (rows.size() == 1)
            ++found;
    }
    const double selectSecs =
        std::chrono::duration<double>(Clock::now() - t1).count();
    std::printf("db.sqlite.select_by_id.ops=%lld\n", opt.ops);
    std::printf("db.sqlite.select_by_id.found=%lld\n", found);
    std::printf("db.sqlite.select_by_id.per_second=%.1f\n",
                selectSecs > 0 ? static_cast<double>(opt.ops) / selectSecs
                               : 0.0);

    const auto t2 = Clock::now();
    long long inserted = 0;
    while (inserted < opt.ops)
    {
        auto trans = client->newTransaction();
        const long long batchEnd = (std::min)(inserted + 1000, opt.ops);
        for (long long i = inserted; i < batchEnd; ++i)
        {
            trans->execSqlSync(
                "INSERT INTO drogon_bench(id,v) VALUES(?,?)",
                static_cast<int64_t>(100000000LL + i),
                std::string("batch"));
        }
        trans->commit();
        trans.reset();
        inserted = batchEnd;
    }
    const double batchSecs =
        std::chrono::duration<double>(Clock::now() - t2).count();
    std::printf("db.sqlite.insert_tx_batch1000.ops=%lld\n", opt.ops);
    std::printf("db.sqlite.insert_tx_batch1000.per_second=%.1f\n",
                batchSecs > 0 ? static_cast<double>(opt.ops) / batchSecs
                              : 0.0);
    const double totalSecs =
        std::chrono::duration<double>(Clock::now() - wallStart).count();
    std::printf("db.sqlite.elapsed_seconds=%.3f\n", totalSecs);
    printResourceUsage("db.sqlite");
    return found == opt.ops ? 0 : 1;
#else
    std::printf("db.sqlite=skipped (SQLite3 not compiled in)\n");
    return 0;
#endif
}

// ---------------------------------------------------------------- redis

int runRedis(const Options &opt)
{
#if defined(USE_REDIS)
    auto client = drogon::nosql::RedisClient::newRedisClient(
        ultrantor::InetAddress(opt.host, opt.port), 4);
    // The NOSQL-FIX loop guard refuses unbounded blocking sync waits
    // without a configured timeout; the bench's redis workload is a
    // single-threaded CLI tool, so a bounded 30 s per-command timeout
    // keeps the sync API legitimate here (replies arrive on the
    // client's own loop threads - no deadlock possible).
    client->setTimeout(30);
    const std::string key = "drogon_bench:key";
    const std::string value = "value";
    auto ping = client->execCommandSync(
        [](const drogon::nosql::RedisResult &r) { return r.asString(); },
        "PING");
    if (ping != "PONG")
    {
        std::printf("redis.ping=failed reply=%s\n", ping.c_str());
        return 1;
    }
    const auto t0 = Clock::now();
    for (long long i = 0; i < opt.ops; ++i)
    {
        (void)client->execCommandSync(
            [](const drogon::nosql::RedisResult &r) { return r.asString(); },
            "SET %b %b",
            key.data(),
            key.size(),
            value.data(),
            value.size());
    }
    const double setSecs =
        std::chrono::duration<double>(Clock::now() - t0).count();
    const auto t1 = Clock::now();
    long long matched = 0;
    for (long long i = 0; i < opt.ops; ++i)
    {
        auto got = client->execCommandSync(
            [](const drogon::nosql::RedisResult &r) { return r.asString(); },
            "GET %b",
            key.data(),
            key.size());
        if (got == value)
            ++matched;
    }
    const double getSecs =
        std::chrono::duration<double>(Clock::now() - t1).count();
    std::printf("redis.set.ops=%lld\n", opt.ops);
    std::printf("redis.set.per_second=%.1f\n",
                setSecs > 0 ? static_cast<double>(opt.ops) / setSecs : 0.0);
    std::printf("redis.get.ops=%lld\n", opt.ops);
    std::printf("redis.get.matched=%lld\n", matched);
    std::printf("redis.get.per_second=%.1f\n",
                getSecs > 0 ? static_cast<double>(opt.ops) / getSecs : 0.0);
    printResourceUsage("redis");
    return matched == opt.ops ? 0 : 1;
#else
    std::printf("redis=skipped (Redis not compiled in)\n");
    return 0;
#endif
}

void printUsage()
{
    std::printf(
        "usage:\n"
        "  drogon_bench server           [--port=18080] [--threads=4]\n"
        "  drogon_bench ultrantor_server [--port=18080] [--threads=4]\n"
        "  drogon_bench client           [--host=127.0.0.1] [--port=18080] "
        "[--path=/json]\n"
        "                                [--method=GET] [--body-size=N|--body=text]\n"
        "                                [--requests=10000] [--concurrency=50] "
        "[--loops=4] [--timeout=30] [--warmup=N]\n"
        "  drogon_bench ultrantor_client [--host=127.0.0.1] [--port=18080] "
        "[--path=/json]\n"
        "                                [--method=GET] [--body-size=N|--body=text]\n"
        "                                [--requests=10000] [--concurrency=50] "
        "[--loops=4] [--timeout=30] [--warmup=N]\n"
        "  drogon_bench wsclient         [--host=127.0.0.1] [--port=18080] "
        "[--path=/echo]\n"
        "                                [--clients=10] [--messages=1000]\n"
        "  drogon_bench db               [--file=drogon_bench.db] [--ops=10000]\n"
        "  drogon_bench redis            [--host=127.0.0.1] [--port=6379] "
        "[--ops=10000]\n");
}

int runUltrantorServer(const Options &opt)
{
    const size_t threads = opt.threads == 0
                               ? std::max<size_t>(
                                     2,
                                     std::thread::hardware_concurrency())
                               : opt.threads;
    ultrantor::EventLoop mainLoop;
    ultrantor::InetAddress addr("0.0.0.0", opt.port);
    ultrantor::http::HttpServer server(&mainLoop, addr, "ultrantor_bench", true, true);
    server.setIoLoopNum(threads);
    server.setReusePortAcceptors(true);
    server.setThreadPerCoreAffinity(true);
    server.setZeroCopyEnabled(true);
    server.setDateHeaderEnabled(true);

    static const std::string kBigMax(16 * 1024 * 1024, 'x');
    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/",
        [](const ultrantor::http::HttpRequestView &,
           ultrantor::http::HttpResponseWriter &resp) {
            resp.sendText("ok");
        });
    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/json",
        [](const ultrantor::http::HttpRequestView &,
           ultrantor::http::HttpResponseWriter &resp) {
            resp.sendJson("{\"hello\":\"world\",\"n\":42}");
        });
    auto echoHandler = [](const ultrantor::http::HttpRequestView &req,
                          ultrantor::http::HttpResponseWriter &resp) {
        resp.send(200, "application/octet-stream", req.body);
    };
    server.route(ultrantor::http::HttpMethod::kPost, "/echo", echoHandler);
    server.route(ultrantor::http::HttpMethod::kPut, "/echo", echoHandler);
    auto uploadHandler = [](const ultrantor::http::HttpRequestView &req,
                            ultrantor::http::HttpResponseWriter &resp) {
        char buf[32];
        const int n = std::snprintf(buf, sizeof(buf), "%zu", req.body.size());
        resp.sendText(
            std::string_view(buf, n > 0 ? static_cast<size_t>(n) : 0));
    };
    server.route(ultrantor::http::HttpMethod::kPost, "/upload", uploadHandler);
    server.route(ultrantor::http::HttpMethod::kPut, "/upload", uploadHandler);
    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/big",
        [](const ultrantor::http::HttpRequestView &req,
           ultrantor::http::HttpResponseWriter &resp) {
            size_t bytes = 1024;
            const auto pos = req.query.find("bytes=");
            if (pos != std::string_view::npos)
            {
                const char *p = req.query.data() + pos + 6;
                const char *end = req.query.data() + req.query.size();
                size_t parsed = 0;
                while (p < end && *p >= '0' && *p <= '9')
                {
                    parsed = parsed * 10 + static_cast<size_t>(*p - '0');
                    ++p;
                }
                if (parsed > 0)
                    bytes = parsed;
            }
            bytes = (std::min)(bytes, kBigMax.size());
            resp.send(200,
                      "application/octet-stream",
                      std::string_view(kBigMax.data(), bytes));
        });

    server.start();
    std::printf("drogon_bench ultrantor_server listening port=%u threads=%zu\n",
                static_cast<unsigned>(opt.port),
                threads);
    std::fflush(stdout);
    mainLoop.loop();
    return 0;
}

int runUltrantorClient(const Options &opt)
{
    const long long total = opt.requests > 0 ? opt.requests : 1;
    const long long warmup =
        opt.warmup >= 0
            ? opt.warmup
            : (std::min)(static_cast<long long>(1000), total / 10);
    const size_t loopsCount = static_cast<size_t>(
        std::max<long long>(1, opt.loops));
    const size_t conc = static_cast<size_t>(
        std::max<long long>(1, opt.concurrency));

    std::string bodyData = opt.body;
    if (bodyData.empty() && opt.bodySize > 0)
        bodyData.assign(opt.bodySize, 'a');

    ultrantor::EventLoopThreadPool pool(loopsCount, "ubench");
    pool.start();

    ultrantor::InetAddress serverAddr(opt.host, opt.port);
    std::vector<std::shared_ptr<ultrantor::http::HttpClient>> clients;
    clients.reserve(conc);
    for (size_t i = 0; i < conc; ++i)
    {
        auto c = ultrantor::http::HttpClient::newHttpClient(
            pool.getNextLoop(), serverAddr);
        c->setPipeliningEnabled(true);
        clients.push_back(std::move(c));
    }

    auto runPhase = [&](long long count,
                        std::vector<uint64_t> *latenciesOut,
                        long long &errorsOut) {
        if (count <= 0)
            return;
        std::atomic<long long> nextIdx{0};
        std::atomic<long long> completed{0};
        std::atomic<long long> errs{0};
        std::mutex doneMu;
        std::condition_variable doneCv;

        if (latenciesOut)
            latenciesOut->assign(static_cast<size_t>(count), 0);

        auto issueNext = [&](size_t clientIdx, auto &selfRef) -> void {
            const long long idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
            if (idx >= count)
                return;
            auto &c = clients[clientIdx];
            const auto start = Clock::now();
            c->sendRequestView(
                opt.method,
                opt.path,
                opt.host,
                nullptr,
                0,
                bodyData,
                true,
                opt.timeoutSeconds,
                [&, clientIdx, idx, start](
                    ultrantor::http::ClientError err,
                    const ultrantor::http::HttpResponseView *resp) {
                    if (err != ultrantor::http::ClientError::kOk ||
                        resp == nullptr || resp->statusCode >= 500)
                    {
                        errs.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (latenciesOut)
                    {
                        (*latenciesOut)[static_cast<size_t>(idx)] =
                            elapsedUs(start, Clock::now());
                    }
                    if (completed.fetch_add(1, std::memory_order_acq_rel) + 1 >=
                        count)
                    {
                        std::lock_guard<std::mutex> lk(doneMu);
                        doneCv.notify_one();
                        return;
                    }
                    selfRef(clientIdx, selfRef);
                });
        };

        const size_t initialWindow =
            static_cast<size_t>((std::min)(count, static_cast<long long>(conc)));
        for (size_t i = 0; i < initialWindow; ++i)
        {
            auto *loop = clients[i]->getLoop();
            loop->runInLoop([i, &issueNext]() { issueNext(i, issueNext); });
        }

        std::unique_lock<std::mutex> lk(doneMu);
        doneCv.wait(lk, [&]() {
            return completed.load(std::memory_order_acquire) >= count;
        });
        errorsOut = errs.load(std::memory_order_relaxed);
    };

    long long warmupErrors = 0;
    runPhase(warmup, nullptr, warmupErrors);

    std::vector<uint64_t> latencies;
    long long errors = 0;
    const auto t0 = Clock::now();
    runPhase(total, &latencies, errors);
    const double elapsed =
        std::chrono::duration<double>(Clock::now() - t0).count();
    printPercentiles("ultrantor_client", latencies, elapsed, total, errors);
    clients.clear();
    return errors == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char *argv[])
{
    const Options opt = parseOptions(argc, argv);
    try
    {
        if (opt.mode == "server")
            return runServer(opt);
        if (opt.mode == "ultrantor_server")
            return runUltrantorServer(opt);
        if (opt.mode == "client")
            return runClient(opt);
        if (opt.mode == "ultrantor_client")
            return runUltrantorClient(opt);
        if (opt.mode == "wsclient" || opt.mode == "ws")
            return runWsClient(opt);
        if (opt.mode == "db")
            return runDb(opt);
        if (opt.mode == "redis")
            return runRedis(opt);
    }
    catch (const std::exception &e)
    {
        std::fprintf(stderr, "drogon_bench %s failed: %s\n", opt.mode.c_str(),
                     e.what());
        return 1;
    }
    printUsage();
    return 2;
}
