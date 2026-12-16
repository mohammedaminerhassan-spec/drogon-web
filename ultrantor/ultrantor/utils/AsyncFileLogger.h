#pragma once

#include <ultrantor/utils/NonCopyable.h>
#include <ultrantor/utils/Date.h>
#include <ultrantor/exports.h>
#include <thread>
#include <mutex>
#include <string>
#include <condition_variable>
#include <sstream>
#include <memory>
#include <queue>
#include <vector>
#include <atomic>
#include <deque>

namespace ultrantor
{
using StringPtr = std::shared_ptr<std::string>;
using StringPtrQueue = std::queue<StringPtr>;
class ULTRANTOR_EXPORT AsyncFileLogger : NonCopyable
{
  public:
    void output(const char *msg, const uint64_t len);
    void flush();
    void startLogging();
    void setFileSizeLimit(uint64_t limit)
    {
        sizeLimit_ = limit;
    }
    void setMaxFiles(size_t maxFiles)
    {
        maxFiles_ = maxFiles;
    }
    void setSwitchOnLimitOnly(bool flag = true)
    {
        switchOnLimitOnly_ = flag;
    }
    void setSyncOnFlush(bool flag = true)
    {
        syncOnFlush_ = flag;
    }
    void setQueueSizeLimit(uint64_t bytes)
    {
        queueSizeLimit_ = bytes;
    }
    uint64_t droppedBytes() const
    {
        return droppedBytes_.load(std::memory_order_relaxed);
    }
    uint64_t queuedBytes() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return queuedBytes_;
    }
    void setFileName(const std::string &baseName,
                     const std::string &extName = ".log",
                     const std::string &path = "./")
    {
        fileBaseName_ = baseName;
        extName[0] == '.' ? fileExtName_ = extName
                          : fileExtName_ = std::string(".") + extName;
        filePath_ = path;
        if (filePath_.length() == 0)
            filePath_ = "./";
        if (filePath_[filePath_.length() - 1] != '/')
            filePath_ = filePath_ + "/";
    }
    ~AsyncFileLogger();
    AsyncFileLogger();

  protected:
    mutable std::mutex mutex_;
    std::condition_variable cond_;
    StringPtr logBufferPtr_;
    StringPtr nextBufferPtr_;
    StringPtrQueue writeBuffers_;
    StringPtrQueue tmpBuffers_;
    std::deque<StringPtr> freeBuffers_;
    uint64_t queuedBytes_{0};
    std::atomic<uint64_t> droppedBytes_{0};
    void writeLogToFile(const std::vector<StringPtr> &bufs);
    std::unique_ptr<std::thread> threadPtr_;
    std::atomic<bool> stopFlag_{false};
    void logThreadFunc();
    std::string filePath_{"./"};
    std::string fileBaseName_{"ultrantor"};
    std::string fileExtName_{".log"};
    uint64_t sizeLimit_{20 * 1024 * 1024};
    bool switchOnLimitOnly_{false};
    bool syncOnFlush_{false};
    uint64_t queueSizeLimit_{100ull * 1024 * 1024};
    size_t maxFiles_{0};

    class LoggerFile : NonCopyable
    {
      public:
        LoggerFile(const std::string &filePath,
                   const std::string &fileBaseName,
                   const std::string &fileExtName,
                   bool switchOnLimitOnly = false,
                   size_t maxFiles = 0,
                   bool syncOnFlush = false);
        ~LoggerFile();
        void writeLog(const StringPtr buf);
        void writeBatch(const std::vector<StringPtr> &bufs);
        void open();
        void switchLog(bool openNewOne);
        uint64_t getLength();
        explicit operator bool() const
        {
#if !defined(_WIN32) || defined(__MINGW32__)
            return fd_ >= 0;
#else
            return fp_ != nullptr;
#endif
        }
        void flush();

      protected:
        void initFilenameQueue();
        void deleteOldFiles();
        void closeFile();

        FILE *fp_{nullptr};
        int fd_{-1};
        uint64_t fileSize_{0};
        bool syncOnFlush_{false};
        Date creationDate_;
        std::string fileFullName_;
        std::string filePath_;
        std::string fileBaseName_;
        std::string fileExtName_;
        static uint64_t fileSeq_;
        bool switchOnLimitOnly_{false};
        size_t maxFiles_{0};
        std::deque<std::string> filenameQueue_;
    };
    std::unique_ptr<LoggerFile> loggerFilePtr_;

    uint64_t lostCounter_{0};
    void swapBuffer();
    // Caller must hold mutex_. Retains buf as the next log buffer or
    // in the free list only while total retained capacity stays
    // within the cap defined in the .cc file; returns whether kept.
    bool recycleBufferLocked(const StringPtr &buf);
};

}
