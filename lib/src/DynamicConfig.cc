#include <drogon/DynamicConfig.h>

#include "SimdJsonBridge.h"

#include <trantor/utils/Logger.h>

#include <json/json.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace drogon;

namespace
{

constexpr int kPollTimeoutMs = 100;
constexpr int kDebounceSliceMs = 10;
constexpr std::chrono::milliseconds kDebounceQuiet{50};
constexpr std::chrono::milliseconds kDebounceMax{1000};
constexpr std::chrono::milliseconds kSafetyPollInterval{1000};
constexpr auto kWatchMask = static_cast<uint32_t>(
    IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE |
    IN_MOVED_FROM | IN_DELETE_SELF | IN_MOVE_SELF);

std::string errnoText(int errorNumber)
{
    // std::strerror returns a pointer to a static/TLS buffer on glibc;
    // copy it into a std::string immediately.
    return std::strerror(errorNumber);
}

struct FdGuard
{
    explicit FdGuard(int fd) : fd_(fd)
    {
    }
    ~FdGuard()
    {
        if (fd_ >= 0)
        {
            ::close(fd_);
        }
    }
    FdGuard(const FdGuard &) = delete;
    FdGuard &operator=(const FdGuard &) = delete;

    int fd_;
};

// stat fingerprint used by the safety poll to detect changes that
// inotify may have missed (queue overflow, symlinked targets edited in
// a different directory, ...). Follows symlinks, like open().
struct FileSig
{
    ino_t ino = 0;
    off_t size = -1;
    int64_t mtimeSec = 0;
    int64_t mtimeNsec = 0;
    bool valid = false;
};

bool sigEqual(const FileSig &a, const FileSig &b)
{
    return a.valid == b.valid && a.ino == b.ino && a.size == b.size &&
           a.mtimeSec == b.mtimeSec && a.mtimeNsec == b.mtimeNsec;
}

bool captureFileSig(const std::string &path, FileSig &out)
{
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0)
    {
        out = FileSig{};
        return false;
    }
    out.ino = st.st_ino;
    out.size = st.st_size;
    out.mtimeSec = static_cast<int64_t>(st.st_mtim.tv_sec);
    out.mtimeNsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
    out.valid = true;
    return true;
}

bool readConfigFile(const std::string &path, std::string &out,
                    std::string &error)
{
    error.clear();
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
    {
        const int savedErrno = errno;
        error = "open failed: " + errnoText(savedErrno) + " (errno " +
                std::to_string(savedErrno) + ")";
        return false;
    }
    const FdGuard guard(fd);

    struct stat st {};
    if (::fstat(fd, &st) != 0)
    {
        const int savedErrno = errno;
        error = "fstat failed: " + errnoText(savedErrno) + " (errno " +
                std::to_string(savedErrno) + ")";
        return false;
    }
    if (!S_ISREG(st.st_mode))
    {
        error = "not a regular file";
        return false;
    }
    if (st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) >
            static_cast<uint64_t>(DynamicConfig::kMaxFileBytes))
    {
        error = "file exceeds size limit of " +
                std::to_string(DynamicConfig::kMaxFileBytes) + " bytes (" +
                std::to_string(static_cast<long long>(st.st_size)) +
                " bytes)";
        return false;
    }

    out.clear();
    if (st.st_size > 0)
    {
        out.reserve(static_cast<size_t>(st.st_size));
    }
    char buffer[16384];
    for (;;)
    {
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            const int savedErrno = errno;
            error = "read failed: " + errnoText(savedErrno) + " (errno " +
                    std::to_string(savedErrno) + ")";
            return false;
        }
        if (count == 0)
        {
            break;
        }
        if (out.size() + static_cast<size_t>(count) >
            DynamicConfig::kMaxFileBytes)
        {
            error = "file exceeds size limit of " +
                    std::to_string(DynamicConfig::kMaxFileBytes) +
                    " bytes (grew during read)";
            return false;
        }
        out.append(buffer, static_cast<size_t>(count));
    }
    return true;
}

// Parse policy identical to JsonConfigAdapter::getJson: simdjson fast
// path first, jsoncpp CharReader fallback second with
// collectComments=false. Fallback-only inputs (e.g. files containing
// // or /* */ comments, which simdjson rejects) therefore still load.
// The root must be a JSON object; anything else is a load failure.
bool parseConfigJson(const std::string &content, Json::Value &out,
                     std::string &error)
{
    error.clear();
    if (drogon::detail::tryParseJsonFast(content, out, &error))
    {
        if (out.isObject())
        {
            return true;
        }
        error = "root JSON value must be an object";
        return false;
    }
    static std::once_flag once;
    static Json::CharReaderBuilder builder;
    std::call_once(once, []() { builder["collectComments"] = false; });
    JSONCPP_STRING errs;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    if (!reader->parse(content.c_str(),
                       content.c_str() + content.size(),
                       &out,
                       &errs))
    {
        error = errs.empty() ? std::string("JSON parse failed") : errs;
        return false;
    }
    if (!out.isObject())
    {
        error = "root JSON value must be an object";
        return false;
    }
    error.clear();  // drop the stale simdjson error from the fast path
    return true;
}

const Json::Value *findDottedPath(const Json::Value &root,
                                  std::string_view path)
{
    if (path.empty())
    {
        return nullptr;
    }
    const Json::Value *current = &root;
    size_t begin = 0;
    for (;;)
    {
        const size_t dot = path.find('.', begin);
        const std::string_view segment =
            dot == std::string_view::npos
                ? path.substr(begin)
                : path.substr(begin, dot - begin);
        if (!current->isObject())
        {
            return nullptr;
        }
        const std::string key(segment);
        if (!current->isMember(key))
        {
            return nullptr;
        }
        current = &(*current)[key.c_str()];
        if (dot == std::string_view::npos)
        {
            return current;
        }
        begin = dot + 1;
    }
}

// Drains all pending inotify events (non-blocking fd) and reports
// whether any of them concerns baseName, a watched-directory
// self-event, or a queue overflow. Uses memcpy for event headers so
// the byte buffer needs no alignment assumptions.
bool drainInotifyEvents(int fd, const std::string &baseName)
{
    bool relevant = false;
    unsigned char buffer[8192];
    for (;;)
    {
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;  // EAGAIN: drained. Other errors: retry next poll.
        }
        if (count == 0)
        {
            break;
        }
        const size_t total = static_cast<size_t>(count);
        size_t offset = 0;
        while (offset + sizeof(struct inotify_event) <= total)
        {
            struct inotify_event event {};
            std::memcpy(&event, buffer + offset, sizeof(event));
            const size_t eventLen =
                sizeof(struct inotify_event) + event.len;
            if (offset + eventLen > total)
            {
                break;  // truncated tail; cannot happen with this buffer
            }
            if ((event.mask & IN_Q_OVERFLOW) != 0 ||
                (event.mask & IN_IGNORED) != 0)
            {
                relevant = true;
            }
            else if (event.len > 0)
            {
                std::string name;
                name.assign(
                    reinterpret_cast<const char *>(buffer + offset +
                                                   sizeof(struct inotify_event)),
                    event.len);
                while (!name.empty() && name.back() == '\0')
                {
                    name.pop_back();
                }
                if (name == baseName && (event.mask & kWatchMask) != 0)
                {
                    relevant = true;
                }
            }
            else if ((event.mask & (IN_DELETE_SELF | IN_MOVE_SELF)) != 0)
            {
                relevant = true;  // the watched directory itself changed
            }
            offset += eventLen;
        }
    }
    return relevant;
}

}  // namespace

DynamicConfig::DynamicConfig(std::string filePath)
    : filePath_(std::move(filePath))
{
    const std::filesystem::path path(filePath_);
    baseName_ = path.filename().string();
    if (baseName_.empty())
    {
        throw std::runtime_error(
            "DynamicConfig: path has no file name: '" + filePath_ + "'");
    }
    const std::filesystem::path parent = path.parent_path();
    dirPath_ = parent.empty() ? std::string(".") : parent.string();
}

DynamicConfig::~DynamicConfig()
{
    stop();
}

std::shared_ptr<DynamicConfig> DynamicConfig::create(
    const std::string &filePath)
{
    auto config =
        std::shared_ptr<DynamicConfig>(new DynamicConfig(filePath));
    std::string error;
    bool loaded = false;
    try
    {
        loaded = config->loadInitial(error);
    }
    catch (const std::exception &ex)
    {
        throw std::runtime_error("DynamicConfig: failed to load '" +
                                 filePath + "': " + ex.what());
    }
    if (!loaded)
    {
        throw std::runtime_error("DynamicConfig: failed to load '" +
                                 filePath + "': " + error);
    }
    config->start();
    return config;
}

bool DynamicConfig::loadInitial(std::string &errorOut)
{
    std::string content;
    Json::Value root;
    if (!readConfigFile(filePath_, content, errorOut))
    {
        setLastError(errorOut);
        return false;
    }
    if (!parseConfigJson(content, root, errorOut))
    {
        setLastError(errorOut);
        return false;
    }
    snapshot_.store(std::make_shared<const Json::Value>(std::move(root)));
    setLastError("");
    return true;
}

bool DynamicConfig::reloadFromDisk()
{
    Snapshot changed;
    std::string failure;
    {
        std::lock_guard<std::recursive_mutex> lock(reloadMutex_);
        std::string content;
        std::string error;
        Json::Value root;
        if (!readConfigFile(filePath_, content, error) ||
            !parseConfigJson(content, root, error))
        {
            failure = "DynamicConfig: reload of '" + filePath_ +
                      "' failed: " + error +
                      " (keeping previous snapshot)";
        }
        else
        {
            setLastError("");
            Snapshot current = snapshot_.load();
            if (!current || *current != root)
            {
                changed =
                    std::make_shared<const Json::Value>(std::move(root));
                snapshot_.store(changed);
                generation_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (!failure.empty())
    {
        setLastError(failure);
        LOG_ERROR << failure;
        return false;
    }
    if (!changed)
    {
        return false;  // unchanged content: success, nothing to install
    }
    notifySubscribers(changed);
    return true;
}

bool DynamicConfig::reloadNow()
{
    return reloadFromDisk();
}

std::string DynamicConfig::lastError() const
{
    std::lock_guard<std::mutex> lock(errorMutex_);
    return lastError_;
}

void DynamicConfig::setLastError(std::string error)
{
    std::lock_guard<std::mutex> lock(errorMutex_);
    lastError_ = std::move(error);
}

DynamicConfig::SubscriberId DynamicConfig::onChange(ChangeCallback callback)
{
    std::lock_guard<std::mutex> lock(subscribersMutex_);
    const SubscriberId id = ++nextSubscriberId_;
    subscribers_.emplace(id, std::move(callback));
    return id;
}

void DynamicConfig::unsubscribe(SubscriberId id)
{
    std::lock_guard<std::mutex> lock(subscribersMutex_);
    subscribers_.erase(id);
}

void DynamicConfig::notifySubscribers(const Snapshot &snap)
{
    std::vector<ChangeCallback> callbacks;
    {
        std::lock_guard<std::mutex> lock(subscribersMutex_);
        callbacks.reserve(subscribers_.size());
        for (const auto &entry : subscribers_)
        {
            callbacks.push_back(entry.second);
        }
    }
    for (const auto &callback : callbacks)
    {
        try
        {
            callback(snap);
        }
        catch (const std::exception &ex)
        {
            LOG_ERROR << "DynamicConfig subscriber threw: " << ex.what();
        }
        catch (...)
        {
            LOG_ERROR << "DynamicConfig subscriber threw unknown exception";
        }
    }
}

std::string DynamicConfig::getString(std::string_view dottedPath,
                                     std::string defaultValue) const
{
    const Snapshot snap = snapshot();
    if (!snap)
    {
        return defaultValue;
    }
    const Json::Value *value = findDottedPath(*snap, dottedPath);
    if (value != nullptr && value->isString())
    {
        return value->asString();
    }
    return defaultValue;
}

int64_t DynamicConfig::getInt(std::string_view dottedPath,
                              int64_t defaultValue) const
{
    const Snapshot snap = snapshot();
    if (!snap)
    {
        return defaultValue;
    }
    const Json::Value *value = findDottedPath(*snap, dottedPath);
    if (value == nullptr)
    {
        return defaultValue;
    }
    if (value->isInt())
    {
        return value->asInt64();
    }
    if (value->isUInt())
    {
        const uint64_t unsignedValue = value->asUInt64();
        if (unsignedValue <=
            static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()))
        {
            return static_cast<int64_t>(unsignedValue);
        }
        return defaultValue;
    }
    if (value->isDouble())
    {
        const double doubleValue = value->asDouble();
        // 2^63 exactly: the smallest double above INT64_MAX.
        if (std::isfinite(doubleValue) &&
            doubleValue >= -9223372036854775808.0 &&
            doubleValue < 9223372036854775808.0)
        {
            return static_cast<int64_t>(doubleValue);
        }
        return defaultValue;
    }
    return defaultValue;
}

uint64_t DynamicConfig::getUInt(std::string_view dottedPath,
                                uint64_t defaultValue) const
{
    const Snapshot snap = snapshot();
    if (!snap)
    {
        return defaultValue;
    }
    const Json::Value *value = findDottedPath(*snap, dottedPath);
    if (value == nullptr)
    {
        return defaultValue;
    }
    if (value->isUInt())
    {
        return value->asUInt64();
    }
    if (value->isInt())
    {
        const int64_t signedValue = value->asInt64();
        if (signedValue >= 0)
        {
            return static_cast<uint64_t>(signedValue);
        }
        return defaultValue;
    }
    if (value->isDouble())
    {
        const double doubleValue = value->asDouble();
        // 2^64 exactly: the smallest double above UINT64_MAX.
        if (std::isfinite(doubleValue) && doubleValue >= 0.0 &&
            doubleValue < 18446744073709551616.0)
        {
            return static_cast<uint64_t>(doubleValue);
        }
        return defaultValue;
    }
    return defaultValue;
}

double DynamicConfig::getDouble(std::string_view dottedPath,
                                double defaultValue) const
{
    const Snapshot snap = snapshot();
    if (!snap)
    {
        return defaultValue;
    }
    const Json::Value *value = findDottedPath(*snap, dottedPath);
    if (value == nullptr || !value->isNumeric())
    {
        return defaultValue;
    }
    return value->asDouble();
}

bool DynamicConfig::getBool(std::string_view dottedPath,
                            bool defaultValue) const
{
    const Snapshot snap = snapshot();
    if (!snap)
    {
        return defaultValue;
    }
    const Json::Value *value = findDottedPath(*snap, dottedPath);
    if (value != nullptr && value->isBool())
    {
        return value->asBool();
    }
    return defaultValue;
}

bool DynamicConfig::contains(std::string_view dottedPath) const
{
    const Snapshot snap = snapshot();
    if (!snap)
    {
        return false;
    }
    return findDottedPath(*snap, dottedPath) != nullptr;
}

void DynamicConfig::start()
{
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (watcherRunning_.load())
    {
        return;
    }
    stopRequested_.store(false);
    try
    {
        watcherThread_ = std::thread([this]() { watcherLoop(); });
    }
    catch (const std::exception &ex)
    {
        stopRequested_.store(true);
        watcherRunning_.store(false);
        LOG_ERROR << "DynamicConfig: failed to start watcher for '"
                  << filePath_ << "': " << ex.what();
        return;
    }
    watcherRunning_.store(true);
}

void DynamicConfig::stop()
{
    std::thread threadToJoin;
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        if (!watcherThread_.joinable())
        {
            watcherRunning_.store(false);
            return;
        }
        if (watcherThread_.get_id() == std::this_thread::get_id())
        {
            LOG_ERROR << "DynamicConfig::stop() called from the watcher "
                         "thread; ignored. Call stop() from the owner "
                         "thread instead.";
            return;
        }
        stopRequested_.store(true);
        threadToJoin = std::move(watcherThread_);
        watcherRunning_.store(false);
    }
    threadToJoin.join();
}

void DynamicConfig::watcherLoop()
{
    // The inotify fd is owned by this thread for its whole lifetime;
    // stop() only flips stopRequested_ and joins, so no cross-thread fd
    // handling is needed. Poll slices of 100 ms bound stop() latency.
    int inotifyFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int watchDesc = -1;
    if (inotifyFd >= 0)
    {
        // Watch the containing directory, not the file: an atomic
        // replace (write temp + rename) swaps the file's inode, which a
        // file watch would silently lose, while the directory watch sees
        // IN_MOVED_TO for the new file and every reload re-opens by path.
        watchDesc = ::inotify_add_watch(inotifyFd, dirPath_.c_str(), kWatchMask);
        if (watchDesc < 0)
        {
            const int savedErrno = errno;
            LOG_WARN << "DynamicConfig: inotify_add_watch('" << dirPath_
                     << "') failed: " << errnoText(savedErrno) << " (errno "
                     << savedErrno << "); falling back to stat polling";
            ::close(inotifyFd);
            inotifyFd = -1;
        }
    }
    else
    {
        const int savedErrno = errno;
        LOG_WARN << "DynamicConfig: inotify_init1 failed: "
                 << errnoText(savedErrno) << " (errno " << savedErrno
                 << "); falling back to stat polling";
    }

    // Capture the fingerprint after arming the watch: events queued
    // from now on are still processed (and reload re-reads by path),
    // while the safety poll compares against this baseline.
    FileSig lastSig{};
    (void)captureFileSig(filePath_, lastSig);
    auto lastSafetyCheck = std::chrono::steady_clock::now();

    while (!stopRequested_.load())
    {
        try
        {
            bool eventPending = false;
            if (inotifyFd >= 0)
            {
                struct pollfd pfd {};
                pfd.fd = inotifyFd;
                pfd.events = POLLIN;
                const int ready = ::poll(&pfd, 1, kPollTimeoutMs);
                if (ready > 0 && (pfd.revents & POLLIN) != 0)
                {
                    eventPending = drainInotifyEvents(inotifyFd, baseName_);
                }
                else if (ready > 0 &&
                         (pfd.revents & (POLLERR | POLLNVAL)) != 0)
                {
                    LOG_WARN << "DynamicConfig: inotify poll failed; "
                                "falling back to stat polling";
                    if (watchDesc >= 0)
                    {
                        (void)::inotify_rm_watch(inotifyFd, watchDesc);
                        watchDesc = -1;
                    }
                    ::close(inotifyFd);
                    inotifyFd = -1;
                }
            }
            else
            {
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(kPollTimeoutMs));
            }

            if (eventPending && !stopRequested_.load())
            {
                // Debounce: wait for a 50 ms quiet period, draining
                // further events, capped at 1 s so a continuously
                // written file cannot starve the reload forever.
                const auto firstSeen = std::chrono::steady_clock::now();
                auto deadline = firstSeen + kDebounceQuiet;
                while (!stopRequested_.load() &&
                       std::chrono::steady_clock::now() < deadline)
                {
                    bool extended = false;
                    if (inotifyFd >= 0)
                    {
                        struct pollfd pfd {};
                        pfd.fd = inotifyFd;
                        pfd.events = POLLIN;
                        const int ready =
                            ::poll(&pfd, 1, kDebounceSliceMs);
                        if (ready > 0 && (pfd.revents & POLLIN) != 0 &&
                            drainInotifyEvents(inotifyFd, baseName_))
                        {
                            extended = true;
                        }
                    }
                    else
                    {
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(kDebounceSliceMs));
                    }
                    if (extended)
                    {
                        const auto candidate =
                            std::chrono::steady_clock::now() +
                            kDebounceQuiet;
                        const auto cap = firstSeen + kDebounceMax;
                        deadline = candidate < cap ? candidate : cap;
                    }
                }
                if (!stopRequested_.load())
                {
                    (void)reloadFromDisk();
                    FileSig afterReload{};
                    (void)captureFileSig(filePath_, afterReload);
                    lastSig = afterReload;
                    lastSafetyCheck = std::chrono::steady_clock::now();
                }
            }

            const auto now = std::chrono::steady_clock::now();
            if (now - lastSafetyCheck >= kSafetyPollInterval)
            {
                lastSafetyCheck = now;
                FileSig current{};
                if (captureFileSig(filePath_, current))
                {
                    if (!lastSig.valid || !sigEqual(current, lastSig))
                    {
                        (void)reloadFromDisk();
                        FileSig afterReload{};
                        (void)captureFileSig(filePath_, afterReload);
                        lastSig = afterReload;
                    }
                    else
                    {
                        lastSig = current;
                    }
                }
                // stat failed (file missing): keep the stale signature
                // so reappearance is detected; do not reload here, which
                // would only log-spam once per second.
            }
        }
        catch (const std::exception &ex)
        {
            LOG_ERROR << "DynamicConfig watcher iteration failed for '"
                      << filePath_ << "': " << ex.what();
            std::this_thread::sleep_for(
                std::chrono::milliseconds(kPollTimeoutMs));
        }
        catch (...)
        {
            LOG_ERROR << "DynamicConfig watcher iteration failed for '"
                      << filePath_ << "' with unknown exception";
            std::this_thread::sleep_for(
                std::chrono::milliseconds(kPollTimeoutMs));
        }
    }

    if (inotifyFd >= 0)
    {
        if (watchDesc >= 0)
        {
            (void)::inotify_rm_watch(inotifyFd, watchDesc);
        }
        ::close(inotifyFd);
    }
}
