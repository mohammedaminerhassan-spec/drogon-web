#pragma once

#include <drogon/HttpResponse.h>
#include <drogon/plugins/Plugin.h>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace drogon
{
namespace plugin
{
// HealthCheck plugin: liveness and readiness HTTP endpoints.
//
// Liveness (default GET /healthz) always answers 200 while the process
// serves HTTP. It runs no checkers and touches no dependency, so a
// passing liveness probe only proves the event loop is alive.
//
// Readiness (default GET /readyz) runs every registered checker and
// answers 200 only if all of them pass before the overall deadline,
// otherwise 503. Checkers run concurrently: sync checkers inline on
// the handler thread, async checkers whenever they call back.
//
// Response bodies (Content-Type: application/json):
//
//   Liveness, always:
//     200 {"status":"ok"}
//
//   Readiness, all checks pass:
//     200 {"status":"ok","checks":{"<name>":{"status":"ok","detail":"<detail>"},...}}
//
//   Readiness, any check fails, throws, is missing, or the deadline
//   expires:
//     503 {"status":"error","checks":{"<name>":{"status":"ok|fail","detail":"<detail>"},...}}
//
// A check that never reports before the deadline is reported as
// {"status":"fail","detail":"timeout"}. The "detail" key is always
// present and may be empty. Detail text is checker-supplied and is
// capped at 512 bytes. Dependency exception text is logged on the
// server and is not copied into the response. Do not expose the
// readiness endpoint to untrusted clients: it reveals dependency
// names and coarse health state.
//
// Configuration (the "config" object of this plugin in the
// plugins config):
//
//   "liveness_path":  string, default "/healthz".
//                     Must be non-empty and start with '/'.
//   "readiness_path": string, default "/readyz". Same rules. If it
//                     equals the liveness path, the readiness route
//                     is not registered and an error is logged.
//   "timeout_ms":     integer, default 1000. Overall readiness
//                     deadline in milliseconds. Values <= 0 fall back
//                     to 1000; values above 60000 are clamped to 60000.
//   "check_db":       array of strings (DbClient names) or a single
//                     string. Each name registers a built-in checker
//                     named "db:<client-name>" that runs SELECT 1
//                     through execSqlAsync. A name with no configured
//                     DbClient fails the check (checked through
//                     hasDbClient, so a bad name cannot abort).
//   "check_redis":    array of strings (RedisClient names) or a
//                     single string. Each name registers a built-in
//                     checker named "redis:<client-name>" that runs
//                     PING through execCommandAsync. Only available
//                     when drogon was built with Redis support
//                     (USE_REDIS); otherwise the checker reports
//                     "redis not compiled in". WARNING: there is no
//                     hasRedisClient() guard in the framework, so a
//                     configured name must match a configured
//                     RedisClient exactly. In assert-enabled builds a
//                     wrong name aborts inside RedisClientManager
//                     before this plugin can guard against it.
//
// Example plugins config entry:
//
//   {
//     "name": "drogon::plugin::HealthCheck",
//     "dependencies": [],
//     "config": {
//       "liveness_path": "/healthz",
//       "readiness_path": "/readyz",
//       "timeout_ms": 1000,
//       "check_db": ["main"],
//       "check_redis": ["default"]
//     }
//   }
//
// Registering custom checkers, after the app is running:
//
//   auto *health = drogon::app().getPlugin<drogon::plugin::HealthCheck>();
//   health->addSyncChecker("config-loaded", [](std::string &detail) {
//       // Quick non-blocking probes only. See addSyncChecker.
//       return configLoaded_.load();
//   });
//   health->addChecker("upstream", [](HealthCheck::AsyncCompletion done) {
//       // Start real I/O here and call done(ok, detail) exactly once,
//       // from any thread. Calling it more than once is harmless:
//       // only the first call counts.
//       ...;
//   });
//
// The registry is mutex-guarded and may be modified from any thread
// at any time. Re-registering an existing name replaces the checker.
class DROGON_EXPORT HealthCheck
    : public drogon::Plugin<HealthCheck>,
      public std::enable_shared_from_this<HealthCheck>
{
  public:
    // Synchronous checker. Receives an empty detail string to fill
    // with a short human-readable note that is echoed in the
    // readiness response. Must return quickly: it runs inline on
    // the HTTP handler thread and a slow sync checker delays that
    // event loop for every other request on it. Suitable only for
    // fast, non-blocking probes of in-process state (a flag, a
    // counter, a cache lookup). For anything that waits on I/O use
    // addChecker with the async model. Exceptions are caught and
    // reported as a failed check.
    using SyncChecker = std::function<bool(std::string &detail)>;

    // Completion callback handed to an async checker. Call it
    // exactly once with the verdict. The plugin tolerates extra
    // calls (only the first counts) and calls from any thread.
    using AsyncCompletion = std::function<void(bool ok, std::string detail)>;

    // Asynchronous checker. Preferred for real I/O: start the
    // operation, then invoke the completion when it finishes. The
    // overall readiness deadline still applies, so a checker that
    // never calls back is reported as a timeout failure.
    using AsyncChecker = std::function<void(AsyncCompletion)>;

    HealthCheck()
    {
    }

    ~HealthCheck() override
    {
    }

    void initAndStart(const Json::Value &config) override;
    void shutdown() override;

    // Registers (or replaces) an async checker under name.
    // Empty names and empty functions are logged and ignored.
    void addChecker(const std::string &name, AsyncChecker checker);

    // Registers (or replaces) a sync checker under name. The
    // checker runs inline on the handler thread; see SyncChecker.
    void addSyncChecker(const std::string &name, SyncChecker checker);

    // Removes the checker registered under name. Returns true if a
    // checker was removed. In-flight readiness evaluations keep the
    // snapshot they started with.
    bool removeChecker(const std::string &name);

    // Removes every checker, including the built-in db/redis ones
    // registered from config.
    void clearCheckers();

    // Snapshot of the registered checker names, in registration
    // order.
    std::vector<std::string> checkerNames() const;

    const std::string &livenessPath() const
    {
        return livenessPath_;
    }

    const std::string &readinessPath() const
    {
        return readinessPath_;
    }

    int timeoutMs() const
    {
        return timeoutMs_;
    }

  private:
    struct CheckerEntry
    {
        std::string name;
        AsyncChecker run;
    };

    // Locking is done inside. Used by the public API and by config
    // handling in initAndStart.
    void upsertChecker(std::string name, AsyncChecker checker);

    static AsyncChecker makeDbChecker(std::string clientName);
    static AsyncChecker makeRedisChecker(std::string clientName);

    void handleReadiness(
        std::function<void(const HttpResponsePtr &)> &&callback);

    mutable std::mutex checkersMutex_;
    std::vector<CheckerEntry> checkers_;
    std::string livenessPath_{"/healthz"};
    std::string readinessPath_{"/readyz"};
    int timeoutMs_{1000};
};
}
}
