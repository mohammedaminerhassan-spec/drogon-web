#include <drogon/config.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/DbConfig.h>
#include <drogon/orm/Exception.h>
#include <drogon/orm/CoroMapper.h>
#include <drogon/orm/Mapper.h>
#include <drogon/orm/Migrations.h>
#include "../lib/src/DbClientManager.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace drogon::orm;
using drogon::Deadline;

static int g_m7Checks = 0;
static int g_m7Failures = 0;

#define CHECK(cond)                                                         \
    do                                                                      \
    {                                                                       \
        ++g_m7Checks;                                                       \
        if (!(cond))                                                        \
        {                                                                   \
            ++g_m7Failures;                                                 \
            std::cerr << "FAIL phase_b42_m7 " << __FILE__ << ":" << __LINE__ \
                      << "  " << #cond << "\n";                             \
        }                                                                   \
    } while (0)

namespace
{

class FakeClient : public DbClient
{
  public:
    FakeClient()
    {
        type_ = ClientType::PostgreSQL;
    }
    std::vector<std::string> capturedTexts;
    std::vector<const char *> capturedPtrs;
    int calls{0};

    std::shared_ptr<Transaction> newTransaction(
        const std::function<void(bool)> &,
        TransactionType) noexcept(false) override
    {
        return nullptr;
    }
    void newTransactionAsync(
        const std::function<void(const std::shared_ptr<Transaction> &)>
            &callback,
        TransactionType) override
    {
        callback(nullptr);
    }
    bool hasAvailableConnections() const noexcept override
    {
        return true;
    }
    void setTimeout(double) override
    {
    }
    void setReconnectInterval(double) override
    {
    }
    void closeAll() override
    {
    }

  private:
    void execSql(const char *,
                 size_t,
                 size_t paraNum,
                 std::vector<const char *> &&parameters,
                 std::vector<int> &&length,
                 std::vector<int> &&,
                 ResultCallback &&rcb,
                 std::function<void(const std::exception_ptr &)> &&) override
    {
        ++calls;
        for (size_t i = 0; i < paraNum && i < parameters.size(); ++i)
        {
            capturedPtrs.push_back(parameters[i]);
            if (parameters[i] && i < length.size() && length[i] > 0)
            {
                capturedTexts.emplace_back(parameters[i],
                                           static_cast<size_t>(length[i]));
            }
            else
            {
                capturedTexts.emplace_back();
            }
        }
        rcb(Result(nullptr));
    }
};

void binderFloatTests()
{
    FakeClient fake;
    {
        auto binder = fake << std::string("SELECT $1, $2, $3");
        binder << 1e-7f << 0.1f << 0.1;
        binder.exec();
    }
    CHECK(fake.calls == 1);
    CHECK(fake.capturedTexts.size() == 3);
    if (fake.capturedTexts.size() == 3)
    {
        // The old "%f" formatting rendered 1e-7f as "0.000000".
        CHECK(std::strtof(fake.capturedTexts[0].c_str(), nullptr) == 1e-7f);
        CHECK(std::strtof(fake.capturedTexts[1].c_str(), nullptr) == 0.1f);
        CHECK(std::strtod(fake.capturedTexts[2].c_str(), nullptr) == 0.1);
    }
}

void binderArenaTests()
{
    FakeClient fake;
    {
        auto binder = fake << std::string("SELECT ?");
        binder << std::string("first-param");
        binder << std::string(100000, 'x');
        for (int i = 0; i < 200; ++i)
        {
            binder << (std::string("p") + std::to_string(i));
        }
        binder.exec();
    }
    CHECK(fake.calls == 1);
    CHECK(fake.capturedTexts.size() == 202);
    CHECK(fake.capturedPtrs.size() == 202);
    if (fake.capturedTexts.size() == 202)
    {
        // The first arena allocation must stay valid and unchanged after
        // later allocations forced chunk growth (100000-byte param).
        CHECK(fake.capturedTexts[0] == "first-param");
        CHECK(fake.capturedTexts[1] == std::string(100000, 'x'));
        CHECK(fake.capturedTexts[2] == "p0");
        CHECK(fake.capturedTexts[201] == "p199");
        CHECK(fake.capturedPtrs[0] != fake.capturedPtrs[1]);
        CHECK(fake.capturedPtrs[0] != nullptr);
    }
}

void dbConfigTests()
{
    PostgresConfig pg{};
    CHECK(pg.maxQueuedBytes == 128 * 1024 * 1024);
    MysqlConfig my{};
    CHECK(my.maxQueuedBytes == 128 * 1024 * 1024);
    Sqlite3Config lite{};
    CHECK(lite.maxQueuedBytes == 128 * 1024 * 1024);
    lite.maxQueuedBytes = 0;
    CHECK(lite.maxQueuedBytes == 0);
}

Deadline expiredDeadline()
{
    return Deadline::after(std::chrono::milliseconds{-1000});
}

#if USE_SQLITE3
const char *kSlowRecursive =
    "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c "
    "LIMIT 3000000) SELECT count(*) FROM c";

void byteBudgetTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    client->execSqlSync("CREATE TABLE tq(v TEXT)");
    client->setMaxQueuedBytes(64 * 1024);
    CHECK(client->maxQueuedBytes() == 64 * 1024);

    auto slow = client->execSqlAsyncFuture(kSlowRecursive);
    const std::string big(32 * 1024, 'b');
    std::vector<std::future<Result>> futures;
    for (int i = 0; i < 8; ++i)
    {
        futures.push_back(
            client->execSqlAsyncFuture("INSERT INTO tq(v) VALUES(?)", big));
    }
    int successes = 0;
    int failures = 0;
    for (auto &future : futures)
    {
        try
        {
            future.get();
            ++successes;
        }
        catch (const DrogonDbException &)
        {
            ++failures;
        }
    }
    CHECK(successes + failures == 8);
    CHECK(failures >= 1);
    try
    {
        slow.get();
    }
    catch (...)
    {
        CHECK(false);
    }
    const auto rows = client->execSqlSync("SELECT count(*) AS n FROM tq");
    CHECK(rows.size() == 1);
    if (rows.size() == 1)
    {
        CHECK(rows[0]["n"].as<int>() == successes);
    }
}

void transactionByteBudgetTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    client->execSqlSync("CREATE TABLE tt(v TEXT)");
    auto trans = client->newTransaction();
    trans->setMaxQueuedBytes(64 * 1024);
    CHECK(trans->maxQueuedBytes() == 64 * 1024);

    auto slow = trans->execSqlAsyncFuture(kSlowRecursive);
    const std::string big(32 * 1024, 'c');
    std::vector<std::future<Result>> futures;
    for (int i = 0; i < 4; ++i)
    {
        futures.push_back(trans->execSqlAsyncFuture(
            "INSERT INTO tt(v) VALUES(?)", big));
    }
    int successes = 0;
    int failures = 0;
    for (auto &future : futures)
    {
        try
        {
            future.get();
            ++successes;
        }
        catch (const DrogonDbException &)
        {
            ++failures;
        }
    }
    CHECK(successes + failures == 4);
    CHECK(failures >= 1);
    try
    {
        slow.get();
    }
    catch (...)
    {
        CHECK(false);
    }
    trans->commit();
    trans.reset();
    const auto rows = client->execSqlSync("SELECT count(*) AS n FROM tt");
    CHECK(rows.size() == 1);
    if (rows.size() == 1)
    {
        CHECK(rows[0]["n"].as<int>() == successes);
    }
}

void deadlineTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);

    bool threwTimeout = false;
    try
    {
        client->execSqlSync(expiredDeadline(), "SELECT 1");
    }
    catch (const TimeoutError &)
    {
        threwTimeout = true;
    }
    CHECK(threwTimeout);

    threwTimeout = false;
    try
    {
        client->execSqlAsyncFuture(expiredDeadline(), "SELECT 1").get();
    }
    catch (const TimeoutError &)
    {
        threwTimeout = true;
    }
    CHECK(threwTimeout);

    std::promise<std::shared_ptr<Transaction>> prom;
    auto fut = prom.get_future();
    client->newTransactionAsync(
        expiredDeadline(),
        [&prom](const std::shared_ptr<Transaction> &trans) {
            prom.set_value(trans);
        });
    CHECK(fut.wait_for(std::chrono::seconds{2}) ==
          std::future_status::ready);
    if (fut.wait_for(std::chrono::seconds{0}) == std::future_status::ready)
    {
        CHECK(fut.get() == nullptr);
    }

    MigrationRunner runner(client);
    Migration migration;
    migration.version = "v1";
    migration.name = "init";
    migration.upSql = "CREATE TABLE tm(id INTEGER)";
    CHECK(!runner.applyUp(migration, expiredDeadline()));
    CHECK(runner.applyUp(migration,
                         Deadline::after(std::chrono::seconds{5})));
    CHECK(runner.appliedVersions(Deadline::after(std::chrono::seconds{5}))
              .size() == 1);
    CHECK(runner.applyDown(migration,
                           Deadline::after(std::chrono::seconds{5})));
    CHECK(runner.appliedVersions().empty());
}

void fieldParseTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    const auto partial = client->execSqlSync("SELECT '12abc' AS v");
    CHECK(partial[0]["v"].as<int>() == 12);
    CHECK(partial[0]["v"].as<long long>() == 12);
    CHECK(partial[0]["v"].as<short>() == 12);
    CHECK(partial[0]["v"].as<double>() == 12.0);

    const auto spaced = client->execSqlSync("SELECT ' 42 ' AS v");
    CHECK(spaced[0]["v"].as<int>() == 42);

    const auto plus = client->execSqlSync("SELECT '+7' AS v");
    CHECK(plus[0]["v"].as<int>() == 7);

    const auto frac = client->execSqlSync("SELECT '1.5x' AS v");
    CHECK(frac[0]["v"].as<float>() == 1.5f);
    CHECK(frac[0]["v"].as<double>() == 1.5);

    bool outOfRange = false;
    try
    {
        const auto big = client->execSqlSync("SELECT '9999999999' AS v");
        (void)big[0]["v"].as<int>();
    }
    catch (const std::out_of_range &)
    {
        outOfRange = true;
    }
    CHECK(outOfRange);

    const auto bigClamp = client->execSqlSync("SELECT '9999999999' AS v");
    CHECK(bigClamp[0]["v"].as<short>() ==
          (std::numeric_limits<short>::max)());

    const auto huge = client->execSqlSync("SELECT '9999999999999999999' AS v");
    CHECK(huge[0]["v"].as<long long>() ==
          (std::numeric_limits<long long>::max)());

    bool invalidArg = false;
    try
    {
        const auto empty = client->execSqlSync("SELECT '' AS v");
        (void)empty[0]["v"].as<int>();
    }
    catch (const std::invalid_argument &)
    {
        invalidArg = true;
    }
    CHECK(invalidArg);
}

struct M7TestModel
{
    using PrimaryKeyType = int;
    inline static const std::string primaryKeyName{"id"};
    inline static const std::string tableName{"tm3"};
    // Mapper.h mentions T::primaryKeyName only in unevaluated contexts
    // (decltype default template arguments), so nothing odr-uses the
    // member (which tripped -Wunneeded-internal-declaration). This
    // accessor odr-uses it; as an implicitly-inline member function it
    // never warns as unused, and returning a reference avoids the gcc
    // -Waddress "address will never be NULL" that an address-of hits.
    static const std::string &primaryKeyNameRef()
    {
        return primaryKeyName;
    }
    int id{0};
    std::string name;
    explicit M7TestModel(const Row &row)
        : id(row["id"].as<int>()), name(row["name"].as<std::string>())
    {
    }
    static std::string sqlForFindingByPrimaryKey()
    {
        return "select * from tm3 where id = ?";
    }
    static std::string sqlForDeletingByPrimaryKey()
    {
        return "delete from tm3 where id = ?";
    }
    int getPrimaryKey() const
    {
        return id;
    }
};

void mapperDeadlineTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    client->execSqlSync("CREATE TABLE tm3(id INTEGER PRIMARY KEY, name TEXT)");
    client->execSqlSync("INSERT INTO tm3(id, name) VALUES(1, 'one')");

    Mapper<M7TestModel> mapper(client);
    const auto rows =
        mapper.findAll(Deadline::after(std::chrono::seconds{5}));
    CHECK(rows.size() == 1);
    if (rows.size() == 1)
    {
        CHECK(rows[0].id == 1);
        CHECK(rows[0].name == "one");
    }
    bool threwTimeout = false;
    try
    {
        (void)mapper.findAll(expiredDeadline());
    }
    catch (const TimeoutError &)
    {
        threwTimeout = true;
    }
    CHECK(threwTimeout);

#ifdef __cpp_impl_coroutine
    CoroMapper<M7TestModel> coro(client);
    auto a1 = coro.findByPrimaryKey(1, Deadline::after(std::chrono::seconds{5}));
    auto a2 = coro.findAll(Deadline::after(std::chrono::seconds{5}));
    auto a3 = coro.count(Criteria(), Deadline::after(std::chrono::seconds{5}));
    auto a4 = coro.deleteByPrimaryKey(1,
                                      Deadline::after(std::chrono::seconds{5}));
    auto a5 = coro.findBy(Criteria(), Deadline::after(std::chrono::seconds{5}));
    (void)a1;
    (void)a2;
    (void)a3;
    (void)a4;
    (void)a5;
#endif
}

void transQueueBoundTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    auto held = client->newTransaction();
    struct TransState
    {
        std::atomic<int> nulls{0};
        std::atomic<int> total{0};
    };
    auto state = std::make_shared<TransState>();
    for (int i = 0; i < 10001; ++i)
    {
        client->newTransactionAsync(
            [state](const std::shared_ptr<Transaction> &trans) {
                state->total.fetch_add(1);
                if (!trans)
                {
                    state->nulls.fetch_add(1);
                }
            });
    }
    // The 10001st waiter is rejected synchronously with nullptr; the
    // first 10000 are still queued behind the held transaction.
    CHECK(state->nulls.load() == 1);
    CHECK(state->total.load() == 1);
    held->rollback();
    held.reset();
    // Drain: queued waiters fire (and discard) their transactions.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{30};
    while (state->total.load() < 10001 &&
           std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    CHECK(state->total.load() == 10001);
    CHECK(state->nulls.load() == 1);
}

void managerConfigTests()
{
    Sqlite3Config cfg{};
    cfg.connectionNumber = 1;
    cfg.filename = ":memory:";
    cfg.name = "m7db";
    cfg.timeout = -1;
    cfg.maxQueuedBytes = 1024;
    DbClientManager manager;
    manager.addDbClient(cfg);
    manager.createDbClients({});
    auto client = manager.getDbClient("m7db");
    CHECK(client != nullptr);
    CHECK(client->maxQueuedBytes() == 1024);
}
#endif

}  // namespace

int main()
{
    try
    {
        binderFloatTests();
        binderArenaTests();
        dbConfigTests();
#if USE_SQLITE3
        byteBudgetTests();
        transactionByteBudgetTests();
        deadlineTests();
        fieldParseTests();
        mapperDeadlineTests();
        transQueueBoundTests();
        managerConfigTests();
#endif
    }
    catch (const std::exception &err)
    {
        std::cerr << "UNCAUGHT exception: " << err.what() << "\n";
        ++g_m7Failures;
    }
    catch (...)
    {
        std::cerr << "UNCAUGHT unknown exception\n";
        ++g_m7Failures;
    }
    std::cout << "phase_b42_m7_tests: " << (g_m7Checks - g_m7Failures) << "/"
              << g_m7Checks << " checks passed";
    if (g_m7Failures > 0)
        std::cout << " (" << g_m7Failures << " FAILED)";
    std::cout << "\n";
    return g_m7Failures == 0 ? 0 : 1;
}
