#pragma once

#include <ultrantor/net/EventLoopThread.h>
#include <ultrantor/utils/NonCopyable.h>

#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <sys/stat.h>

namespace ultrantor
{
class Channel;
}

namespace drogon
{
class SharedLibManager : public ultrantor::NonCopyable
{
  public:
    SharedLibManager(const std::vector<std::string> &libPaths,
                     const std::string &outputPath);
    ~SharedLibManager();
    void enableDevHotReload(const std::vector<std::string> &soDirs,
                            double debounceSeconds = 0.5);

    bool devHotReloadEnabled() const
    {
        return devHotReloadEnabled_.load(std::memory_order_relaxed);
    }

  private:
    void managerLibs();
    std::vector<std::string> libPaths_;
    std::string outputPath_;

    struct DLStat
    {
        void *handle{nullptr};
        struct timespec mTime = {0, 0};
    };

    std::unordered_map<std::string, DLStat> dlMap_;
    // Hot-reload retirements: handles of superseded .so files that are
    // deliberately never dlclose'd (in-flight view code may still reference
    // them). Leaked until process exit by design.
    std::vector<void *> retiredHandles_;
    void *compileAndLoadLib(const std::string &sourceFile, void *oldHld);
    void *loadLib(const std::string &soFile, void *oldHld);
    bool shouldCompileLib(const std::string &soFile,
                          const struct stat &sourceStat);
    ultrantor::TimerId timeId_;
    ultrantor::EventLoopThread workingThread_;
    std::atomic<bool> devHotReloadEnabled_{false};
    std::vector<std::string> soDirs_;
    double debounceSeconds_{0.5};
    int inotifyFd_{-1};
    std::unique_ptr<ultrantor::Channel> inotifyChannel_;
    std::unordered_map<int, std::string> watchDirs_;
    std::unordered_map<std::string, DLStat> soMap_;
    std::unordered_set<std::string> dirtyDirs_;
    bool scanScheduled_{false};
    ultrantor::TimerId debounceTimerId_{0};
    ultrantor::TimerId pollTimerId_{0};
    uint64_t reloadCounter_{0};

    void setupHotReloadOnLoop();
    void teardownHotReloadOnLoop();
    void onInotifyReadable();
    void scheduleScan();
    void scanSoDirs();
    void scanSoDir(const std::string &dir, bool baselineOnly);
    static bool isSoFile(const std::string &filename);
    static bool mtimeChanged(const struct timespec &known,
                             const struct stat &st);
    static struct timespec mtimeOf(const struct stat &st);
};
}
