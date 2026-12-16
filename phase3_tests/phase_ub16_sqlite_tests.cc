// Phase UB16 SQLite/backend hardening tests.
//
// Covers the audit fixes that are testable deterministically on SQLite:
//   M11 busy_timeout default + WAL journal mode default (file-backed DB)
//   H5  client-level setTimeout() arms the backend cancel machinery
//   M10 closeAll() drains queued commands instead of dropping callbacks
//   M15 throwing user callbacks do not wedge the connection
//   M2  NOTIFY message-callback guard (needs live PostgreSQL; skipped)
//
// Standalone executable: own int main(), auto-registered by the
// phase_ub*_tests.cc glob in the top-level CMakeLists.txt.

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

// parseConnString() treats '\' as an escape character, so Windows paths
// must carry doubled backslashes inside the connection string.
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

// M11: WAL is the default journal mode for file-backed databases
// (overridable via journal_mode=..., documented behavior change).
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
        // The override still works.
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

// M11: the busy timeout defaults to 5s (configurable via busy_timeout=).
// Without it, lock contention surfaces as an instant SQLITE_BUSY.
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
        // The waiter must have blocked for the configured timeout
        // instead of failing instantly with SQLITE_BUSY.
        CHECK(elapsedMs >= 200);
    }
    removeDbFiles(path);
}

// H5: a client-level setTimeout() must arm the backend cancel machinery
// (the SQLite progress handler), not just report the timeout at the pool
// level; the connection must be released so follow-up work proceeds.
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

    // The backend cancel freed the connection: a follow-up query
    // completes promptly and the client stays usable.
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

    // The client still works for regular queries afterwards.
    const auto rows = client->execSqlSync("SELECT 2 AS v");
    CHECK(rows.size() == 1);
    if (rows.size() == 1)
    {
        CHECK(rows[0]["v"].as<int>() == 2);
    }
}

// M10: closeAll() must resolve commands queued behind a busy connection
// (BrokenConnection) instead of silently dropping their callbacks;
// coroutine/promise waiters would otherwise hang forever at shutdown.
void closeAllDrainTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    client->execSqlSync("CREATE TABLE ub16_drain(v TEXT)");
    // Occupy the single connection with a slow query...
    auto slow = client->execSqlAsyncFuture(
        "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c "
        "LIMIT 3000000) SELECT count(*) FROM c");
    // ...and queue more commands behind it.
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
    // The in-flight slow query also terminates (the connection is torn
    // down); it may complete successfully or fail, but must not hang.
    try
    {
        (void)slow.get();
    }
    catch (const DrogonDbException &)
    {
    }
}

// M15: a throwing user result callback must not skip the idle transition
// (the connection would stay stuck in the working state and the pool
// slot would leak).
void throwingCallbackTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    client->execSqlSync("CREATE TABLE ub16_throw(v TEXT)");
    client->execSqlAsync("SELECT 1",
                         [](const Result &) {
                             throw std::runtime_error("boom");
                         },
                         [](const std::exception_ptr &) { CHECK(false); });
    // The follow-up query proves the connection returned to the pool
    // (it queues behind the async query and runs once it is idle).
    const auto rows = client->execSqlSync("SELECT 2 AS v");
    CHECK(rows.size() == 1);
    if (rows.size() == 1)
    {
        CHECK(rows[0]["v"].as<int>() == 2);
    }
}

}  // namespace

#endif  // USE_SQLITE3

void notifyGuardTests()
{
    // M2 (NOTIFY message-callback guard on plain ORM connections) needs
    // a live PostgreSQL server that delivers NOTIFY traffic on a
    // connection that never installed a message callback; the ORM API
    // exposes no LISTEN on plain clients, so this cannot be exercised
    // deterministically here. Skipped.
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
