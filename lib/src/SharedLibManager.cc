#include "SharedLibManager.h"
#include <drogon/config.h>
#include <cerrno>
#include <dirent.h>
#include <dlfcn.h>
#include <fstream>
#include <future>
#include <memory>
#include <sstream>
#include <sys/types.h>
#include <sys/wait.h>
#include <ultrantor/net/Channel.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/Logger.h>
#include <unistd.h>
#if defined(__linux__)
#include <fcntl.h>
#include <sys/inotify.h>
#endif
static int safeExec(const std::vector<std::string> &args)
{
    if (args.empty())
        return -1;

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (auto &a : args)
        argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid == -1)
    {
        perror("fork");
        return -1;
    }
    if (pid == 0)
    {
        execvp(argv[0], argv.data());
        perror("execvp");
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) == -1)
    {
        perror("waitpid");
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

namespace
{
// Bounds recursive directory walks: stat() follows symlinks, so a symlinked
// directory loop would otherwise recurse until the stack overflows.
constexpr int kMaxScanDepth = 32;

void forEachFileInImpl(
    const std::string &path,
    const std::function<void(const std::string &, const struct stat &)> &cb,
    int depth,
    std::unordered_set<std::pair<dev_t, ino_t>> &visited)
{
    if (depth > kMaxScanDepth)
    {
        LOG_ERROR << "forEachFileIn: scan depth limit exceeded at " << path;
        return;
    }
    DIR *dp;
    struct dirent *dirp;
    struct stat st;
    if ((dp = opendir(path.c_str())) == NULL)
    {
        LOG_ERROR << "can't open dir,path:" << path;
        return;
    }
    while ((dirp = readdir(dp)) != NULL)
    {
        if (dirp->d_name[0] == '.')
            continue;
        std::string filename = dirp->d_name;
        std::string fullname = path;
        fullname.append("/").append(filename);
        if (stat(fullname.c_str(), &st) == -1)
        {
            perror("stat");
            closedir(dp);
            return;
        }
        if (S_ISDIR(st.st_mode))
        {
            // Skip directories already visited (symlink cycles or shared
            // subtrees) to keep recursive walks terminating.
            const std::pair<dev_t, ino_t> key{st.st_dev, st.st_ino};
            if (!visited.insert(key).second)
                continue;
            forEachFileInImpl(fullname, cb, depth + 1, visited);
        }
        else
        {
            cb(fullname, st);
        }
    }
    closedir(dp);
    return;
}
}  // namespace

static void forEachFileIn(
    const std::string &path,
    const std::function<void(const std::string &, const struct stat &)> &cb)
{
    std::unordered_set<std::pair<dev_t, ino_t>> visited;
    struct stat rootSt;
    if (stat(path.c_str(), &rootSt) == 0)
        visited.insert({rootSt.st_dev, rootSt.st_ino});
    forEachFileInImpl(path, cb, 0, visited);
}

using namespace drogon;

SharedLibManager::SharedLibManager(const std::vector<std::string> &libPaths,
                                   const std::string &outputPath)
    : libPaths_(libPaths), outputPath_(outputPath)
{
    workingThread_.run();
    timeId_ =
        workingThread_.getLoop()->runEvery(5.0, [this]() { managerLibs(); });
}

SharedLibManager::~SharedLibManager()
{
    workingThread_.getLoop()->invalidateTimer(timeId_);
    if (workingThread_.getLoop()->isInLoopThread())
    {
        teardownHotReloadOnLoop();
        return;
    }
    auto done = std::make_shared<std::promise<void>>();
    auto future = done->get_future();
    workingThread_.getLoop()->runInLoop([this, done]() {
        teardownHotReloadOnLoop();
        done->set_value();
    });
    future.get();
}

void SharedLibManager::managerLibs()
{
    for (auto const &libPath : libPaths_)
    {
        forEachFileIn(
            libPath,
            [this, libPath](const std::string &filename,
                            const struct stat &st) {
                auto pos = filename.rfind('.');
                if (pos != std::string::npos)
                {
                    auto exName = filename.substr(pos + 1);
                    if (exName == "csp")
                    {
                        auto lockFile = filename + ".lock";
                        std::ifstream fin(lockFile);
                        if (fin)
                        {
                            return;
                        }

                        void *oldHandle = nullptr;
                        if (dlMap_.find(filename) != dlMap_.end())
                        {
#if defined __linux__ || defined __HAIKU__
                            if (st.st_mtim.tv_sec >
                                dlMap_[filename].mTime.tv_sec)
#elif defined _WIN32
                            if (st.st_mtime > dlMap_[filename].mTime.tv_sec)
#else
                            if (st.st_mtimespec.tv_sec >
                                dlMap_[filename].mTime.tv_sec)
#endif
                            {
                                LOG_TRACE << "new csp file:" << filename;
                                oldHandle = dlMap_[filename].handle;
                            }
                            else
                                return;
                        }

                        {
                            std::ofstream fout(lockFile);
                        }

                        auto srcFile = filename.substr(0, pos);
                        if (!outputPath_.empty())
                        {
                            pos = srcFile.rfind("/");
                            if (pos != std::string::npos)
                            {
                                srcFile = srcFile.substr(pos + 1);
                            }
                            srcFile = outputPath_ + "/" + srcFile;
                        }
                        auto soFile = srcFile + ".so";
                        DLStat dlStat;
                        if (!shouldCompileLib(soFile, st))
                        {
                            LOG_TRACE << "Using already compiled library:"
                                      << soFile;
                            dlStat.handle = loadLib(soFile, oldHandle);
                        }
                        else
                        {
                            const std::string &outDir =
                                !outputPath_.empty() ? outputPath_ : libPath;
                            std::vector<std::string> genArgs = {"drogon_ctl",
                                                                "create",
                                                                "view",
                                                                filename,
                                                                "-o",
                                                                outDir};
                            srcFile.append(".cc");
                            LOG_TRACE << "drogon_ctl create view " << filename
                                      << " -o " << outDir;
                            auto r = safeExec(genArgs);
                            if (r != 0)
                            {
                                LOG_ERROR
                                    << "Failed to generate source code for "
                                    << filename;

                                dlStat.handle = oldHandle;
                                return;
                            }
                            dlStat.handle =
                                compileAndLoadLib(srcFile, oldHandle);
                        }
#if defined __linux__ || defined __HAIKU__
                        dlStat.mTime = st.st_mtim;
#elif defined _WIN32
                        dlStat.mTime.tv_sec = st.st_mtime;
#else
                        dlStat.mTime = st.st_mtimespec;
#endif
                        if (dlStat.handle)
                        {
                            dlMap_[filename] = dlStat;
                        }
                        else
                        {
                            dlStat.handle = dlMap_[filename].handle;
                            dlMap_[filename] = dlStat;
                        }
                        workingThread_.getLoop()->runAfter(3.5, [lockFile]() {
                            LOG_TRACE << "remove file " << lockFile;
                            if (unlink(lockFile.c_str()) == -1)
                                perror("");
                        });
                    }
                }
            });
    }
}

void *SharedLibManager::compileAndLoadLib(const std::string &sourceFile,
                                          void *oldHld)
{
    LOG_TRACE << "src:" << sourceFile;
    auto pos = sourceFile.rfind('.');
    auto soFile = sourceFile.substr(0, pos);
    soFile.append(".so");
    std::vector<std::string> compileArgs;
    compileArgs.push_back(COMPILER_COMMAND);
    auto splitIntoArgs = [&](const std::string &s) {
        std::istringstream iss(s);
        std::string token;
        while (iss >> token)
            compileArgs.push_back(token);
    };
    compileArgs.push_back(sourceFile);
    splitIntoArgs(COMPILATION_FLAGS);
    splitIntoArgs(INCLUDING_DIRS);
    if (std::string(COMPILER_ID).find("Clang") != std::string::npos)
    {
        compileArgs.push_back("-shared");
        compileArgs.push_back("-fPIC");
        compileArgs.push_back("-undefined");
        compileArgs.push_back("dynamic_lookup");
    }
    else
    {
        compileArgs.push_back("-shared");
        compileArgs.push_back("-fPIC");
        compileArgs.push_back("--no-gnu-unique");
    }
    compileArgs.push_back("-o");
    compileArgs.push_back(soFile);

    LOG_TRACE << COMPILER_COMMAND << " " << sourceFile << " ... -o " << soFile;

    if (safeExec(compileArgs) == 0)
    {
        LOG_TRACE << "Compiled successfully:" << soFile;
        return loadLib(soFile, oldHld);
    }
    else
    {
        LOG_DEBUG << "Could not compile library.";
        return nullptr;
    }
}

bool SharedLibManager::shouldCompileLib(const std::string &soFile,
                                        const struct stat &sourceStat)
{
#if defined __linux__ || defined __HAIKU__
    auto sourceModifiedTime = sourceStat.st_mtim.tv_sec;
#elif defined _WIN32
    auto sourceModifiedTime = sourceStat.st_mtime;
#else
    auto sourceModifiedTime = sourceStat.st_mtimespec.tv_sec;
#endif

    struct stat soStat;
    if (stat(soFile.c_str(), &soStat) == -1)
    {
        LOG_TRACE << "Cannot determine modification time for:" << soFile;
        return true;
    }

#if defined __linux__ || defined __HAIKU__
    auto soModifiedTime = soStat.st_mtim.tv_sec;
#elif defined _WIN32
    auto soModifiedTime = soStat.st_mtime;
#else
    auto soModifiedTime = soStat.st_mtimespec.tv_sec;
#endif

    return (sourceModifiedTime > soModifiedTime);
}

void *SharedLibManager::loadLib(const std::string &soFile, void *oldHld)
{
    if (!oldHld)
    {
        auto handle = dlopen(soFile.c_str(), RTLD_LAZY);
        if (!handle)
        {
            LOG_ERROR << "load " << soFile << " error!";
            LOG_ERROR << dlerror();
        }
        else
        {
            LOG_TRACE << "Successfully loaded library file " << soFile;
        }
        return handle;
    }
    const std::string stagingPath =
        soFile + ".reload." + std::to_string(++reloadCounter_);
    {
        std::ifstream in(soFile, std::ios::binary);
        if (!in)
        {
            LOG_ERROR << "hot reload: cannot read " << soFile
                      << ", keeping the loaded library";
            return oldHld;
        }
        std::ofstream out(stagingPath, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            LOG_ERROR << "hot reload: cannot write staging file "
                      << stagingPath << ", keeping the loaded library";
            return oldHld;
        }
        out << in.rdbuf();
        out.flush();
        if (!out)
        {
            LOG_ERROR << "hot reload: staging copy of " << soFile
                      << " failed, keeping the loaded library";
            out.close();
            unlink(stagingPath.c_str());
            return oldHld;
        }
    }
    auto handle = dlopen(stagingPath.c_str(), RTLD_LAZY);
    if (!handle)
    {
        LOG_ERROR << "hot reload: load of staged " << stagingPath
                  << " failed, keeping the loaded library: " << dlerror();
        unlink(stagingPath.c_str());
        return oldHld;
    }
    LOG_TRACE << "hot reload: staged library loaded from " << stagingPath;
    // Never dlclose the previously loaded library: request threads may still
    // be executing view code inside it, and unmapping it would be a
    // use-after-free. Retire the handle instead (the mapping is kept until
    // process exit; acceptable for the dev-only hot-reload feature).
    retiredHandles_.push_back(oldHld);
    unlink(stagingPath.c_str());
    return handle;
}

bool SharedLibManager::isSoFile(const std::string &filename)
{
    return filename.size() > 3 &&
           filename.compare(filename.size() - 3, 3, ".so") == 0;
}

struct timespec SharedLibManager::mtimeOf(const struct stat &st)
{
    struct timespec result = {0, 0};
#if defined __linux__ || defined __HAIKU__
    result = st.st_mtim;
#elif defined _WIN32
    result.tv_sec = st.st_mtime;
#else
    result = st.st_mtimespec;
#endif
    return result;
}

bool SharedLibManager::mtimeChanged(const struct timespec &known,
                                    const struct stat &st)
{
    const struct timespec current = mtimeOf(st);
    if (current.tv_sec != known.tv_sec)
        return current.tv_sec > known.tv_sec;
#if defined __linux__ || defined __HAIKU__
    return current.tv_nsec > known.tv_nsec;
#else
    (void)known;
    return false;
#endif
}

void SharedLibManager::enableDevHotReload(
    const std::vector<std::string> &soDirs,
    double debounceSeconds)
{
    bool expected = false;
    if (!devHotReloadEnabled_.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel))
    {
        LOG_WARN << "hot reload: already enabled, ignoring the new call";
        return;
    }
    soDirs_ = soDirs;
    if (debounceSeconds < 0.05)
        debounceSeconds = 0.05;
    if (debounceSeconds > 5.0)
        debounceSeconds = 5.0;
    debounceSeconds_ = debounceSeconds;
    workingThread_.getLoop()->runInLoop(
        [this]() { setupHotReloadOnLoop(); });
}

void SharedLibManager::setupHotReloadOnLoop()
{
    for (const auto &dir : soDirs_)
        scanSoDir(dir, true);

#if defined(__linux__)
    const int fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd >= 0)
    {
        inotifyFd_ = fd;
        inotifyChannel_ =
            std::make_unique<ultrantor::Channel>(workingThread_.getLoop(), fd);
        inotifyChannel_->setReadCallback(
            [this]() { onInotifyReadable(); });
        const uint32_t mask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE |
                              IN_DELETE | IN_ATTRIB | IN_MODIFY;
        for (const auto &dir : soDirs_)
        {
            const int wd = ::inotify_add_watch(fd, dir.c_str(), mask);
            if (wd < 0)
            {
                LOG_WARN << "hot reload: inotify_add_watch failed for "
                         << dir;
            }
            else
            {
                watchDirs_[wd] = dir;
            }
        }
        inotifyChannel_->enableReading();
        LOG_TRACE << "hot reload: inotify watcher active on "
                  << soDirs_.size() << " directories";
        return;
    }
    LOG_WARN << "hot reload: inotify_init1 failed, falling back to a "
                "500 ms poll";
#endif
    pollTimerId_ = workingThread_.getLoop()->runEvery(
        0.5, [this]() { scanSoDirs(); });
}

void SharedLibManager::teardownHotReloadOnLoop()
{
    auto *loop = workingThread_.getLoop();
    if (pollTimerId_ != 0)
    {
        loop->invalidateTimer(pollTimerId_);
        pollTimerId_ = 0;
    }
    if (debounceTimerId_ != 0)
    {
        loop->invalidateTimer(debounceTimerId_);
        debounceTimerId_ = 0;
    }
    scanScheduled_ = false;
    if (inotifyChannel_)
    {
        inotifyChannel_->disableAll();
        inotifyChannel_->remove();
        inotifyChannel_.reset();
    }
#if defined(__linux__)
    for (const auto &kv : watchDirs_)
        (void)::inotify_rm_watch(inotifyFd_, kv.first);
    watchDirs_.clear();
#endif
    if (inotifyFd_ >= 0)
    {
        ::close(inotifyFd_);
        inotifyFd_ = -1;
    }
}

void SharedLibManager::onInotifyReadable()
{
#if defined(__linux__)
    char buffer[8192];
    bool sawEvent = false;
    while (true)
    {
        const ssize_t count = ::read(inotifyFd_, buffer, sizeof(buffer));
        if (count < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            LOG_WARN << "hot reload: inotify read failed";
            break;
        }
        if (count == 0)
            break;
        sawEvent = true;
        const char *cursor = buffer;
        const char *end = buffer + count;
        while (cursor + sizeof(struct inotify_event) <= end)
        {
            const auto *event =
                reinterpret_cast<const struct inotify_event *>(cursor);
            if (event->wd == -1 ||
                (event->mask & IN_Q_OVERFLOW) != 0)
            {
                for (const auto &dir : soDirs_)
                    dirtyDirs_.insert(dir);
                cursor += sizeof(struct inotify_event) + event->len;
                continue;
            }
            const auto it = watchDirs_.find(event->wd);
            if (it != watchDirs_.end())
            {
                std::string dir = it->second;
                if (event->len == 0 || isSoFile(event->name))
                    dirtyDirs_.insert(dir);
            }
            cursor += sizeof(struct inotify_event) + event->len;
        }
        if (static_cast<size_t>(count) < sizeof(buffer))
            break;
    }
    if (sawEvent)
        scheduleScan();
#endif
}

void SharedLibManager::scheduleScan()
{
    if (scanScheduled_)
        return;
    scanScheduled_ = true;
    debounceTimerId_ = workingThread_.getLoop()->runAfter(
        debounceSeconds_,
        [this]() {
            scanScheduled_ = false;
            debounceTimerId_ = 0;
            scanSoDirs();
        });
}

void SharedLibManager::scanSoDirs()
{
    std::vector<std::string> dirs;
    if (!dirtyDirs_.empty())
    {
        dirs.assign(dirtyDirs_.begin(), dirtyDirs_.end());
        dirtyDirs_.clear();
    }
    else
    {
        dirs = soDirs_;
    }
    for (const auto &dir : dirs)
        scanSoDir(dir, false);
}

void SharedLibManager::scanSoDir(const std::string &dir, bool baselineOnly)
{
    std::unordered_set<std::string> seen;
    forEachFileIn(dir,
                  [this, &seen, baselineOnly](const std::string &filename,
                                              const struct stat &st) {
                      if (!isSoFile(filename))
                          return;
                      seen.insert(filename);
                      auto it = soMap_.find(filename);
                      if (it == soMap_.end())
                      {
                          DLStat entry;
                          entry.mTime = mtimeOf(st);
                          if (baselineOnly)
                          {
                              soMap_[filename] = entry;
                              return;
                          }
                          entry.handle = loadLib(filename, nullptr);
                          soMap_[filename] = entry;
                          return;
                      }
                      if (!mtimeChanged(it->second.mTime, st))
                          return;
                      if (baselineOnly)
                      {
                          it->second.mTime = mtimeOf(st);
                          return;
                      }
                      void *oldHandle = it->second.handle;
                      void *newHandle = loadLib(filename, oldHandle);
                      if (newHandle == oldHandle && oldHandle != nullptr)
                      {
                          LOG_WARN << "hot reload: keeping previous "
                                      "library for "
                                   << filename;
                          return;
                      }
                      it->second.handle = newHandle;
                      it->second.mTime = mtimeOf(st);
                  });

    if (baselineOnly)
        return;
    const std::string prefix = dir + "/";
    for (auto it = soMap_.begin(); it != soMap_.end();)
    {
        if (it->first.compare(0, prefix.size(), prefix) == 0 &&
            seen.find(it->first) == seen.end())
        {
            LOG_WARN << "hot reload: file vanished, forgetting without "
                        "dlclose: "
                     << it->first;
            it = soMap_.erase(it);
        }
        else
        {
            ++it;
        }
    }
}
