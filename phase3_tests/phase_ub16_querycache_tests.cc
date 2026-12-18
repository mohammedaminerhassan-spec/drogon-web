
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
        CHECK(client->calls == 1);
        CHECK(delivered.load() == 2);
        CHECK(cache.stats().l1Hits >= 1);
    }
    TenantContext::clear();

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
        CHECK(delivered.load() == 1);
        CHECK(cache.stats().puts == 0);
    }
    TenantContext::clear();
}

void inFlightInvalidationTests()
{
    TenantContext::clear();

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
        cache.invalidateTag("m9");
        client->completeNext(Result(nullptr));
        CHECK(delivered.load() == 1);
        CHECK(cache.stats().puts == 0);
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
    CHECK(cache.stats().puts == 1);

    cache.execSelectAsync(client, "SELECT 6", {}, {"o1"},
                          [onResult](const CachedQueryResult &) { onResult(); },
                          [onError](const std::exception_ptr &) { onError(); });
    CHECK(client->calls == 1);
    CHECK(delivered.load() == 3);

    cache.execSelectAsync(client, "SELECT 66", {}, {"other"},
                          [onResult](const CachedQueryResult &) { onResult(); },
                          [onError](const std::exception_ptr &) { onError(); });
    CHECK(client->calls == 2);
    client->completeNext(Result(nullptr));
    CHECK(delivered.load() == 4);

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
    CHECK(cache.stats().dbExecutions == 4);
    CHECK(cache.stats().puts == 3);
    TenantContext::clear();
}

}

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
