// Phase UB16 QueryCache hardening tests.
//
// Covers the audit fixes that are testable deterministically without a
// live Redis server, using a DbClient fake that defers query completion
// so a query can be held "in flight" across tenant switches,
// invalidations and further queries on a single thread:
//   S1  tenant-generation fail-closed store guard
//   M9  in-flight stores dropped across invalidateTag()/clear()
//   O1  single-flight request coalescing (+ error fan-out)
//
// Redis-only aspects (M7 tag-set EXPIRE, M8 L2 DEL, the L2 promotion
// path) require a live Redis server and are skipped with a note.
//
// Standalone executable: own int main(), auto-registered by the
// phase_ub*_tests.cc glob in the top-level CMakeLists.txt.

#include <drogon/config.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/Exception.h>
#include <drogon/orm/QueryCache.h>
#include <drogon/security/MultiTenancy.h>

#include <atomic>
#include <deque>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace drogon::orm;
using drogon::security::TenantContext;

static int g_ub16QcChecks = 0;
static int g_ub16QcFailures = 0;

#define CHECK(cond)                                                          \
    do                                                                       \
    {                                                                        \
        ++g_ub16QcChecks;                                                    \
        if (!(cond))                                                         \
        {                                                                    \
            ++g_ub16QcFailures;                                              \
            std::cerr << "FAIL phase_ub16_qc " << __FILE__ << ":"            \
                      << __LINE__ << "  " << #cond << "\n";                  \
        }                                                                    \
    } while (0)

namespace
{

// A DbClient that captures exec callbacks and fires them on demand, so
// tests can hold queries in flight deterministically on one thread.
class DeferredFakeClient : public DbClient
{
  public:
    DeferredFakeClient()
    {
        type_ = ClientType::Sqlite3;
    }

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

    void completeNext(const Result &result)
    {
        auto entry = std::move(pending_.front());
        pending_.pop_front();
        if (entry.first)
        {
            entry.first(result);
        }
    }
    void failNext(const std::exception_ptr &error)
    {
        auto entry = std::move(pending_.front());
        pending_.pop_front();
        if (entry.second)
        {
            entry.second(error);
        }
    }
    size_t pendingCount() const noexcept
    {
        return pending_.size();
    }

  private:
    void execSql(const char *,
                 size_t,
                 size_t,
                 std::vector<const char *> &&,
                 std::vector<int> &&,
                 std::vector<int> &&,
                 ResultCallback &&rcb,
                 std::function<void(const std::exception_ptr &)> &&
                     exceptCallback) override
    {
        ++calls;
        pending_.emplace_back(std::move(rcb), std::move(exceptCallback));
    }

    std::deque<std::pair<ResultCallback,
                         std::function<void(const std::exception_ptr &)>>>
        pending_;
};

using CountFn = std::function<void()>;

void tenantGenerationTests()
{
    TenantContext::clear();

    // Control: unchanged tenant during flight -> result is cached and a
    // second identical query is an L1 hit.
    {
        QueryCache cache;
        auto client = std::make_shared<DeferredFakeClient>();
        TenantContext::set("tenantA");
        std::atomic<int> delivered{0};
        const CountFn onResult = [&delivered]() { ++delivered; };
        cache.execSelectAsync(client,
                              "SELECT 1",
                              {},
                              {"ctl"},
                              [onResult](const CachedQueryResult &) { onResult(); },
                              [](const std::exception_ptr &) { CHECK(false); });
        CHECK(client->calls == 1);
        client->completeNext(Result(nullptr));
        CHECK(delivered.load() == 1);
        CHECK(cache.stats().puts == 1);

        cache.execSelectAsync(client,
                              "SELECT 1",
                              {},
                              {"ctl"},
                              [onResult](const CachedQueryResult &) { onResult(); },
                              [](const std::exception_ptr &) { CHECK(false); });
        CHECK(client->calls == 1);  // L1 hit: no new DB query
        CHECK(delivered.load() == 2);
        CHECK(cache.stats().l1Hits >= 1);
    }
    TenantContext::clear();

    // S1 fail-closed: the tenant context changed on the issuing thread
    // while the query was in flight (another request installed its own
    // tenant across a suspension point): the result is still delivered,
    // but it must NOT be cached under a key that may no longer match the
    // caller's tenant.
    {
        QueryCache cache;
        auto client = std::make_shared<DeferredFakeClient>();
        TenantContext::set("tenantX");
        std::atomic<int> delivered{0};
        const CountFn onResult = [&delivered]() { ++delivered; };
        cache.execSelectAsync(client,
                              "SELECT 2",
                              {},
                              {"s1"},
                              [onResult](const CachedQueryResult &) { onResult(); },
                              [](const std::exception_ptr &) { CHECK(false); });
        CHECK(client->calls == 1);
        TenantContext::set("tenantY");
        client->completeNext(Result(nullptr));
        CHECK(delivered.load() == 1);     // delivered...
        CHECK(cache.stats().puts == 0);   // ...but not cached
    }
    TenantContext::clear();
}

void inFlightInvalidationTests()
{
    TenantContext::clear();

    // Control: without invalidation the in-flight store lands.
    {
        QueryCache cache;
        auto client = std::make_shared<DeferredFakeClient>();
        std::atomic<int> delivered{0};
        cache.execSelectAsync(client,
                              "SELECT 3",
                              {},
                              {"m9ctl"},
                              [&delivered](const CachedQueryResult &) { ++delivered; },
                              [](const std::exception_ptr &) { CHECK(false); });
        client->completeNext(Result(nullptr));
        CHECK(delivered.load() == 1);
        CHECK(cache.stats().puts == 1);
    }

    // M9: a store issued before invalidateTag() must be dropped, so the
    // just-invalidated rows do not resurrect.
    {
        QueryCache cache;
        auto client = std::make_shared<DeferredFakeClient>();
        std::atomic<int> delivered{0};
        cache.execSelectAsync(client,
                              "SELECT 4",
                              {},
                              {"m9"},
                              [&delivered](const CachedQueryResult &) { ++delivered; },
                              [](const std::exception_ptr &) { CHECK(false); });
        CHECK(client->calls == 1);
        cache.invalidateTag("m9");  // nothing indexed yet; bumps epoch
        client->completeNext(Result(nullptr));
        CHECK(delivered.load() == 1);  // delivered...
        CHECK(cache.stats().puts == 0);  // ...store dropped
        // A query issued after the invalidation caches normally.
        cache.execSelectAsync(client,
                              "SELECT 4",
                              {},
                              {"m9"},
                              [&delivered](const CachedQueryResult &) { ++delivered; },
                              [](const std::exception_ptr &) { CHECK(false); });
        CHECK(client->calls == 2);
        client->completeNext(Result(nullptr));
        CHECK(delivered.load() == 2);
        CHECK(cache.stats().puts == 1);
    }

    // M9: same for clear().
    {
        QueryCache cache;
        auto client = std::make_shared<DeferredFakeClient>();
        std::atomic<int> delivered{0};
        cache.execSelectAsync(client,
                              "SELECT 5",
                              {},
                              {"clr"},
                              [&delivered](const CachedQueryResult &) { ++delivered; },
                              [](const std::exception_ptr &) { CHECK(false); });
        CHECK(client->calls == 1);
        cache.clear();
        client->completeNext(Result(nullptr));
        CHECK(delivered.load() == 1);
        CHECK(cache.stats().puts == 0);
    }
    TenantContext::clear();

    std::cout << "[ub16] SKIP Redis L2 aspects (M7 tag EXPIRE, M8 L2 DEL, "
                 "L2 promotion): no Redis server in this suite\n";
}

void singleFlightTests()
{
    TenantContext::clear();
    QueryCache cache;
    auto client = std::make_shared<DeferredFakeClient>();
    std::atomic<int> delivered{0};
    std::atomic<int> failed{0};
    const CountFn onResult = [&delivered]() { ++delivered; };
    const CountFn onError = [&failed]() { ++failed; };

    // O1: two concurrent misses on the same key+tags coalesce into one
    // DB round trip; both waiters get the result.
    cache.execSelectAsync(client, "SELECT 6", {}, {"o1"},
                          [onResult](const CachedQueryResult &) { onResult(); },
                          [onError](const std::exception_ptr &) { onError(); });
    cache.execSelectAsync(client, "SELECT 6", {}, {"o1"},
                          [onResult](const CachedQueryResult &) { onResult(); },
                          [onError](const std::exception_ptr &) { onError(); });
    CHECK(client->calls == 1);
    CHECK(cache.stats().dbExecutions == 1);

    client->completeNext(Result(nullptr));
    CHECK(delivered.load() == 2);
    CHECK(cache.stats().puts == 1);  // stored exactly once

    // A later query is an L1 hit.
    cache.execSelectAsync(client, "SELECT 6", {}, {"o1"},
                          [onResult](const CachedQueryResult &) { onResult(); },
                          [onError](const std::exception_ptr &) { onError(); });
    CHECK(client->calls == 1);
    CHECK(delivered.load() == 3);

    // Heterogeneous tags do not join the record (the stored entry is
    // indexed under the initiator's tags): an independent query runs.
    cache.execSelectAsync(client, "SELECT 66", {}, {"other"},
                          [onResult](const CachedQueryResult &) { onResult(); },
                          [onError](const std::exception_ptr &) { onError(); });
    CHECK(client->calls == 2);
    client->completeNext(Result(nullptr));
    CHECK(delivered.load() == 4);

    // Errors fan out to every coalesced waiter; the record is removed so
    // the next query starts a fresh in-flight entry.
    cache.execSelectAsync(client, "SELECT 7", {}, {"o1e"},
                          [onResult](const CachedQueryResult &) { onResult(); },
                          [onError](const std::exception_ptr &) { onError(); });
    cache.execSelectAsync(client, "SELECT 7", {}, {"o1e"},
                          [onResult](const CachedQueryResult &) { onResult(); },
                          [onError](const std::exception_ptr &) { onError(); });
    CHECK(client->calls == 3);
    client->failNext(
        std::make_exception_ptr(std::runtime_error("db down")));
    CHECK(failed.load() == 2);
    CHECK(client->pendingCount() == 0);

    cache.execSelectAsync(client, "SELECT 7", {}, {"o1e"},
                          [onResult](const CachedQueryResult &) { onResult(); },
                          [onError](const std::exception_ptr &) { onError(); });
    CHECK(client->calls == 4);
    client->completeNext(Result(nullptr));
    CHECK(delivered.load() == 5);
    // Four DB round trips were issued: SELECT 6 (coalesced pair),
    // SELECT 66, SELECT 7 (coalesced pair, then failed), and the fresh
    // SELECT 7 after the error fan-out removed the record. dbExecutions
    // counts every issued query (the failed one included); only the
    // three successful stores bump puts.
    CHECK(cache.stats().dbExecutions == 4);
    CHECK(cache.stats().puts == 3);
    TenantContext::clear();
}

}  // namespace

int main()
{
    try
    {
        tenantGenerationTests();
        inFlightInvalidationTests();
        singleFlightTests();
    }
    catch (const std::exception &err)
    {
        std::cerr << "UNCAUGHT exception: " << err.what() << "\n";
        ++g_ub16QcFailures;
    }
    catch (...)
    {
        std::cerr << "UNCAUGHT unknown exception\n";
        ++g_ub16QcFailures;
    }
    std::cout << "phase_ub16_querycache_tests: "
              << (g_ub16QcChecks - g_ub16QcFailures) << "/" << g_ub16QcChecks
              << " checks passed";
    if (g_ub16QcFailures > 0)
    {
        std::cout << " (" << g_ub16QcFailures << " FAILED)";
    }
    std::cout << "\n";
    return g_ub16QcFailures == 0 ? 0 : 1;
}
