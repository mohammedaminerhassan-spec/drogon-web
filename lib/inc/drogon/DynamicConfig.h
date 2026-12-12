#pragma once

#include <drogon/exports.h>
#include <json/json.h>
#include <trantor/utils/NonCopyable.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#if !defined(__cpp_lib_atomic_shared_ptr) || \
    __cpp_lib_atomic_shared_ptr < 201711L
#error "drogon::DynamicConfig requires C++20 std::atomic<std::shared_ptr<...>>"
#endif

namespace drogon
{
// DynamicConfig: a single JSON configuration file watched for changes,
// with an atomically swapped immutable snapshot that any thread can read
// without locking. Linux-only (inotify), userver dynamic-config style.
//
// The file is parsed with the same policy as JsonConfigAdapter:
// drogon::detail::tryParseJsonFast (simdjson) first, jsoncpp CharReader
// fallback second (so // and /* */ comments are tolerated: simdjson
// rejects them, the fallback accepts them). The document root must be a
// JSON object. Files larger than kMaxFileBytes (1 MiB) are rejected.
//
// Usage:
//   auto cfg = drogon::DynamicConfig::create("/etc/myapp/config.json");
//   auto host = cfg->getString("server.host", "127.0.0.1");
//   auto id = cfg->onChange([](const drogon::DynamicConfig::Snapshot &s) {
//       // react to the new snapshot
//   });
//
// Thread safety:
// - snapshot() is a single atomic load of
//   std::atomic<std::shared_ptr<const Json::Value>>; it takes no lock and
//   always returns a fully built, immutable document. It never returns
//   null for an object produced by create() (failed reloads keep the old
//   snapshot). Old snapshots stay valid as long as the caller keeps the
//   shared_ptr, even across later reloads.
// - getString/getInt/getUInt/getDouble/getBool/contains each take one
//   snapshot and walk it, so a single call never observes a torn document.
//   Separate calls may observe different snapshots; take snapshot() once
//   when several keys must be consistent with each other.
// - Dotted paths walk JSON objects only ("a.b.c"). There is no array
//   indexing in v1; use snapshot() directly for arrays. An empty path, or
//   any missing segment, yields the caller-supplied default. Type policy
//   is strict (documented per getter in the .cc file): no string<->number
//   or number<->bool coercions except numeric widening between
//   int/uint/double as documented per getter.
// - onChange/unsubscribe may be called from any thread, including from
//   inside a change callback. Subscribers are copied under a lock and
//   invoked with no DynamicConfig lock held, so callbacks may safely call
//   snapshot(), the get* helpers, onChange() and unsubscribe().
// - reloadNow() may be called from any thread (including a callback).
//   Concurrent reloads are serialized; the file is re-read on each call.
//
// Callbacks and threading:
// - Automatic reloads (file change detected by the watcher) invoke
//   callbacks on the dedicated watcher thread, after the new snapshot has
//   been installed and validated. reloadNow() invokes callbacks on the
//   calling thread. A callback therefore must not assume a fixed thread,
//   must be fast (a slow callback delays the next watcher reload), and
//   must not throw: exceptions are caught, logged with LOG_ERROR, and do
//   not prevent other subscribers from running or kill the watcher.
// - Registering a callback does not replay the current snapshot; call
//   snapshot() for the current value. A reload whose parsed document
//   equals the current snapshot (jsoncpp semantic equality) installs
//   nothing and notifies nobody.
// - Callbacks must not call stop() (logged and ignored when attempted
//   from the watcher thread) and must not release the last
//   shared_ptr<DynamicConfig>: destroying the object joins the watcher
//   thread, which must happen on an owner thread, never inside a
//   callback running on that watcher thread. Keep an owning reference
//   outside callbacks for the lifetime of the subscription.
//
// Errors:
// - create() throws std::runtime_error (path + reason) when the initial
//   read or parse fails; no object is produced in that case.
// - After a successful create(), a failed reload never discards the last
//   good snapshot: the old snapshot stays installed, lastError() reports
//   the failure, and the failure is logged with LOG_ERROR. A subsequent
//   successful reload (even one that finds identical content) clears
//   lastError(). reloadNow() returns true only when a new snapshot was
//   actually installed; distinguish "unchanged" (false, empty lastError)
//   from "failed" (false, non-empty lastError) via lastError().
// - Only create() throws. The remaining methods do not throw on bad
//   input files (get* return defaults; reloadNow returns false).
//
// Watcher lifecycle:
// - create() performs the initial load and starts the watcher. start()
//   and stop() are idempotent and restartable (stop() then start()
//   re-arms watching). The destructor stops and joins the watcher.
//   stop() latency is bounded by the watcher poll slice (~100 ms) plus
//   any in-flight callback execution.
//
// File watching notes (see DynamicConfig.cc for the full design):
// - The containing directory is watched, not the file, so the common
//   atomic-replace pattern (write temp file, rename over the config)
//   keeps working: rename produces IN_MOVED_TO for the base name, and
//   every reload re-opens the path, picking up the new inode. Editors
//   that save in place (IN_MODIFY/IN_CLOSE_WRITE) and unlink+recreate
//   (IN_DELETE/IN_CREATE) are handled too. Bursts are debounced with a
//   50 ms quiet period (1 s maximum delay) so a multi-event save causes
//   a single reload.
// - A 1 s stat-based safety poll (device/inode/size/mtime) covers missed
//   or overflowed inotify events and the symlink case: if filePath is a
//   symlink whose target is edited in place in another directory, no
//   inotify event fires on the link directory, but the stat follows the
//   link and the safety poll reloads. Path is used as given (never
//   canonicalized), so replacing the symlink itself also works.
class DROGON_EXPORT DynamicConfig : public trantor::NonCopyable
{
  public:
    using Snapshot = std::shared_ptr<const Json::Value>;
    using ChangeCallback = std::function<void(const Snapshot &)>;
    using SubscriberId = uint64_t;

    static constexpr size_t kMaxFileBytes = 1024 * 1024;

    // Loads filePath (must exist, be a regular file, parse as a JSON
    // object document) and starts the watcher. Throws std::runtime_error
    // with path + reason when the initial load fails.
    static std::shared_ptr<DynamicConfig> create(const std::string &filePath);

    ~DynamicConfig();
    DynamicConfig(const DynamicConfig &) = delete;
    DynamicConfig &operator=(const DynamicConfig &) = delete;
    DynamicConfig(DynamicConfig &&) = delete;
    DynamicConfig &operator=(DynamicConfig &&) = delete;

    // Current immutable snapshot: one atomic load, no lock. Non-null for
    // any object returned by create().
    Snapshot snapshot() const
    {
        return snapshot_.load();
    }

    // Watched path exactly as passed to create() (not canonicalized).
    const std::string &filePath() const noexcept
    {
        return filePath_;
    }

    // Empty when the last load attempt succeeded (or none failed yet).
    std::string lastError() const;

    bool watching() const noexcept
    {
        return watcherRunning_.load();
    }

    // 0 for the initial snapshot; +1 per accepted reload.
    uint64_t generation() const noexcept
    {
        return generation_.load();
    }

    // Dotted-path lookups walking snapshot objects. Missing key or type
    // mismatch yields defaultValue. See class docs for the type policy.
    std::string getString(std::string_view dottedPath,
                          std::string defaultValue) const;
    int64_t getInt(std::string_view dottedPath, int64_t defaultValue) const;
    uint64_t getUInt(std::string_view dottedPath,
                     uint64_t defaultValue) const;
    double getDouble(std::string_view dottedPath, double defaultValue) const;
    bool getBool(std::string_view dottedPath, bool defaultValue) const;

    // True when every dotted segment exists as an object member (a JSON
    // null value counts as present).
    bool contains(std::string_view dottedPath) const;

    // Registers cb for future successful reloads that change the
    // document. Returns an id for unsubscribe(). No replay of the
    // current snapshot (see class docs).
    SubscriberId onChange(ChangeCallback callback);
    void unsubscribe(SubscriberId id);

    // Re-reads, re-parses and (when changed) installs + notifies.
    // Returns true iff a new snapshot was installed. Callbacks run on
    // the calling thread when invoked from here.
    bool reloadNow();

    void start();
    void stop();

  private:
    explicit DynamicConfig(std::string filePath);

    bool loadInitial(std::string &errorOut);
    bool reloadFromDisk();
    void notifySubscribers(const Snapshot &snap);
    void watcherLoop();
    void setLastError(std::string error);

    std::string filePath_;
    std::string dirPath_;
    std::string baseName_;

    std::atomic<std::shared_ptr<const Json::Value>> snapshot_;
    std::atomic<uint64_t> generation_{0};

    mutable std::mutex errorMutex_;
    std::string lastError_;

    mutable std::mutex subscribersMutex_;
    std::unordered_map<SubscriberId, ChangeCallback> subscribers_;
    SubscriberId nextSubscriberId_{0};

    std::recursive_mutex reloadMutex_;

    mutable std::mutex lifecycleMutex_;
    std::thread watcherThread_;
    std::atomic<bool> watcherRunning_{false};
    std::atomic<bool> stopRequested_{false};
};
}
