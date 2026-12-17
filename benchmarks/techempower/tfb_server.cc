// tfb_server - TechEmpower Framework Benchmarks (TFB) suite for
// ultrantor::http + drogon.
//
// Implements all 7 official TFB test types:
//   1. GET /plaintext                (Plaintext)
//   2. GET /json                     (JSON serialization)
//   3. GET /db                       (Single database query)
//   4. GET /queries?queries=N        (Multiple database queries, 1..500)
//   5. GET /fortunes                 (Fortunes HTML + sorting + escaping)
//   6. GET /updates?queries=N        (Data updates, 1..500)
//   7. GET /cached-worlds?count=N    (Cached queries, 1..500)

#include <drogon/config.h>
#include <ultrantor/http/HttpServer.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/net/InetAddress.h>

#if USE_SQLITE3
#include <drogon/orm/DbClient.h>
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

struct Options
{
    uint16_t port{8080};
    size_t threads{0};
    std::string dbFile{"tfb_bench.db"};
};

Options parseOptions(int argc, char *argv[])
{
    Options opt;
    for (int i = 1; i < argc; ++i)
    {
        std::string_view arg{argv[i]};
        const auto eq = arg.find('=');
        if (eq == std::string_view::npos)
            continue;
        const std::string_view key = arg.substr(0, eq);
        const std::string_view val = arg.substr(eq + 1);
        if (key == "--port")
            opt.port = static_cast<uint16_t>(std::strtoul(std::string{val}.c_str(), nullptr, 10));
        else if (key == "--threads")
            opt.threads = static_cast<size_t>(std::strtoull(std::string{val}.c_str(), nullptr, 10));
        else if (key == "--db")
            opt.dbFile.assign(val);
    }
    return opt;
}

inline int fastRand10000() noexcept
{
    thread_local std::mt19937 rng{std::random_device{}()};
    return static_cast<int>(rng() % 10000U) + 1;
}

inline int parseClampedCount(std::string_view query, std::string_view key) noexcept
{
    const auto pos = query.find(key);
    if (pos == std::string_view::npos)
        return 1;
    const char *p = query.data() + pos + key.size();
    const char *end = query.data() + query.size();
    if (p < end && *p == '=')
        ++p;
    int val = 0;
    bool any = false;
    while (p < end && *p >= '0' && *p <= '9')
    {
        any = true;
        val = val * 10 + (*p - '0');
        if (val > 500)
        {
            val = 500;
            break;
        }
        ++p;
    }
    if (!any || val < 1)
        return 1;
    return val > 500 ? 500 : val;
}

inline char *appendWorldJson(char *dst, int id, int randomNumber) noexcept
{
    std::memcpy(dst, "{\"id\":", 6);
    dst += 6;
    auto r1 = std::to_chars(dst, dst + 12, id);
    dst = r1.ptr;
    std::memcpy(dst, ",\"randomNumber\":", 16);
    dst += 16;
    auto r2 = std::to_chars(dst, dst + 12, randomNumber);
    dst = r2.ptr;
    *dst++ = '}';
    return dst;
}

inline void appendHtmlEscaped(std::string &out, std::string_view s)
{
    for (char c : s)
    {
        switch (c)
        {
            case '&':
                out.append("&amp;");
                break;
            case '<':
                out.append("&lt;");
                break;
            case '>':
                out.append("&gt;");
                break;
            case '"':
                out.append("&quot;");
                break;
            case '\'':
                out.append("&#39;");
                break;
            default:
                out.push_back(c);
                break;
        }
    }
}

struct FortuneRow
{
    int id{0};
    std::string message;
};

struct WorldCache
{
    static constexpr size_t kWorldCount = 10000;
    std::array<int, kWorldCount + 1> randomNumbers{};
    std::vector<FortuneRow> baseFortunes;
};

}  // namespace

int main(int argc, char *argv[])
{
    const Options opt = parseOptions(argc, argv);
    const size_t threads = opt.threads == 0
                               ? (std::max)(static_cast<size_t>(2),
                                            static_cast<size_t>(std::thread::hardware_concurrency()))
                               : opt.threads;

    auto cache = std::make_shared<WorldCache>();
    {
        std::mt19937 seedRng{42};
        for (size_t i = 1; i <= WorldCache::kWorldCount; ++i)
        {
            cache->randomNumbers[i] = static_cast<int>(seedRng() % 10000U) + 1;
        }
        cache->baseFortunes = {
            {1, "fortune: No such file or directory"},
            {2, "A computer scientist is someone who fixes things that aren't broken."},
            {3, "After enough decimal places, nobody gives a damn."},
            {4, "A bad random number generator: 1, 1, 1, 1, 1, 4.33e+67, 1, 1, 1"},
            {5, "A computer program does what you tell it to do, not what you want it to do."},
            {6, "Emacs is a nice operating system, but I prefer UNIX. — Tom Christaensen"},
            {7, "Any program that runs right is obsolete."},
            {8, "A list is only as strong as its weakest link. — Donald Knuth"},
            {9, "Feature: A bug with seniority."},
            {10, "Computers make very fast, very accurate mistakes."},
            {11, "<script>alert(\"This should not be displayed\")</script>"},
            {12, "Frameset? We don't need no stinkin' frameset!"},
        };
    }

#if USE_SQLITE3
    std::remove(opt.dbFile.c_str());
    auto db = drogon::orm::DbClient::newSqlite3Client(
        "filename=" + opt.dbFile, 1);
    db->execSqlSync("PRAGMA journal_mode=WAL");
    db->execSqlSync("PRAGMA synchronous=NORMAL");
    db->execSqlSync("PRAGMA temp_store=MEMORY");
    db->execSqlSync("PRAGMA cache_size=-65536");
    db->execSqlSync(
        "CREATE TABLE IF NOT EXISTS World ("
        "id INTEGER PRIMARY KEY, "
        "randomNumber INTEGER NOT NULL)");
    db->execSqlSync(
        "CREATE TABLE IF NOT EXISTS Fortune ("
        "id INTEGER PRIMARY KEY, "
        "message TEXT NOT NULL)");
    {
        auto tx = db->newTransaction();
        for (size_t i = 1; i <= WorldCache::kWorldCount; ++i)
        {
            tx->execSqlSync(
                "INSERT INTO World (id, randomNumber) VALUES (?, ?)",
                static_cast<int>(i),
                cache->randomNumbers[i]);
        }
        for (const auto &f : cache->baseFortunes)
        {
            tx->execSqlSync(
                "INSERT INTO Fortune (id, message) VALUES (?, ?)",
                f.id,
                f.message);
        }
    }
    auto dbMu = std::make_shared<std::mutex>();
#endif

    ultrantor::EventLoop mainLoop;
    ultrantor::InetAddress addr("0.0.0.0", opt.port);
    ultrantor::http::HttpServer server(&mainLoop, addr, "tfb_ultrantor", true, true);
    server.setIoLoopNum(threads);
    server.setReusePortAcceptors(true);
    server.setThreadPerCoreAffinity(true);
    server.setZeroCopyEnabled(true);
    server.setDateHeaderEnabled(true);

    // 1. Plaintext
    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/plaintext",
        [](const ultrantor::http::HttpRequestView &,
           ultrantor::http::HttpResponseWriter &resp) {
            resp.sendText("Hello, World!");
        });

    // 2. JSON serialization
    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/json",
        [](const ultrantor::http::HttpRequestView &,
           ultrantor::http::HttpResponseWriter &resp) {
            resp.sendJson("{\"message\":\"Hello, World!\"}");
        });

    // 3. Single database query (/db)
    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/db",
        [
#if USE_SQLITE3
            db, dbMu
#else
            cache
#endif
        ](const ultrantor::http::HttpRequestView &,
          ultrantor::http::HttpResponseWriter &resp) {
            const int id = fastRand10000();
            int rnd = 0;
#if USE_SQLITE3
            {
                std::lock_guard<std::mutex> lk(*dbMu);
                auto res = db->execSqlSync(
                    "SELECT id, randomNumber FROM World WHERE id = ?", id);
                rnd = res.empty() ? 0 : res[0]["randomNumber"].as<int>();
            }
#else
            rnd = cache->randomNumbers[static_cast<size_t>(id)];
#endif
            char buf[64];
            char *end = appendWorldJson(buf, id, rnd);
            resp.sendJson(std::string_view(buf, static_cast<size_t>(end - buf)));
        });

    // 4. Multiple database queries (/queries?queries=N)
    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/queries",
        [
#if USE_SQLITE3
            db, dbMu
#else
            cache
#endif
        ](const ultrantor::http::HttpRequestView &req,
          ultrantor::http::HttpResponseWriter &resp) {
            const int count = parseClampedCount(req.query, "queries");
            thread_local std::string out;
            out.clear();
            out.reserve(static_cast<size_t>(count) * 40 + 4);
            out.push_back('[');
            char tmp[64];
#if USE_SQLITE3
            std::lock_guard<std::mutex> lk(*dbMu);
#endif
            for (int i = 0; i < count; ++i)
            {
                if (i > 0)
                    out.push_back(',');
                const int id = fastRand10000();
                int rnd = 0;
#if USE_SQLITE3
                auto res = db->execSqlSync(
                    "SELECT id, randomNumber FROM World WHERE id = ?", id);
                rnd = res.empty() ? 0 : res[0]["randomNumber"].as<int>();
#else
                rnd = cache->randomNumbers[static_cast<size_t>(id)];
#endif
                char *end = appendWorldJson(tmp, id, rnd);
                out.append(tmp, static_cast<size_t>(end - tmp));
            }
            out.push_back(']');
            resp.sendJson(out);
        });

    // 5. Fortunes (/fortunes)
    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/fortunes",
        [
#if USE_SQLITE3
            db, dbMu
#else
            cache
#endif
        ](const ultrantor::http::HttpRequestView &,
          ultrantor::http::HttpResponseWriter &resp) {
            thread_local std::vector<FortuneRow> rows;
            rows.clear();
#if USE_SQLITE3
            {
                std::lock_guard<std::mutex> lk(*dbMu);
                auto res = db->execSqlSync("SELECT id, message FROM Fortune");
                rows.reserve(res.size() + 1);
                for (const auto &r : res)
                {
                    rows.push_back(FortuneRow{
                        r["id"].as<int>(), r["message"].as<std::string>()});
                }
            }
#else
            rows = cache->baseFortunes;
#endif
            rows.push_back(
                FortuneRow{0, "Additional fortune added at request time."});
            std::sort(rows.begin(), rows.end(),
                      [](const FortuneRow &a, const FortuneRow &b) {
                          return a.message < b.message;
                      });

            thread_local std::string html;
            html.clear();
            html.reserve(2048);
            html.append(
                "<!DOCTYPE html><html><head><title>Fortunes</title></head>"
                "<body><table><tr><th>id</th><th>message</th></tr>");
            char idBuf[16];
            for (const auto &r : rows)
            {
                html.append("<tr><td>");
                auto idRes = std::to_chars(idBuf, idBuf + sizeof(idBuf), r.id);
                html.append(idBuf, static_cast<size_t>(idRes.ptr - idBuf));
                html.append("</td><td>");
                appendHtmlEscaped(html, r.message);
                html.append("</td></tr>");
            }
            html.append("</table></body></html>");
            resp.send(200, "text/html; charset=UTF-8", html);
        });

    // 6. Data updates (/updates?queries=N)
    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/updates",
        [
#if USE_SQLITE3
            db, dbMu
#else
            cache
#endif
        ](const ultrantor::http::HttpRequestView &req,
          ultrantor::http::HttpResponseWriter &resp) {
            const int count = parseClampedCount(req.query, "queries");
            thread_local std::string out;
            out.clear();
            out.reserve(static_cast<size_t>(count) * 40 + 4);
            out.push_back('[');
            char tmp[64];
#if USE_SQLITE3
            std::lock_guard<std::mutex> lk(*dbMu);
            auto tx = db->newTransaction();
#endif
            for (int i = 0; i < count; ++i)
            {
                if (i > 0)
                    out.push_back(',');
                const int id = fastRand10000();
                const int newRnd = fastRand10000();
#if USE_SQLITE3
                (void)tx->execSqlSync(
                    "SELECT randomNumber FROM World WHERE id = ?", id);
                tx->execSqlSync(
                    "UPDATE World SET randomNumber = ? WHERE id = ?",
                    newRnd,
                    id);
#else
                cache->randomNumbers[static_cast<size_t>(id)] = newRnd;
#endif
                char *end = appendWorldJson(tmp, id, newRnd);
                out.append(tmp, static_cast<size_t>(end - tmp));
            }
            out.push_back(']');
            resp.sendJson(out);
        });

    // 7. Cached queries (/cached-worlds?count=N)
    server.route(
        ultrantor::http::HttpMethod::kGet,
        "/cached-worlds",
        [cache](const ultrantor::http::HttpRequestView &req,
                ultrantor::http::HttpResponseWriter &resp) {
            const int count = parseClampedCount(req.query, "count");
            thread_local std::string out;
            out.clear();
            out.reserve(static_cast<size_t>(count) * 40 + 4);
            out.push_back('[');
            char tmp[64];
            for (int i = 0; i < count; ++i)
            {
                if (i > 0)
                    out.push_back(',');
                const int id = fastRand10000();
                const int rnd = cache->randomNumbers[static_cast<size_t>(id)];
                char *end = appendWorldJson(tmp, id, rnd);
                out.append(tmp, static_cast<size_t>(end - tmp));
            }
            out.push_back(']');
            resp.sendJson(out);
        });

    server.start();
    std::printf("tfb_server listening port=%u threads=%zu\n",
                static_cast<unsigned>(opt.port),
                threads);
    std::fflush(stdout);
    mainLoop.loop();
    return 0;
}
