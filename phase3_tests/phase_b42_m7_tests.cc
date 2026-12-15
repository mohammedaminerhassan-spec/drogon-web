#include <drogon/config.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/Exception.h>
#include <drogon/orm/Migrations.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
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
#endif

}  // namespace

int main()
{
    try
    {
        binderFloatTests();
#if USE_SQLITE3
        byteBudgetTests();
        transactionByteBudgetTests();
        deadlineTests();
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
