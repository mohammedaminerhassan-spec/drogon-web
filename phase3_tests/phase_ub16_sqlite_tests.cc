
#include <drogon/config.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/Exception.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

using namespace drogon::orm;

static int g_ub16SqlChecks = 0;
static int g_ub16SqlFailures = 0;

#define CHECK(cond)                                                          \
    do                                                                       \
    {                                                                        \
        ++g_ub16SqlChecks;                                                   \
        if (!(cond))                                                         \
        {                                                                    \
            ++g_ub16SqlFailures;                                             \
            std::cerr << "FAIL phase_ub16_sql " << __FILE__ << ":"           \
                      << __LINE__ << "  " << #cond << "\n";                  \
        }                                                                    \
    } while (0)

#if USE_SQLITE3

namespace
{

std::string sqliteConnInfo(const std::string &path,
                           const std::string &extra = {})
{
    std::string escapedPath;
    escapedPath.reserve(path.size());
    for (char c : path)
    {
#if defined(_WIN32)
        if (c == '\\')
        {
            escapedPath.push_back('\\');
        }
#endif
        escapedPath.push_back(c);
    }
    std::string connInfo = "filename='" + escapedPath + "'";
    if (!extra.empty())
    {
        connInfo += " " + extra;
    }
    return connInfo;
}

void removeDbFiles(const std::string &path)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path + "-wal", ec);
    std::filesystem::remove(path + "-shm", ec);
    std::filesystem::remove(path + "-journal", ec);
}

void walDefaultTests()
{
    const std::string path =
        (std::filesystem::temp_directory_path() /
         "phase_ub16_wal_test.db")
            .string();
    removeDbFiles(path);
    {
        auto client =
            DbClient::newSqlite3Client(sqliteConnInfo(path), 1);
        const auto rows = client->execSqlSync("PRAGMA journal_mode");
        CHECK(rows.size() == 1);
        if (rows.size() == 1)
        {
            const std::string mode = rows[0][0].as<std::string>();
            CHECK(mode == "wal");
        }
    }
    removeDbFiles(path);
    {
        auto client = DbClient::newSqlite3Client(
            sqliteConnInfo(path, "journal_mode=delete"), 1);
        const auto rows = client->execSqlSync("PRAGMA journal_mode");
        CHECK(rows.size() == 1);
        if (rows.size() == 1)
        {
            CHECK(rows[0][0].as<std::string>() == "delete");
        }
    }
    removeDbFiles(path);
}

void busyTimeoutTests()
{
    const std::string path =
        (std::filesystem::temp_directory_path() /
         "phase_ub16_busy_test.db")
            .string();
    removeDbFiles(path);
    {
        auto setup = DbClient::newSqlite3Client(sqliteConnInfo(path), 1);
        setup->execSqlSync(
            "CREATE TABLE ub16_busy(id INTEGER PRIMARY KEY, v TEXT)");
        setup->execSqlSync(
            "INSERT INTO ub16_busy(id, v) VALUES(1, 'x')");
    }
    {
        auto holder =
            DbClient::newSqlite3Client(sqliteConnInfo(path), 1);
        auto waiter = DbClient::newSqlite3Client(
            sqliteConnInfo(path, "busy_timeout=300"), 1);

        holder->execSqlSync("BEGIN");
        holder->execSqlSync(
            "UPDATE ub16_busy SET v = 'y' WHERE id = 1");

        bool busyError = false;
        const auto start = std::chrono::steady_clock::now();
        try
        {
            waiter->execSqlSync(
                "UPDATE ub16_busy SET v = 'z' WHERE id = 1");
        }
        catch (const DrogonDbException &)
        {
            busyError = true;
        }
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start)
                .count();
        holder->execSqlSync("COMMIT");

        CHECK(busyError);
        CHECK(elapsedMs >= 200);
    }
    removeDbFiles(path);
}

void clientTimeoutArmsBackendTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    client->setTimeout(0.2);
    auto slow = client->execSqlAsyncFuture(
        "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c "
        "LIMIT 3000000) SELECT count(*) FROM c");
    bool timedOut = false;
    try
    {
        (void)slow.get();
    }
    catch (const TimeoutError &)
    {
        timedOut = true;
    }
    CHECK(timedOut);

    const auto start = std::chrono::steady_clock::now();
    auto fast = client->execSqlAsyncFuture("SELECT 1 AS v");
    bool fastOk = false;
    try
    {
        const auto rows = fast.get();
        fastOk = rows.size() == 1 && rows[0]["v"].as<int>() == 1;
    }
    catch (...)
    {
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(fastOk);
    CHECK(elapsed < std::chrono::seconds{3});

    const auto rows = client->execSqlSync("SELECT 2 AS v");
    CHECK(rows.size() == 1);
    if (rows.size() == 1)
    {
        CHECK(rows[0]["v"].as<int>() == 2);
    }
}

void closeAllDrainTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    client->execSqlSync("CREATE TABLE ub16_drain(v TEXT)");
    auto slow = client->execSqlAsyncFuture(
        "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c "
        "LIMIT 3000000) SELECT count(*) FROM c");
    std::vector<std::future<Result>> queued;
    for (int i = 0; i < 3; ++i)
    {
        queued.push_back(client->execSqlAsyncFuture(
            "INSERT INTO ub16_drain(v) VALUES(?)", "x"));
    }
    client->closeAll();
    int broken = 0;
    for (auto &f : queued)
    {
        try
        {
            (void)f.get();
        }
        catch (const DrogonDbException &)
        {
            ++broken;
        }
    }
    CHECK(broken == 3);
    try
    {
        (void)slow.get();
    }
    catch (const DrogonDbException &)
    {
    }
}

void throwingCallbackTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    client->execSqlSync("CREATE TABLE ub16_throw(v TEXT)");
    client->execSqlAsync("SELECT 1",
                         [](const Result &) {
                             throw std::runtime_error("boom");
                         },
                         [](const std::exception_ptr &) { CHECK(false); });
    const auto rows = client->execSqlSync("SELECT 2 AS v");
    CHECK(rows.size() == 1);
    if (rows.size() == 1)
    {
        CHECK(rows[0]["v"].as<int>() == 2);
    }
}

}

#endif

void notifyGuardTests()
{
    std::cout << "[ub16] SKIP NOTIFY guard: needs live PostgreSQL with "
                 "LISTEN+NOTIFY on a plain ORM connection\n";
}

int main()
{
    try
    {
#if USE_SQLITE3
        walDefaultTests();
        busyTimeoutTests();
        clientTimeoutArmsBackendTests();
        closeAllDrainTests();
        throwingCallbackTests();
#endif
        notifyGuardTests();
    }
    catch (const std::exception &err)
    {
        std::cerr << "UNCAUGHT exception: " << err.what() << "\n";
        ++g_ub16SqlFailures;
    }
    catch (...)
    {
        std::cerr << "UNCAUGHT unknown exception\n";
        ++g_ub16SqlFailures;
    }
    std::cout << "phase_ub16_sqlite_tests: "
              << (g_ub16SqlChecks - g_ub16SqlFailures) << "/"
              << g_ub16SqlChecks << " checks passed";
    if (g_ub16SqlFailures > 0)
    {
        std::cout << " (" << g_ub16SqlFailures << " FAILED)";
    }
    std::cout << "\n";
    return g_ub16SqlFailures == 0 ? 0 : 1;
}
