#include "StaticFileRouter.h"
#include "HttpAppFrameworkImpl.h"
#include "HttpRequestImpl.h"
#include "HttpResponseImpl.h"
#include "RangeParser.h"
#include <fstream>
#include <iostream>
#include <algorithm>
#include <memory>
#include <ctime>
#include <fcntl.h>
#ifndef _WIN32
#include <sys/file.h>
#elif !defined(__MINGW32__)
#define stat _wstati64
#define S_ISREG(m) (((m) & 0170000) == (0100000))
#define S_ISDIR(m) (((m) & 0170000) == (0040000))
#endif
#include <sys/stat.h>
#include <filesystem>
#include <iterator>
#include <deque>
#include <optional>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#include <sys/syscall.h>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits.h>
#endif

using namespace drogon;
static std::filesystem::path normalizedRoot(const std::string &dir)
{
    std::error_code err;
    auto root = std::filesystem::absolute(utils::toNativePath(dir), err)
                    .lexically_normal();
    if (err)
    {
        return {};
    }
    if (!root.has_filename())
    {
        root = root.parent_path();
    }
    return root;
}
static bool hasPathPrefix(const std::filesystem::path &root,
                          const std::filesystem::path &path)
{
    auto element = path.begin();
    for (const auto &rootElement : root)
    {
        if (element == path.end() || *element != rootElement)
        {
            return false;
        }
        ++element;
    }
    return true;
}

static bool isUnderRoot(const std::filesystem::path &root,
                        const std::string &target)
{
    if (root.empty())
    {
        return false;
    }
    std::error_code err;
    const auto nativePath = std::filesystem::path(utils::toNativePath(target));
    // Common case: target was built from an absolute root, so lexical
    // normalization alone proves containment. filesystem::absolute() would
    // add a getcwd() syscall (and allocations) per request for the same
    // answer; only relative targets still need it.
    const auto normalized = nativePath.is_absolute()
                                ? nativePath.lexically_normal()
                                : std::filesystem::absolute(nativePath, err)
                                      .lexically_normal();
    if (err)
    {
        return false;
    }
    return hasPathPrefix(root, normalized);
}
static bool isUnderCanonicalRoot(const std::filesystem::path &root,
                                 const std::filesystem::path &candidate)
{
    if (root.empty())
    {
        return false;
    }
    std::error_code err;
    auto canonicalRoot = std::filesystem::canonical(root, err);
    if (err)
    {
        return false;
    }
    auto canonicalCandidate = std::filesystem::canonical(candidate, err);
    if (err)
    {
        return false;
    }
    return hasPathPrefix(canonicalRoot, canonicalCandidate);
}
static bool existingPathEscapesRoot(const std::filesystem::path &root,
                                    const std::string &candidate)
{
    std::filesystem::path fsPath(utils::toNativePath(candidate));
    std::error_code err;
    if (!std::filesystem::exists(fsPath, err))
    {
        return false;
    }
    return !isUnderCanonicalRoot(root, fsPath);
}
#ifdef _WIN32
static bool existingPathEscapesCanonicalRoot(
    const std::filesystem::path &canonicalRoot,
    const std::string &candidate)
{
    std::filesystem::path fsPath(utils::toNativePath(candidate));
    std::error_code err;
    if (!std::filesystem::exists(fsPath, err))
    {
        return false;
    }
    const auto canonicalCandidate = std::filesystem::canonical(fsPath, err);
    if (err)
    {
        return true;
    }
    return !hasPathPrefix(canonicalRoot, canonicalCandidate);
}
#endif

static bool isInSubdirectory(const std::string &relativePath)
{
    auto normalized = std::filesystem::path(utils::toNativePath(relativePath))
                          .lexically_normal()
                          .relative_path();
    return std::distance(normalized.begin(), normalized.end()) > 1;
}
static std::filesystem::path canonicalOrSelf(const std::filesystem::path &p)
{
    std::error_code err;
    auto canonical = std::filesystem::canonical(p, err);
    return err ? p : canonical;
}
static std::shared_ptr<int> openRootDirFd(const std::filesystem::path &p)
{
#ifndef _WIN32
    if (p.empty())
    {
        return nullptr;
    }
    int fd = ::open(p.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
    {
        return nullptr;
    }
    return std::shared_ptr<int>(new int(fd), [](int *raw) {
        if (raw)
        {
            ::close(*raw);
            delete raw;
        }
    });
#else
    (void)p;
    return nullptr;
#endif
}

static void formatModifiedTimeStr(FileStat &myStat)
{
    if (myStat.timeStrFormatted_)
        return;
    myStat.timeStrFormatted_ = true;
    std::string &timeStr = myStat.modifiedTimeStr_;
    timeStr.resize(64);
    const size_t len = strftime((char *)timeStr.data(),
                                timeStr.size(),
                                "%a, %d %b %Y %H:%M:%S GMT",
                                &myStat.modifiedTime_);
    timeStr.resize(len);
}
template <typename StatT>
static void fillFileStat(const StatT &fileStat, FileStat &myStat)
{
    LOG_TRACE << "last modify time:" << fileStat.st_mtime;
#ifdef _WIN32
    gmtime_s(&myStat.modifiedTime_, &fileStat.st_mtime);
#else
    gmtime_r(&fileStat.st_mtime, &myStat.modifiedTime_);
#endif
    myStat.modifiedTimeStr_.clear();
    myStat.timeStrFormatted_ = false;

    myStat.fileSize_ = fileStat.st_size;
    myStat.mtimeSec_ = static_cast<std::int64_t>(fileStat.st_mtime);
#ifndef _WIN32
    myStat.mtimeNsec_ = fileStat.st_mtim.tv_nsec;
#endif
    myStat.ino_ = static_cast<std::uint64_t>(fileStat.st_ino);
    myStat.dev_ = static_cast<std::uint64_t>(fileStat.st_dev);
}

static bool getFileStat(const std::string &filePath, FileStat &myStat)
{
#if defined(_WIN32) && !defined(__MINGW32__)
    struct _stati64 fileStat;
#else
    struct stat fileStat;
#endif
    if (stat(utils::toNativePath(filePath).c_str(), &fileStat) == 0 &&
        S_ISREG(fileStat.st_mode))
    {
        fillFileStat(fileStat, myStat);
        return true;
    }

    return false;
}

static bool statPathForRoute(const std::string &filePath,
                             FileStat &out,
                             bool &isDirectory)
{
    isDirectory = false;
#ifndef _WIN32
    struct stat st {};
    if (::stat(utils::toNativePath(filePath).c_str(), &st) != 0)
        return false;
    if (S_ISDIR(st.st_mode))
    {
        fillFileStat(st, out);
        isDirectory = true;
        return true;
    }
    if (!S_ISREG(st.st_mode))
        return false;
    fillFileStat(st, out);
    return true;
#else
    std::error_code err;
    const auto fsPath =
        std::filesystem::path(utils::toNativePath(filePath));
    const auto status = std::filesystem::status(fsPath, err);
    if (err || status.type() == std::filesystem::file_type::not_found)
        return false;
    if (std::filesystem::is_directory(status))
    {
        isDirectory = true;
        return true;
    }
    return getFileStat(filePath, out);
#endif
}

void StaticFileRouter::ensureLocationResolved(Location &location)
{
    if (!location.realLocation_.empty())
        return;
    if (!location.alias_.empty())
    {
        if (location.alias_[0] == '/')
        {
            location.realLocation_ = location.alias_;
        }
        else
        {
            location.realLocation_ =
                HttpAppFrameworkImpl::instance().getDocumentRoot() +
                location.alias_;
        }
    }
    else
    {
        location.realLocation_ =
            HttpAppFrameworkImpl::instance().getDocumentRoot() +
            location.uriPrefix_;
    }
    if (location.realLocation_[location.realLocation_.length() - 1] != '/')
    {
        location.realLocation_.append(1, '/');
    }
    location.rootPath_ = normalizedRoot(location.realLocation_);
    location.canonicalRootPath_ = canonicalOrSelf(location.rootPath_);
    location.rootFd_ = openRootDirFd(location.canonicalRootPath_);
    if (!location.isCaseSensitive_)
    {
        std::transform(location.uriPrefix_.begin(),
                       location.uriPrefix_.end(),
                       location.uriPrefix_.begin(),
                       [](unsigned char c) { return tolower(c); });
    }
}

void StaticFileRouter::init(const std::vector<ultrantor::EventLoop *> &ioLoops)
{
    documentRootPath_ =
        normalizedRoot(HttpAppFrameworkImpl::instance().getDocumentRoot());
    documentRootCanonicalPath_ = canonicalOrSelf(documentRootPath_);
    documentRootFd_ = openRootDirFd(documentRootCanonicalPath_);
    staticFilesCacheMap_ = std::make_unique<
        IOThreadStorage<std::unique_ptr<CacheMap<std::string, char>>>>();
    staticFilesCacheMap_->init(
        [&ioLoops](std::unique_ptr<CacheMap<std::string, char>> &mapPtr,
                   size_t i) {
            assert(i == ioLoops[i]->index());
            mapPtr = std::make_unique<CacheMap<std::string, char>>(ioLoops[i],
                                                                   1.0f,
                                                                   4,
                                                                   50);
        });
    staticFilesCache_ = std::make_unique<IOThreadStorage<
        std::unordered_map<std::string, CachedStaticResponse>>>();
    for (auto &location : locations_)
        ensureLocationResolved(location);
    ioLocationsPtr_ =
        std::make_shared<IOThreadStorage<std::vector<Location>>>();
    for (auto *loop : ioLoops)
    {
        loop->queueInLoop(
            [ioLocationsPtr = ioLocationsPtr_, locations = locations_] {
                **ioLocationsPtr = locations;
            });
    }
}

void StaticFileRouter::reset()
{
    staticFilesCacheMap_.reset();
    staticFilesCache_.reset();
    ioLocationsPtr_.reset();
    locations_.clear();
    documentRootPath_.clear();
    documentRootCanonicalPath_.clear();
    documentRootFd_.reset();
}

void StaticFileRouter::route(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    const std::string &path = req->path();
    if (path.find('\0') != std::string::npos)
    {
        callback(app().getCustomErrorHandler()(k403Forbidden, req));
        return;
    }

    std::string lPath;
    bool lPathReady = false;
    const auto ensureLPath = [&]() -> const std::string & {
        if (!lPathReady)
        {
            lPath = path;
            std::transform(lPath.begin(),
                           lPath.end(),
                           lPath.begin(),
                           [](unsigned char c) { return tolower(c); });
            lPathReady = true;
        }
        return lPath;
    };
#ifdef _WIN32
    const auto escapesStoredRoot =
        [](const std::filesystem::path &canonicalRoot,
           const std::filesystem::path &lexicalRoot,
           const std::string &candidate) {
            return canonicalRoot.empty()
                       ? existingPathEscapesRoot(lexicalRoot, candidate)
                       : existingPathEscapesCanonicalRoot(canonicalRoot,
                                                          candidate);
        };
#endif

    for (auto &location : **ioLocationsPtr_)
    {
        auto &URI = location.uriPrefix_;
        ensureLocationResolved(location);
        auto &tmpPath = location.isCaseSensitive_ ? path : ensureLPath();
        if (tmpPath.length() >= URI.length() &&
            std::equal(tmpPath.begin(),
                       tmpPath.begin() + URI.length(),
                       URI.begin()))
        {
            std::string_view restOfThePath{path.data() + URI.length(),
                                           path.length() - URI.length()};
            std::string filePath = location.realLocation_;
            filePath.append(restOfThePath.data(), restOfThePath.length());
            if (!isUnderRoot(location.rootPath_, filePath))
            {
                callback(app().getCustomErrorHandler()(k403Forbidden, req));
                return;
            }
            if (!location.isRecursive_ &&
                isInSubdirectory(std::string{restOfThePath.data(),
                                             restOfThePath.length()}))
            {
                callback(app().getCustomErrorHandler()(k403Forbidden, req));
                return;
            }
            FileStat routeStat;
            bool routeIsDirectory = false;
            if (!statPathForRoute(filePath, routeStat, routeIsDirectory))
            {
                defaultHandler_(req, std::move(callback));
                return;
            }
            std::optional<FileStat> preStat;
            if (routeIsDirectory)
            {
                if (implicitPageEnable_)
                {
                    filePath = filePath + "/" + implicitPage_;
                }
                else
                {
                    callback(app().getCustomErrorHandler()(k403Forbidden, req));
                    return;
                }
            }
            else
            {
                preStat = routeStat;
                if (!location.allowAll_)
                {
                    auto pos = restOfThePath.rfind('.');
                    if (pos == std::string_view::npos)
                    {
                        callback(
                            app().getCustomErrorHandler()(k403Forbidden, req));
                        return;
                    }
                    std::string extension{restOfThePath.data() + pos + 1,
                                          restOfThePath.length() - pos - 1};
                    std::transform(extension.begin(),
                                   extension.end(),
                                   extension.begin(),
                                   [](unsigned char c) { return tolower(c); });
                    if (fileTypeSet_.find(extension) == fileTypeSet_.end())
                    {
                        callback(
                            app().getCustomErrorHandler()(k403Forbidden, req));
                        return;
                    }
                }
            }
#ifdef _WIN32
            if (escapesStoredRoot(location.canonicalRootPath_,
                                  location.rootPath_,
                                  filePath))
            {
                callback(app().getCustomErrorHandler()(k403Forbidden, req));
                return;
            }
#endif

            if (location.middlewares_.empty())
            {
                sendStaticFileResponse(location.rootPath_,
                                       filePath,
                                       req,
                                       std::move(callback),
                                       std::string_view{
                                           location.defaultContentType_},
                                       std::move(preStat));
            }
            else
            {
                middlewares_function::passMiddlewares(
                    location.middlewares_,
                    req,
                    std::move(callback),
                    [this,
                     req,
                     rootPath = location.rootPath_,
                     filePath = std::move(filePath),
                     contentType =
                         std::string_view{location.defaultContentType_},
                      preStat = std::move(preStat)](
                        std::function<void(const HttpResponsePtr &)>
                            &&middlewarePostCb) mutable {
                        sendStaticFileResponse(rootPath,
                                               filePath,
                                               req,
                                               std::move(middlewarePostCb),
                                               contentType,
                                               std::move(preStat));
                    });
            }
            return;
        }
    }
    std::string directoryPath =
        HttpAppFrameworkImpl::instance().getDocumentRoot() + path;
    if (!isUnderRoot(documentRootPath_, directoryPath))
    {
        callback(app().getCustomErrorHandler()(k403Forbidden, req));
        return;
    }
    FileStat preferredStat;
    bool preferredIsDirectory = false;
    const bool preferredStatOk =
        statPathForRoute(directoryPath, preferredStat, preferredIsDirectory);
    if (preferredStatOk && preferredIsDirectory)
    {
        if (implicitPageEnable_)
        {
            std::string filePath = directoryPath + "/" + implicitPage_;
#ifdef _WIN32
            if (escapesStoredRoot(documentRootCanonicalPath_,
                                  documentRootPath_,
                                  filePath))
            {
                callback(app().getCustomErrorHandler()(k403Forbidden, req));
                return;
            }
#endif
            sendStaticFileResponse(documentRootPath_,
                                   filePath,
                                   req,
                                   std::move(callback),
                                   "");
            return;
        }
        else
        {
            callback(app().getCustomErrorHandler()(k403Forbidden, req));
            return;
        }
    }
    else if (preferredStatOk)
    {
        auto pos = path.rfind('.');
        if (pos == std::string::npos)
        {
            callback(app().getCustomErrorHandler()(k403Forbidden, req));
            return;
        }
        std::string filetype = ensureLPath().substr(pos + 1);
        if (fileTypeSet_.find(filetype) != fileTypeSet_.end())
        {
            std::string filePath = directoryPath;
#ifdef _WIN32
            if (escapesStoredRoot(documentRootCanonicalPath_,
                                  documentRootPath_,
                                  filePath))
            {
                callback(app().getCustomErrorHandler()(k403Forbidden, req));
                return;
            }
#endif
            sendStaticFileResponse(documentRootPath_,
                                   filePath,
                                   req,
                                   std::move(callback),
                                   "",
                                   std::move(preferredStat));
            return;
        }
    }
    defaultHandler_(req, std::move(callback));
}
struct RootInfo
{
    int fd{-1};
    std::string canonicalRoot;
    std::filesystem::path lexicalRoot;
    std::shared_ptr<int> keepAlive;
};

enum class WalkStatus
{
    kOk,
    kNotFound,
    kEscape,
    kError
};

struct PinnedOpen
{
    WalkStatus status{WalkStatus::kError};
    int fd{-1};
    FileStat stat;
};

[[maybe_unused]] static std::deque<std::string> splitComponents(const std::string &rel)
{
    std::deque<std::string> comps;
    size_t start = 0;
    while (start <= rel.size())
    {
        auto slash = rel.find('/', start);
        auto comp = rel.substr(start, slash == std::string::npos
                                          ? std::string::npos
                                          : slash - start);
        if (!comp.empty())
        {
            comps.push_back(std::move(comp));
        }
        if (slash == std::string::npos)
        {
            break;
        }
        start = slash + 1;
    }
    return comps;
}

static std::optional<std::vector<std::string>> relativeComponents(
    const std::filesystem::path &root,
    const std::filesystem::path &candidate)
{
    std::vector<std::string> comps;
    auto it = candidate.begin();
    for (const auto &rootElem : root)
    {
        if (it == candidate.end() || *it != rootElem)
        {
            return std::nullopt;
        }
        ++it;
    }
    for (; it != candidate.end(); ++it)
    {
        comps.push_back(it->string());
    }
    return comps;
}

[[maybe_unused]] static std::optional<std::vector<std::string>> pathComponentsUnderRoot(
    const RootInfo &root, const std::string &absPath)
{
    auto candidate = std::filesystem::path(utils::toNativePath(absPath));
    if (auto rel = relativeComponents(root.lexicalRoot, candidate))
    {
        return rel;
    }
    std::error_code err;
    auto canon = std::filesystem::canonical(candidate, err);
    if (err)
    {
        return std::nullopt;
    }
    return relativeComponents(std::filesystem::path(root.canonicalRoot),
                              canon);
}

#ifndef _WIN32
struct SfrOpenHow
{
    unsigned long long flags;
    unsigned long long mode;
    unsigned long long resolve;
};
static std::atomic<int> sfrOpenAt2State{-1};

static WalkStatus tryOpenAt2(int rootFd,
                             const std::string &rel,
                             int &outFd,
                             bool &unavailable)
{
    unavailable = false;
    outFd = -1;
    if (sfrOpenAt2State.load(std::memory_order_relaxed) == 0)
    {
        unavailable = true;
        return WalkStatus::kError;
    }
#ifdef __NR_openat2
    SfrOpenHow how{};
    how.flags = O_RDONLY | O_CLOEXEC;
    how.mode = 0;
    how.resolve = 0x08 | 0x02;
    long r = ::syscall(__NR_openat2, rootFd, rel.c_str(), &how, sizeof(how));
    if (r >= 0)
    {
        sfrOpenAt2State.store(1, std::memory_order_relaxed);
        outFd = static_cast<int>(r);
        return WalkStatus::kOk;
    }
    int e = errno;
    if (e == ENOSYS || e == EINVAL)
    {
        sfrOpenAt2State.store(0, std::memory_order_relaxed);
        unavailable = true;
        return WalkStatus::kError;
    }
    sfrOpenAt2State.store(1, std::memory_order_relaxed);
    switch (e)
    {
        case EXDEV:
            return WalkStatus::kEscape;
        case ENOENT:
        case ENOTDIR:
        case ELOOP:
            return WalkStatus::kNotFound;
        default:
            return WalkStatus::kError;
    }
#else
    unavailable = true;
    return WalkStatus::kError;
#endif
}
static WalkStatus openViaWalk(int rootFd,
                              const std::string &canonicalRoot,
                              std::deque<std::string> pending,
                              int &outFd)
{
    outFd = -1;
    int expansions = 0;
    while (true)
    {
        if (pending.empty())
        {
            outFd = ::dup(rootFd);
            return outFd >= 0 ? WalkStatus::kOk : WalkStatus::kError;
        }
        std::vector<int> stack;
        int rootDup = ::dup(rootFd);
        if (rootDup < 0)
        {
            return WalkStatus::kError;
        }
        stack.push_back(rootDup);
        WalkStatus result = WalkStatus::kError;
        bool restart = false;
        while (!pending.empty())
        {
            std::string comp = std::move(pending.front());
            pending.pop_front();
            if (comp.empty() || comp == ".")
            {
                continue;
            }
            if (comp == "..")
            {
                if (stack.size() <= 1)
                {
                    result = WalkStatus::kEscape;
                    break;
                }
                ::close(stack.back());
                stack.pop_back();
                continue;
            }
            int fd = ::openat(stack.back(),
                              comp.c_str(),
                              O_RDONLY | O_NONBLOCK | O_NOFOLLOW |
                                  O_CLOEXEC);
            if (fd < 0)
            {
                if (errno == ELOOP)
                {
                    char targetBuf[PATH_MAX];
                    auto n = ::readlinkat(stack.back(),
                                          comp.c_str(),
                                          targetBuf,
                                          sizeof(targetBuf) - 1);
                    if (n < 0 ||
                        static_cast<size_t>(n) >= sizeof(targetBuf) - 1)
                    {
                        result = WalkStatus::kNotFound;
                        break;
                    }
                    targetBuf[n] = '\0';
                    std::string target(targetBuf, static_cast<size_t>(n));
                    if (!target.empty() && target.front() == '/')
                    {
                        std::error_code err;
                        auto canon =
                            std::filesystem::canonical(target, err);
                        if (err)
                        {
                            result = WalkStatus::kNotFound;
                            break;
                        }
                        auto rootPath =
                            std::filesystem::path(canonicalRoot);
                        if (!hasPathPrefix(rootPath, canon))
                        {
                            result = WalkStatus::kEscape;
                            break;
                        }
                        auto rel = relativeComponents(rootPath, canon);
                        if (!rel)
                        {
                            result = WalkStatus::kEscape;
                            break;
                        }
                        std::deque<std::string> np(rel->begin(), rel->end());
                        np.insert(np.end(), pending.begin(), pending.end());
                        pending = std::move(np);
                        restart = true;
                        break;
                    }
                    auto tcomps = splitComponents(target);
                    pending.insert(pending.begin(),
                                   tcomps.begin(),
                                   tcomps.end());
                    if (++expansions > 40)
                    {
                        result = WalkStatus::kNotFound;
                        break;
                    }
                    continue;
                }
                result = (errno == ENOENT || errno == ENOTDIR)
                             ? WalkStatus::kNotFound
                             : WalkStatus::kError;
                break;
            }
            struct stat st {};
            if (::fstat(fd, &st) != 0)
            {
                ::close(fd);
                result = WalkStatus::kError;
                break;
            }
            if (S_ISDIR(st.st_mode))
            {
                if (pending.empty())
                {
                    outFd = fd;
                    result = WalkStatus::kOk;
                    break;
                }
                stack.push_back(fd);
                continue;
            }
            if (!pending.empty())
            {
                ::close(fd);
                result = WalkStatus::kNotFound;
                break;
            }
            outFd = fd;
            result = WalkStatus::kOk;
            break;
        }
        for (int dirFd : stack)
        {
            ::close(dirFd);
        }
        if (!restart)
        {
            return result;
        }
        if (++expansions > 40)
        {
            return WalkStatus::kNotFound;
        }
    }
}
#endif
static PinnedOpen openPinnedUnderRoot(const RootInfo &root,
                                      const std::string &absPath)
{
    PinnedOpen out;
#ifndef _WIN32
    if (root.fd < 0 || root.canonicalRoot.empty())
    {
        out.status = WalkStatus::kError;
        return out;
    }
    auto compsOpt = pathComponentsUnderRoot(root, absPath);
    if (!compsOpt)
    {
        out.status = WalkStatus::kEscape;
        return out;
    }
    std::string rel;
    for (const auto &comp : *compsOpt)
    {
        if (!rel.empty())
        {
            rel += '/';
        }
        rel += comp;
    }
    if (rel.empty())
    {
        rel = ".";
    }
    int fd = -1;
    bool unavailable = false;
    auto status = tryOpenAt2(root.fd, rel, fd, unavailable);
    if (unavailable)
    {
        status = openViaWalk(root.fd,
                             root.canonicalRoot,
                             std::deque<std::string>(compsOpt->begin(),
                                                     compsOpt->end()),
                             fd);
    }
    if (status != WalkStatus::kOk)
    {
        out.status = status;
        return out;
    }
    struct stat fst {};
    if (::fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode))
    {
        ::close(fd);
        out.status = WalkStatus::kNotFound;
        return out;
    }
    fillFileStat(fst, out.stat);
    out.status = WalkStatus::kOk;
    out.fd = fd;
    return out;
#else
    (void)root;
    (void)absPath;
    out.status = WalkStatus::kError;
    return out;
#endif
}
#ifndef _WIN32
static bool lexicalRelativePathString(const std::filesystem::path &root,
                                      const std::filesystem::path &candidate,
                                      std::string &relOut)
{
    auto it = candidate.begin();
    for (const auto &rootElem : root)
    {
        if (it == candidate.end() || *it != rootElem)
            return false;
        ++it;
    }
    relOut.clear();
    for (; it != candidate.end(); ++it)
    {
        const auto element = it->string();
        if (element == "." || element == "..")
            return false;
        if (!relOut.empty())
            relOut.push_back('/');
        relOut.append(element);
    }
    if (relOut.empty())
        relOut = ".";
    return true;
}
#endif

static std::optional<FileStat> statPinnedUnderRoot(const RootInfo &root,
                                                   const std::string &absPath)
{
#ifndef _WIN32
    if (root.fd >= 0)
    {
        const auto candidate =
            std::filesystem::path(utils::toNativePath(absPath));
        std::string rel;
        if (lexicalRelativePathString(root.lexicalRoot, candidate, rel))
        {
            struct stat st {};
            if (::fstatat(root.fd, rel.c_str(), &st, 0) == 0)
            {
                if (!S_ISREG(st.st_mode))
                    return std::nullopt;
                FileStat fastStat;
                fillFileStat(st, fastStat);
                return fastStat;
            }
            if (errno == ENOENT || errno == ENOTDIR || errno == ELOOP)
                return std::nullopt;
        }
    }
#endif
    auto pinned = openPinnedUnderRoot(root, absPath);
    if (pinned.status != WalkStatus::kOk)
    {
        return std::nullopt;
    }
    auto stat = pinned.stat;
#ifndef _WIN32
    ::close(pinned.fd);
#endif
    return stat;
}

static void closePinned(PinnedOpen &pinned)
{
#ifndef _WIN32
    if (pinned.fd >= 0)
    {
        ::close(pinned.fd);
        pinned.fd = -1;
    }
#else
    (void)pinned;
#endif
}

void StaticFileRouter::sendStaticFileResponse(
    const std::string &filePath,
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback,
    const std::string_view &defaultContentType)
{
    sendStaticFileResponse(std::filesystem::path{},
                           filePath,
                           req,
                           std::move(callback),
                           defaultContentType);
}

void StaticFileRouter::sendStaticFileResponse(
    const std::filesystem::path &rootPath,
    const std::string &filePath,
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback,
    const std::string_view &defaultContentType,
    std::optional<FileStat> preStat)
{
    if (req->method() != Get)
    {
        callback(app().getCustomErrorHandler()(k405MethodNotAllowed, req));
        return;
    }
    const std::string cacheScope = rootPath.string();
    const auto escapesRoot = [this, &rootPath](const std::string &candidate) {
        std::error_code err;
        const auto fsCandidate =
            std::filesystem::path(utils::toNativePath(candidate));
        if (!std::filesystem::exists(fsCandidate, err))
        {
            return false;
        }
        const auto canonicalCandidate =
            std::filesystem::canonical(fsCandidate, err);
        if (err)
        {
            return true;
        }
        if (!rootPath.empty())
        {
            if (rootPath == documentRootPath_ &&
                !documentRootCanonicalPath_.empty())
            {
                return !hasPathPrefix(documentRootCanonicalPath_,
                                      canonicalCandidate);
            }
            if (ioLocationsPtr_)
            {
                for (const auto &location : **ioLocationsPtr_)
                {
                    if (location.rootPath_ == rootPath &&
                        !location.canonicalRootPath_.empty())
                    {
                        return !hasPathPrefix(location.canonicalRootPath_,
                                              canonicalCandidate);
                    }
                }
            }
            return !hasPathPrefix(canonicalOrSelf(rootPath),
                                  canonicalCandidate);
        }
        if ((!documentRootCanonicalPath_.empty() &&
             hasPathPrefix(documentRootCanonicalPath_, canonicalCandidate)) ||
            (documentRootCanonicalPath_.empty() &&
             !documentRootPath_.empty() &&
             !existingPathEscapesRoot(documentRootPath_, candidate)))
        {
            return false;
        }
        if (ioLocationsPtr_)
        {
            for (const auto &location : **ioLocationsPtr_)
            {
                if ((!location.canonicalRootPath_.empty() &&
                     hasPathPrefix(location.canonicalRootPath_,
                                   canonicalCandidate)) ||
                    (location.canonicalRootPath_.empty() &&
                     !location.rootPath_.empty() &&
                     !existingPathEscapesRoot(location.rootPath_, candidate)))
                {
                    return false;
                }
            }
        }
        return true;
    };
    const auto fingerprintOf = [](const FileStat &st) {
        CachedFileStat fingerprint;
        fingerprint.valid_ = true;
        fingerprint.size_ = st.fileSize_;
        fingerprint.mtimeSec_ = st.mtimeSec_;
        fingerprint.mtimeNsec_ = st.mtimeNsec_;
        fingerprint.ino_ = st.ino_;
        fingerprint.dev_ = st.dev_;
        return fingerprint;
    };
    const auto fingerprintMatches = [](const FileStat &st,
                                       const CachedFileStat &fingerprint) {
        return fingerprint.valid_ && st.fileSize_ == fingerprint.size_ &&
               st.mtimeSec_ == fingerprint.mtimeSec_ &&
               st.mtimeNsec_ == fingerprint.mtimeNsec_ &&
               st.ino_ == fingerprint.ino_ && st.dev_ == fingerprint.dev_;
    };
    const auto canonicalForOpen = [](const std::string &path) {
        std::error_code err;
        auto canonical =
            std::filesystem::canonical(utils::toNativePath(path), err);
        return err ? path : canonical.string();
    };
    const auto resolveRootInfo = [&]() {
        RootInfo info;
        const auto fillFrom = [&](const std::filesystem::path &lexical,
                                  const std::filesystem::path &canonical,
                                  const std::shared_ptr<int> &fdPtr) {
            info.lexicalRoot = lexical;
            info.canonicalRoot = canonical.string();
            info.keepAlive = fdPtr;
            info.fd = fdPtr ? *fdPtr : -1;
        };
        const auto tempInfo = [&](const std::filesystem::path &lexical) {
            auto canon = canonicalOrSelf(lexical);
            fillFrom(lexical, canon, openRootDirFd(canon));
        };
        const auto docrootInfo = [&]() {
            fillFrom(documentRootPath_,
                     documentRootCanonicalPath_,
                     documentRootFd_);
            if (info.fd < 0)
            {
                tempInfo(documentRootPath_);
            }
        };
        if (!rootPath.empty())
        {
            if (rootPath == documentRootPath_)
            {
                docrootInfo();
                return info;
            }
            if (ioLocationsPtr_)
            {
                for (const auto &location : **ioLocationsPtr_)
                {
                    if (!location.rootPath_.empty() &&
                        location.rootPath_ == rootPath)
                    {
                        fillFrom(location.rootPath_,
                                 location.canonicalRootPath_,
                                 location.rootFd_);
                        if (info.fd < 0)
                        {
                            tempInfo(location.rootPath_);
                        }
                        return info;
                    }
                }
            }
            tempInfo(rootPath);
            return info;
        }
        {
            std::error_code canonErr;
            const auto canonicalFile = std::filesystem::canonical(
                std::filesystem::path(utils::toNativePath(filePath)),
                canonErr);
            if (!canonErr)
            {
                if (!documentRootCanonicalPath_.empty() &&
                    hasPathPrefix(documentRootCanonicalPath_, canonicalFile))
                {
                    docrootInfo();
                    return info;
                }
                if (ioLocationsPtr_)
                {
                    for (const auto &location : **ioLocationsPtr_)
                    {
                        if (!location.canonicalRootPath_.empty() &&
                            hasPathPrefix(location.canonicalRootPath_,
                                          canonicalFile))
                        {
                            fillFrom(location.rootPath_,
                                     location.canonicalRootPath_,
                                     location.rootFd_);
                            if (info.fd < 0)
                            {
                                tempInfo(location.rootPath_);
                            }
                            return info;
                        }
                    }
                }
            }
        }
        if (!documentRootPath_.empty() &&
            isUnderCanonicalRoot(documentRootPath_,
                                 std::filesystem::path(
                                     utils::toNativePath(filePath))))
        {
            docrootInfo();
            return info;
        }
        if (ioLocationsPtr_)
        {
            for (const auto &location : **ioLocationsPtr_)
            {
                if (!location.rootPath_.empty() &&
                    isUnderCanonicalRoot(location.rootPath_,
                                         std::filesystem::path(
                                             utils::toNativePath(filePath))))
                {
                    fillFrom(location.rootPath_,
                             location.canonicalRootPath_,
                             location.rootFd_);
                    if (info.fd < 0)
                    {
                        tempInfo(location.rootPath_);
                    }
                    return info;
                }
            }
        }
        return info;
    };
    const RootInfo rootInfo = resolveRootInfo();
    const bool walkUsable = rootInfo.fd >= 0;
#ifndef _WIN32
    if (!walkUsable)
    {
        defaultHandler_(req, std::move(callback));
        return;
    }
#else
    if (escapesRoot(filePath))
    {
        callback(app().getCustomErrorHandler()(k403Forbidden, req));
        return;
    }
#endif
    const auto statForServing =
        [&rootInfo, walkUsable](const std::string &path)
        -> std::optional<FileStat> {
        if (walkUsable)
        {
            return statPinnedUnderRoot(rootInfo, path);
        }
        FileStat st;
        if (getFileStat(path, st))
        {
            return st;
        }
        return std::nullopt;
    };

    const auto addVary = [this](const HttpResponsePtr &response) {
        for (const auto &header : headers_)
        {
            if (header.first.size() == 4 &&
                std::equal(header.first.begin(),
                           header.first.end(),
                           "vary",
                           [](unsigned char c, char expected) {
                               return std::tolower(c) == expected;
                           }))
            {
                response->addHeader(header.first, header.second);
            }
        }
        if (brStaticFlag_ || gzipStaticFlag_)
        {
            const auto &vary =
                static_cast<HttpResponseImpl *>(response.get())
                    ->getHeaderBy("vary");
            if (vary != "*")
            {
                response->addHeader("Vary",
                                    vary.empty() ? "Accept-Encoding"
                                                 : vary + ", Accept-Encoding");
            }
        }
    };

    FileStat fileStat;
    bool fileExists = false;
    std::optional<PinnedOpen> rangePinned;
    const auto rangeStr = req->findHeaderView("range");
    if (enableRange_ && !rangeStr.empty())
    {
        if (walkUsable)
        {
            rangePinned = openPinnedUnderRoot(rootInfo, filePath);
            if (rangePinned->status == WalkStatus::kEscape)
            {
                callback(app().getCustomErrorHandler()(k403Forbidden, req));
                return;
            }
            if (rangePinned->status != WalkStatus::kOk)
            {
                defaultHandler_(req, std::move(callback));
                return;
            }
            fileStat = rangePinned->stat;
        }
        else if (!getFileStat(filePath, fileStat))
        {
            defaultHandler_(req, std::move(callback));
            return;
        }
        fileExists = true;
        formatModifiedTimeStr(fileStat);
        const auto modiStr = req->findHeaderView("if-modified-since");
        if (enableLastModify_ && modiStr == fileStat.modifiedTimeStr_)
        {
            LOG_TRACE << "Not modified!";
            if (rangePinned)
            {
                closePinned(*rangePinned);
            }
            std::shared_ptr<HttpResponseImpl> resp =
                std::make_shared<HttpResponseImpl>();
            resp->setStatusCode(k304NotModified);
            resp->setContentTypeCode(CT_NONE);
            addVary(resp);
            callback(resp);
            return;
        }
        const auto ifRange = req->findHeaderView("if-range");
        if (ifRange.empty() || ifRange == fileStat.modifiedTimeStr_)
        {
            std::vector<FileRange> ranges;
            switch (parseRangeHeader(rangeStr, fileStat.fileSize_, ranges))
            {
                case FileRangeParseResult::SinglePart:
                case FileRangeParseResult::MultiPart:
                {
                    auto firstRange = ranges.front();
                    auto ct = fileNameToContentTypeAndMime(filePath);
                    HttpResponsePtr resp;
                    if (rangePinned)
                    {
                        int fd = rangePinned->fd;
                        rangePinned->fd = -1;
                        resp = HttpResponse::newFileResponseFromFd(
                            fd,
                            fileStat.fileSize_,
                            firstRange.start,
                            firstRange.end - firstRange.start,
                            true,
                            "",
                            ct.first,
                            std::string(ct.second),
                            req);
                    }
                    else
                    {
                        resp = HttpResponse::newFileResponse(
                            canonicalForOpen(filePath),
                            firstRange.start,
                            firstRange.end - firstRange.start,
                            true,
                            "",
                            ct.first,
                            std::string(ct.second),
                            req);
                    }
                    if (!fileStat.modifiedTimeStr_.empty())
                    {
                        resp->addHeader("Last-Modified",
                                        fileStat.modifiedTimeStr_);
                        if (staticFilesCacheTime_ > 0)
                        {
                            resp->addHeader(
                                "Expires",
                                utils::getHttpFullDateStr(
                                    ultrantor::Date::date().after(static_cast<
                                        double>(staticFilesCacheTime_))));
                        }
                    }
                    callback(resp);
                    return;
                }
                case FileRangeParseResult::NotSatisfiable:
                {
                    if (rangePinned)
                    {
                        closePinned(*rangePinned);
                    }
                    auto resp = HttpResponse::newHttpResponse();
                    resp->setStatusCode(k416RequestedRangeNotSatisfiable);
                    char buf[64];
                    snprintf(buf,
                             sizeof(buf),
                             "bytes */%zu",
                             fileStat.fileSize_);
                    resp->addHeader("Content-Range", std::string(buf));
                    callback(resp);
                    return;
                }
                default:
                    break;
            }
        }
    }

    if (rangePinned)
    {
        closePinned(*rangePinned);
    }

    auto selectedFilePath = filePath;
    std::string contentEncoding;
    HttpResponsePtr cachedResp;
    CachedFileStat cachedFingerprint;
    auto &cacheMap = staticFilesCache_->getThreadData();
    std::string cacheKeyScratch;
    cacheKeyScratch.reserve(cacheScope.size() + filePath.size() + 8);
    const auto buildCacheKey = [&](const std::string &encoding) {
        cacheKeyScratch.clear();
        cacheKeyScratch.append(cacheScope);
        cacheKeyScratch.push_back('|');
        cacheKeyScratch.append(encoding);
        cacheKeyScratch.push_back('|');
        cacheKeyScratch.append(filePath);
        return cacheKeyScratch;
    };
    const auto findCachedResponse = [&](const std::string &encoding) {
        auto iter = cacheMap.find(buildCacheKey(encoding));
        if (iter == cacheMap.end())
        {
            return false;
        }
        cachedResp = iter->second.response_;
        cachedFingerprint = iter->second.stat_;
        return true;
    };
    const auto dropCachedResponse = [&](const std::string &encoding) {
        buildCacheKey(encoding);
        cacheMap.erase(cacheKeyScratch);
        staticFilesCacheMap_->getThreadData()->erase(cacheKeyScratch);
        cachedResp.reset();
        cachedFingerprint = CachedFileStat{};
    };
    const auto acceptEncoding = req->findHeaderView("accept-encoding");
    const auto selectCompressedFile = [&](const char *encoding,
                                          const char *extension) {
        if (acceptEncoding.find(encoding) == std::string::npos)
        {
            return false;
        }
        auto compressedFilePath = filePath + extension;
        if (findCachedResponse(encoding))
        {
            auto servedStat = statForServing(compressedFilePath);
            if (servedStat &&
                fingerprintMatches(*servedStat, cachedFingerprint))
            {
                contentEncoding = encoding;
                selectedFilePath = std::move(compressedFilePath);
                return true;
            }
            dropCachedResponse(encoding);
        }
        if (!statForServing(compressedFilePath))
        {
            return false;
        }
        selectedFilePath = std::move(compressedFilePath);
        contentEncoding = encoding;
        return true;
    };
    if (!(brStaticFlag_ && selectCompressedFile("br", ".br")) &&
        !(gzipStaticFlag_ && selectCompressedFile("gzip", ".gz")))
    {
        if (findCachedResponse(""))
        {
            auto servedStat = preStat ? preStat : statForServing(filePath);
            if (!servedStat ||
                !fingerprintMatches(*servedStat, cachedFingerprint))
            {
                dropCachedResponse("");
            }
        }
    }
    if (contentEncoding.empty())
    {
        // In-memory compressed variants stored next to the identity entry
        // (see the cache-store path below). Serving one avoids recompressing
        // the body on every cache hit; the variant already carries
        // Content-Encoding, so the response compression path leaves it
        // untouched.
        const auto tryVariant = [&](const char *encoding) {
            if (!findCachedResponse(encoding))
            {
                return false;
            }
            auto servedStat = preStat ? preStat : statForServing(filePath);
            if (!servedStat ||
                !fingerprintMatches(*servedStat, cachedFingerprint))
            {
                dropCachedResponse(encoding);
                return false;
            }
            contentEncoding = encoding;
            return true;
        };
#ifdef USE_BROTLI
        if (app().isBrotliEnabled() &&
            acceptEncoding.find("br") != std::string::npos)
        {
            (void)tryVariant("br");
        }
#endif
#ifdef USE_ZSTD
        if (contentEncoding.empty() && app().isZstdEnabled() &&
            acceptEncoding.find("zstd") != std::string::npos)
        {
            (void)tryVariant("zstd");
        }
#endif
        if (contentEncoding.empty() && app().isGzipEnabled() &&
            acceptEncoding.find("gzip") != std::string::npos)
        {
            (void)tryVariant("gzip");
        }
    }
    buildCacheKey(contentEncoding);
    if (selectedFilePath != filePath && !walkUsable &&
        escapesRoot(selectedFilePath))
    {
        if (cachedResp)
        {
            dropCachedResponse(contentEncoding);
        }
        callback(app().getCustomErrorHandler()(k403Forbidden, req));
        return;
    }

    if (enableLastModify_)
    {
        if (cachedResp)
        {
            if (static_cast<HttpResponseImpl *>(cachedResp.get())
                    ->getHeaderBy("last-modified") ==
                req->findHeaderView("if-modified-since"))
            {
                std::shared_ptr<HttpResponseImpl> resp =
                    std::make_shared<HttpResponseImpl>();
                resp->setStatusCode(k304NotModified);
                resp->setContentTypeCode(CT_NONE);
                addVary(resp);
                callback(resp);
                return;
            }
        }
        else
        {
            LOG_TRACE << "enabled LastModify";
            if (!fileExists)
            {
                auto st = preStat ? preStat : statForServing(filePath);
                if (!st)
                {
                    defaultHandler_(req, std::move(callback));
                    return;
                }
                fileStat = *st;
            }
            fileExists = true;
            formatModifiedTimeStr(fileStat);
            const auto modiStr = req->findHeaderView("if-modified-since");
            if (modiStr == fileStat.modifiedTimeStr_)
            {
                LOG_TRACE << "not Modified!";
                std::shared_ptr<HttpResponseImpl> resp =
                    std::make_shared<HttpResponseImpl>();
                resp->setStatusCode(k304NotModified);
                resp->setContentTypeCode(CT_NONE);
                addVary(resp);
                callback(resp);
                return;
            }
        }
    }
    if (cachedResp)
    {
        LOG_TRACE << "Using file cache";
        callback(cachedResp);
        return;
    }
    std::optional<PinnedOpen> pinned;
    if (walkUsable)
    {
        pinned = openPinnedUnderRoot(rootInfo, selectedFilePath);
        if (pinned->status == WalkStatus::kEscape)
        {
            callback(app().getCustomErrorHandler()(k403Forbidden, req));
            return;
        }
        if (pinned->status != WalkStatus::kOk)
        {
            defaultHandler_(req, std::move(callback));
            return;
        }
    }
    else if (!fileExists)
    {
        std::filesystem::path fsFilePath(utils::toNativePath(filePath));
        std::error_code err;
        if (!std::filesystem::exists(fsFilePath, err) ||
            !std::filesystem::is_regular_file(fsFilePath, err))
        {
            defaultHandler_(req, std::move(callback));
            return;
        }
    }

    auto ct = fileNameToContentTypeAndMime(filePath);
    CachedFileStat servedFingerprint;
    HttpResponsePtr resp;
    if (pinned)
    {
        servedFingerprint = fingerprintOf(pinned->stat);
        int fd = pinned->fd;
        pinned->fd = -1;
        resp = HttpResponse::newFileResponseFromFd(fd,
                                                   pinned->stat.fileSize_,
                                                   0,
                                                   0,
                                                   false,
                                                   "",
                                                   ct.first,
                                                   std::string(ct.second),
                                                   req);
    }
    else
    {
        FileStat servedStat;
        if (getFileStat(selectedFilePath, servedStat))
        {
            servedFingerprint = fingerprintOf(servedStat);
        }
        resp = HttpResponse::newFileResponse(canonicalForOpen(selectedFilePath),
                                             "",
                                             ct.first,
                                             std::string(ct.second),
                                             req);
    }
    if (!contentEncoding.empty())
    {
        resp->addHeader("Content-Encoding", contentEncoding);
    }
    if (resp->statusCode() != k404NotFound)
    {
        if (resp->getContentType() == CT_APPLICATION_OCTET_STREAM &&
            !defaultContentType.empty())
        {
            resp->setContentTypeCodeAndCustomString(CT_CUSTOM,
                                                    defaultContentType);
        }
        if (fileExists)
            formatModifiedTimeStr(fileStat);
        if (!fileStat.modifiedTimeStr_.empty())
        {
            resp->addHeader("Last-Modified", fileStat.modifiedTimeStr_);
            if (staticFilesCacheTime_ > 0)
            {
                resp->addHeader(
                    "Expires",
                    utils::getHttpFullDateStr(ultrantor::Date::date().after(
                        static_cast<double>(staticFilesCacheTime_))));
            }
        }
        if (enableRange_)
        {
            resp->addHeader("accept-range", "bytes");
        }
        if (!headers_.empty())
        {
            for (auto &header : headers_)
            {
                resp->addHeader(header.first, header.second);
            }
        }
        addVary(resp);
        if (staticFilesCacheTime_ >= 0)
        {
            LOG_TRACE << "Save in cache for " << staticFilesCacheTime_
                      << " seconds";
            resp->setExpiredTime(staticFilesCacheTime_);
            static constexpr size_t kMaxCachedStaticResponses = 1024;
            // fd-carrying responses keep a file descriptor open while cached;
            // bound them separately (lower) so that many distinct files cannot
            // exhaust the process fd limit per IO thread.
            static constexpr size_t kMaxCachedFdResponses = 128;
            const auto fdCarryingCachedCount = [&cacheMap]() {
                size_t count = 0;
                for (const auto &entry : cacheMap)
                {
                    if (entry.second.response_ &&
                        static_cast<const HttpResponseImpl *>(
                            entry.second.response_.get())
                                ->sendfileFd() >= 0)
                    {
                        ++count;
                    }
                }
                return count;
            };
            const bool respHoldsFd =
                static_cast<HttpResponseImpl *>(resp.get())->sendfileFd() >= 0;
            if (cacheMap.size() < kMaxCachedStaticResponses &&
                (!respHoldsFd ||
                 fdCarryingCachedCount() < kMaxCachedFdResponses))
            {
                CachedStaticResponse cached;
                cached.response_ = resp;
                cached.stat_ = servedFingerprint;
                staticFilesCache_->getThreadData()[cacheKeyScratch] =
                    std::move(cached);
                staticFilesCacheMap_->getThreadData()->insert(
                    cacheKeyScratch,
                    0,
                    staticFilesCacheTime_,
                    [this, cacheKey = cacheKeyScratch]() {
                        LOG_TRACE << "Erase cache";
                        auto &threadCache =
                            staticFilesCache_->getThreadData();
                        auto iter = threadCache.find(cacheKey);
                        if (iter != threadCache.end())
                        {
                            threadCache.erase(iter);
                        }
                    });
            }
            if (contentEncoding.empty())
            {
                // Precompress once alongside the identity entry so later hits
                // serve the encoded variant instead of recompressing (and
                // deep-copying) the response on every request.
                auto *respImpl = static_cast<HttpResponseImpl *>(resp.get());
                if (respImpl->shouldBeCompressed())
                {
                    const auto body = resp->getBody();
                    const auto storeVariant =
                        [&](const char *encoding, std::string compressed) {
                            if (compressed.empty() ||
                                cacheMap.size() >= kMaxCachedStaticResponses)
                            {
                                return;
                            }
                            auto variant =
                                std::make_shared<HttpResponseImpl>(*respImpl);
                            variant->setBody(std::move(compressed));
                            variant->addHeader("Content-Encoding", encoding);
                            variant->setExpiredTime(staticFilesCacheTime_);
                            CachedStaticResponse cachedVariant;
                            cachedVariant.response_ = variant;
                            cachedVariant.stat_ = servedFingerprint;
                            const std::string variantKey =
                                buildCacheKey(encoding);
                            cacheMap[variantKey] =
                                std::move(cachedVariant);
                            staticFilesCacheMap_->getThreadData()->insert(
                                variantKey,
                                0,
                                staticFilesCacheTime_,
                                [this, cacheKey = variantKey]() {
                                    LOG_TRACE << "Erase cache";
                                    auto &threadCache =
                                        staticFilesCache_->getThreadData();
                                    auto iter = threadCache.find(cacheKey);
                                    if (iter != threadCache.end())
                                    {
                                        threadCache.erase(iter);
                                    }
                                });
                        };
#ifdef USE_BROTLI
                    if (app().isBrotliEnabled())
                    {
                        storeVariant("br",
                                     drogon::utils::brotliCompress(
                                         body.data(), body.size()));
                    }
#endif
#ifdef USE_ZSTD
                    if (app().isZstdEnabled())
                    {
                        storeVariant("zstd",
                                     drogon::utils::zstdCompress(
                                         body.data(), body.size()));
                    }
#endif
                    if (app().isGzipEnabled())
                    {
                        storeVariant("gzip",
                                     drogon::utils::gzipCompress(body.data(),
                                                                 body.size()));
                    }
                }
            }
        }
        callback(resp);
        return;
    }
    callback(resp);
}

void StaticFileRouter::setFileTypes(const std::vector<std::string> &types)
{
    fileTypeSet_.clear();
    for (auto const &type : types)
    {
        fileTypeSet_.insert(type);
    }
}

void StaticFileRouter::defaultHandler(
    const HttpRequestPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    callback(HttpResponse::newNotFoundResponse(req));
}
