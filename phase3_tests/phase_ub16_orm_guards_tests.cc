// Phase UB16 ORM hardening guards.
//
// Covers the audit fixes that are testable deterministically:
//   L6  TransformBuilder::range() underflow validation
//   L7  Result(nullptr) null-guard consistency
//   L8  Mapper/CoroMapper deleteBy() empty-Criteria full-table guard
//   L15 Mapper::increment() signed-minimum negation guard
//   H2  ODBC transaction-control matcher (only when built with ODBC)
//   M13 PG migration advisory-lock re-check (needs a live PG server;
//       skipped gracefully otherwise)
//
// Standalone executable: own int main(), auto-registered by the
// phase_ub*_tests.cc glob in the top-level CMakeLists.txt.

#include <drogon/config.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/Exception.h>
#include <drogon/orm/Mapper.h>
#include <drogon/orm/Migrations.h>
#include <drogon/orm/Result.h>
#include <drogon/orm/TransformBuilder.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#if defined(DROGON_USE_ODBC)
#include "../orm_lib/src/odbc_impl/OdbcConnection.h"
#endif

using namespace drogon::orm;

static int g_ub16Checks = 0;
static int g_ub16Failures = 0;

#define CHECK(cond)                                                          \
    do                                                                       \
    {                                                                        \
        ++g_ub16Checks;                                                      \
        if (!(cond))                                                         \
        {                                                                    \
            ++g_ub16Failures;                                                \
            std::cerr << "FAIL phase_ub16 " << __FILE__ << ":" << __LINE__   \
                      << "  " << #cond << "\n";                              \
        }                                                                    \
    } while (0)

namespace
{

// Minimal model for the deleteBy/increment guards: assertMetaColumn()
// reads T::metaData_, the rest of the exercised paths only need the
// primary-key type and the table name.
struct Ub16Model
{
    using PrimaryKeyType = int;
    inline static const std::string primaryKeyName{"id"};
    inline static const std::string tableName{"ub16_model"};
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
    struct MetaData
    {
        const std::string colName_;
        const std::string colType_;
        const std::string colDatabaseType_;
        const long colLength_;
        const bool isAutoVal_;
        const bool isPrimaryKey_;
        const bool notNull_;
    };
    inline static const std::vector<MetaData> metaData_{
        {"id", "int", "INTEGER", 0, true, true, false},
        {"counter", "int", "INTEGER", 0, false, false, false}};
};

// Exposes the protected builder state for the range() validation test.
struct Ub16RangeProbe
    : public drogon::orm::TransformBuilder<Ub16Model, true, false>
{
    std::uint64_t limitVal() const
    {
        return limit_.has_value() ? *limit_ : 0;
    }
    std::uint64_t offsetVal() const
    {
        return offset_.has_value() ? *offset_ : 0;
    }
};

void rangeUnderflowTests()
{
    Ub16RangeProbe probe;
    probe.range(5, 10);
    CHECK(probe.offsetVal() == 5);
    CHECK(probe.limitVal() == 6);

    // Inverted range: to < from used to underflow limit_ to ~SIZE_MAX.
    Ub16RangeProbe inverted;
    bool threw = false;
    try
    {
        inverted.range(10, 5);
    }
    catch (const UsageError &)
    {
        threw = true;
    }
    CHECK(threw);

    // Degenerate single-element range is still valid.
    Ub16RangeProbe single;
    single.range(7, 7);
    CHECK(single.offsetVal() == 7);
    CHECK(single.limitVal() == 1);
}

void nullResultTests()
{
    // Result(nullptr) is a sentinel used across the ORM layer; every
    // accessor must treat it as an empty result instead of segfaulting.
    Result r(nullptr);
    CHECK(r.size() == 0);
    CHECK(r.empty());
    CHECK(r.capacity() == 0);
    CHECK(r.columns() == 0);
    CHECK(r.affectedRows() == 0);
    CHECK(r.insertId() == 0);
    CHECK(r.columnName(0) == nullptr);
    // valueView() already checked for null; the private getValue/isNull/
    // getLength it relies on are guarded the same way.
    CHECK(r.valueView(0, 0).empty());

    size_t rows = 0;
    for (const auto &row : r)
    {
        (void)row;
        ++rows;
    }
    CHECK(rows == 0);

    bool threw = false;
    try
    {
        (void)r.getSqlType(0);
    }
    catch (const std::out_of_range &)
    {
        threw = true;
    }
    CHECK(threw);

    threw = false;
    try
    {
        (void)r.getNativeTypeName(0);
    }
    catch (const std::out_of_range &)
    {
        threw = true;
    }
    CHECK(threw);
}

#if USE_SQLITE3

void emptyCriteriaDeleteTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    client->execSqlSync("CREATE TABLE ub16_model(id INTEGER PRIMARY KEY, "
                        "counter INTEGER)");
    client->execSqlSync("INSERT INTO ub16_model(id, counter) VALUES(1, 10)");
    client->execSqlSync("INSERT INTO ub16_model(id, counter) VALUES(2, 20)");

    Mapper<Ub16Model> mapper(client);

    // Synchronous: empty Criteria must throw instead of wiping the table.
    bool threw = false;
    try
    {
        (void)mapper.deleteBy(Criteria());
    }
    catch (const UsageError &)
    {
        threw = true;
    }
    CHECK(threw);

    // Asynchronous: the error goes to the exception callback.
    bool ecbCalled = false;
    mapper.deleteBy(Criteria(),
                    [](size_t) { CHECK(false); },
                    [&ecbCalled](const DrogonDbException &) { ecbCalled = true; });
    CHECK(ecbCalled);

    // Future: the exception surfaces through the promise.
    auto fut = mapper.deleteFutureBy(Criteria());
    bool futThrew = false;
    try
    {
        (void)fut.get();
    }
    catch (const std::exception &)
    {
        futThrew = true;
    }
    CHECK(futThrew);

    // The rows survived all three attempts.
    const auto rows =
        client->execSqlSync("SELECT count(*) AS n FROM ub16_model");
    CHECK(rows.size() == 1);
    if (rows.size() == 1)
    {
        CHECK(rows[0]["n"].as<int>() == 2);
    }

    // A non-empty Criteria still deletes exactly the matched rows.
    CHECK(mapper.deleteBy(Criteria("id", 1)) == 1);
    const auto after =
        client->execSqlSync("SELECT count(*) AS n FROM ub16_model");
    CHECK(after.size() == 1);
    if (after.size() == 1)
    {
        CHECK(after[0]["n"].as<int>() == 1);
    }
}

void incrementMinimumTests()
{
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    client->execSqlSync("CREATE TABLE ub16_model(id INTEGER PRIMARY KEY, "
                        "counter INTEGER)");
    client->execSqlSync("INSERT INTO ub16_model(id, counter) VALUES(1, 10)");

    Mapper<Ub16Model> mapper(client);

    // Synchronous: negating INT_MIN is UB; the guard must throw instead
    // (and leave the row untouched).
    bool threw = false;
    try
    {
        (void)mapper.increment({"counter"},
                               Criteria("id", 1),
                               std::numeric_limits<int>::min());
    }
    catch (const UsageError &)
    {
        threw = true;
    }
    CHECK(threw);
    {
        const auto rows = client->execSqlSync(
            "SELECT counter FROM ub16_model WHERE id = 1");
        CHECK(rows.size() == 1);
        if (rows.size() == 1)
        {
            CHECK(rows[0]["counter"].as<int>() == 10);
        }
    }

    // Asynchronous: UsageError via the exception callback.
    bool ecbCalled = false;
    mapper.increment({"counter"},
                     [](size_t) { CHECK(false); },
                     [&ecbCalled](const DrogonDbException &) { ecbCalled = true; },
                     Criteria("id", 1),
                     std::numeric_limits<int>::min());
    CHECK(ecbCalled);

    // Future: UsageError via the promise.
    auto fut = mapper.incrementFuture({"counter"},
                                      Criteria("id", 1),
                                      std::numeric_limits<int>::min());
    bool futThrew = false;
    try
    {
        (void)fut.get();
    }
    catch (const std::exception &)
    {
        futThrew = true;
    }
    CHECK(futThrew);

    // Ordinary negative increments still work (negation guard is
    // transparent for representable magnitudes).
    CHECK(mapper.increment({"counter"}, Criteria("id", 1), -3) == 1);
    {
        const auto rows = client->execSqlSync(
            "SELECT counter FROM ub16_model WHERE id = 1");
        CHECK(rows.size() == 1);
        if (rows.size() == 1)
        {
            CHECK(rows[0]["counter"].as<int>() == 7);
        }
    }
    // And positive increments too.
    CHECK(mapper.increment({"counter"}, Criteria("id", 1), 5) == 1);
    {
        const auto rows = client->execSqlSync(
            "SELECT counter FROM ub16_model WHERE id = 1");
        CHECK(rows.size() == 1);
        if (rows.size() == 1)
        {
            CHECK(rows[0]["counter"].as<int>() == 12);
        }
    }
}

#endif  // USE_SQLITE3

#if defined(DROGON_USE_ODBC)

void odbcTransactionControlTests()
{
    using Control = OdbcConnection::TransactionControl;
    // Exact transaction-start statements are intercepted.
    CHECK(OdbcConnection::classifyTransactionControl("BEGIN") ==
          Control::Begin);
    CHECK(OdbcConnection::classifyTransactionControl("begin") ==
          Control::Begin);
    CHECK(OdbcConnection::classifyTransactionControl("BEGIN;") ==
          Control::Begin);
    CHECK(OdbcConnection::classifyTransactionControl("begin transaction") ==
          Control::Begin);
    CHECK(OdbcConnection::classifyTransactionControl("BEGIN TRANSACTION;") ==
          Control::Begin);
    CHECK(OdbcConnection::classifyTransactionControl("begin work") ==
          Control::Begin);
    CHECK(OdbcConnection::classifyTransactionControl("  BEGIN\tWORK  ") ==
          Control::Begin);
    CHECK(OdbcConnection::classifyTransactionControl("commit") ==
          Control::Commit);
    CHECK(OdbcConnection::classifyTransactionControl("COMMIT;") ==
          Control::Commit);
    CHECK(OdbcConnection::classifyTransactionControl("rollback") ==
          Control::Rollback);
    CHECK(OdbcConnection::classifyTransactionControl("ROLLBACK;") ==
          Control::Rollback);

    // Anything else starting with "begin" must NOT be intercepted: an
    // Oracle PL/SQL anonymous block or other statement would otherwise
    // be silently swallowed with AUTOCOMMIT left off.
    CHECK(OdbcConnection::classifyTransactionControl(
              "BEGIN my_proc; END;") == Control::None);
    CHECK(OdbcConnection::classifyTransactionControl(
              "BEGIN ISOLATION LEVEL SERIALIZABLE") == Control::None);
    CHECK(OdbcConnection::classifyTransactionControl(
              "BEGIN DEFERRED TRANSACTION") == Control::None);
    CHECK(OdbcConnection::classifyTransactionControl("BEGINNER") ==
          Control::None);
    CHECK(OdbcConnection::classifyTransactionControl("beginner's house") ==
          Control::None);
    CHECK(OdbcConnection::classifyTransactionControl("SELECT 1") ==
          Control::None);
    CHECK(OdbcConnection::classifyTransactionControl("") == Control::None);
    CHECK(OdbcConnection::classifyTransactionControl(";") == Control::None);
    CHECK(OdbcConnection::classifyTransactionControl("beg") ==
          Control::None);
}

#else

void odbcTransactionControlTests()
{
    std::cout << "[ub16] SKIP ODBC transaction-control matcher: build "
                 "without DROGON_USE_ODBC\n";
}

#endif  // DROGON_USE_ODBC

void migrationRecheckTests()
{
    // M13 (PG advisory xact lock + in-transaction re-check) needs a live
    // PostgreSQL server and two concurrent MigrationRunner appliers to
    // observe the race; it cannot be exercised deterministically here.
    // The standard migration flow (ensureTable/isApplied/applyUp
    // idempotency) is covered on SQLite by the phase3 suite.
    const char *pgConn = std::getenv("DROGON_TEST_PG_CONNINFO");
    if (pgConn == nullptr || *pgConn == '\0')
    {
        std::cout << "[ub16] SKIP migration re-check: no PostgreSQL "
                     "(set DROGON_TEST_PG_CONNINFO to enable)\n";
        return;
    }
    try
    {
        auto client = DbClient::newPgClient(pgConn, 1);
        MigrationRunner runner(client);
        Migration mig;
        mig.version = "ub16-m13";
        mig.name = "recheck smoke";
        mig.upSql = "CREATE TABLE IF NOT EXISTS ub16_m13(x INTEGER);";
        mig.downSql = "DROP TABLE IF EXISTS ub16_m13;";
        CHECK(runner.applyUp(mig,
                             drogon::Deadline::after(
                                 std::chrono::seconds{10})));
        // Second applyUp must report "already applied" (the pre-check
        // path; the in-transaction re-check only kicks in for concurrent
        // appliers).
        CHECK(!runner.applyUp(mig,
                              drogon::Deadline::after(
                                  std::chrono::seconds{10})));
        CHECK(runner.applyDown(mig,
                               drogon::Deadline::after(
                                   std::chrono::seconds{10})));
    }
    catch (const std::exception &e)
    {
        std::cerr << "[ub16] migration re-check smoke failed: " << e.what()
                  << "\n";
        ++g_ub16Failures;
    }
}

}  // namespace

int main()
{
    try
    {
        rangeUnderflowTests();
        nullResultTests();
#if USE_SQLITE3
        emptyCriteriaDeleteTests();
        incrementMinimumTests();
#endif
        odbcTransactionControlTests();
        migrationRecheckTests();
    }
    catch (const std::exception &err)
    {
        std::cerr << "UNCAUGHT exception: " << err.what() << "\n";
        ++g_ub16Failures;
    }
    catch (...)
    {
        std::cerr << "UNCAUGHT unknown exception\n";
        ++g_ub16Failures;
    }
    std::cout << "phase_ub16_orm_guards_tests: "
              << (g_ub16Checks - g_ub16Failures) << "/" << g_ub16Checks
              << " checks passed";
    if (g_ub16Failures > 0)
    {
        std::cout << " (" << g_ub16Failures << " FAILED)";
    }
    std::cout << "\n";
    return g_ub16Failures == 0 ? 0 : 1;
}
