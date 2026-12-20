#include <ultrantor/utils/AsyncFileLogger.h>
#include <ultrantor/utils/Utilities.h>
#if !defined(_WIN32) || defined(__MINGW32__)
#include <unistd.h>
#include <fcntl.h>
#include <sys/uio.h>
#include <dirent.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#else
#include <windows.h>
#endif
#include <string.h>
#include <algorithm>
#include <iostream>
#include <functional>
#include <chrono>

namespace ultrantor
{
static constexpr std::chrono::seconds kLogFlushTimeout{1};
static constexpr size_t kMemBufferSize{4 * 1024 * 1024};
static constexpr size_t kInitialBufferSize{64 * 1024};
static constexpr size_t kFreeBufferCap{4};
static constexpr size_t kMaxRetainedFreeBytes{4 * 1024 * 1024};
extern const char *strerror_tl(int savedErrno);
}

using namespace ultrantor;

AsyncFileLogger::AsyncFileLogger()
    : logBufferPtr_(new std::string), nextBufferPtr_(new std::string)
{
    logBufferPtr_->reserve(kInitialBufferSize);
    nextBufferPtr_->reserve(kInitialBufferSize);
}

AsyncFileLogger::~AsyncFileLogger()
{
    stopFlag_ = true;
    if (threadPtr_)
    {
        cond_.notify_all();
        threadPtr_->join();
    }
    {
        std::lock_guard<std::mutex> guard_(mutex_);
        if (logBufferPtr_->length() > 0)
        {
            queuedBytes_ += logBufferPtr_->length();
            writeBuffers_.push(logBufferPtr_);
        }
        std::vector<StringPtr> batch;
        while (!writeBuffers_.empty())
        {
            batch.push_back(std::move(writeBuffers_.front()));
            writeBuffers_.pop();
        }
        if (!batch.empty())
        {
            writeLogToFile(batch);
        }
    }
}

void AsyncFileLogger::output(const char *msg, const uint64_t len)
{
    std::lock_guard<std::mutex> guard_(mutex_);
    if (len > kMemBufferSize)
    {
        ++lostCounter_;
        droppedBytes_.fetch_add(len, std::memory_order_relaxed);
        return;
    }
    if (!logBufferPtr_)
    {
        logBufferPtr_ = std::make_shared<std::string>();
        logBufferPtr_->reserve(kInitialBufferSize);
    }
    if (logBufferPtr_->capacity() - logBufferPtr_->length() < len)
    {
        swapBuffer();
        cond_.notify_one();
    }
    if (writeBuffers_.size() > 25)
    {
        ++lostCounter_;
        droppedBytes_.fetch_add(len, std::memory_order_relaxed);
        return;
    }

    if (lostCounter_ > 0)
    {
        char logErr[128];
        auto strlen =
            snprintf(logErr,
                     sizeof(logErr),
                     "%llu log information is lost\n",
                     static_cast<long long unsigned int>(lostCounter_));
        lostCounter_ = 0;
        logBufferPtr_->append(logErr, strlen);
    }
    logBufferPtr_->append(msg, len);
}

void AsyncFileLogger::flush()
{
    std::lock_guard<std::mutex> guard_(mutex_);
    if (logBufferPtr_->length() > 0)
    {
        swapBuffer();
        cond_.notify_one();
    }
}

void AsyncFileLogger::writeLogToFile(const std::vector<StringPtr> &bufs)
{
    if (bufs.empty())
    {
        return;
    }
    if (!loggerFilePtr_)
    {
        loggerFilePtr_ =
            std::unique_ptr<LoggerFile>(new LoggerFile(filePath_,
                                                       fileBaseName_,
                                                       fileExtName_,
                                                       switchOnLimitOnly_,
                                                       maxFiles_,
                                                       syncOnFlush_));
    }
    loggerFilePtr_->writeBatch(bufs);
    if (loggerFilePtr_->getLength() > sizeLimit_)
    {
        loggerFilePtr_->switchLog(true);
    }
}

void AsyncFileLogger::logThreadFunc()
{
#ifdef __linux__
    prctl(PR_SET_NAME, "AsyncFileLogger");
#endif
    std::vector<StringPtr> batch;
    while (!stopFlag_)
    {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            while (writeBuffers_.size() == 0 && !stopFlag_)
            {
                if (cond_.wait_for(lock, kLogFlushTimeout) ==
                    std::cv_status::timeout)
                {
                    if (logBufferPtr_->length() > 0)
                    {
                        swapBuffer();
                    }
                    break;
                }
            }
            tmpBuffers_.swap(writeBuffers_);
            queuedBytes_ = 0;
        }

        batch.clear();
        batch.reserve(tmpBuffers_.size());
        while (!tmpBuffers_.empty())
        {
            batch.push_back(std::move(tmpBuffers_.front()));
            tmpBuffers_.pop();
        }
        writeLogToFile(batch);
        if (!batch.empty())
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto &buf : batch)
            {
                buf->clear();
                (void)recycleBufferLocked(buf);
            }
        }
        if (loggerFilePtr_)
            loggerFilePtr_->flush();
    }
}

void AsyncFileLogger::startLogging()
{
    if (threadPtr_ && threadPtr_->joinable())
    {
        std::cerr << "AsyncFileLogger::startLogging: logging thread already "
                     "running; ignoring duplicate start"
                  << std::endl;
        return;
    }
    threadPtr_ = std::unique_ptr<std::thread>(
        new std::thread(std::bind(&AsyncFileLogger::logThreadFunc, this)));
}

AsyncFileLogger::LoggerFile::LoggerFile(const std::string &filePath,
                                        const std::string &fileBaseName,
                                        const std::string &fileExtName,
                                        bool switchOnLimitOnly,
                                        size_t maxFiles,
                                        bool syncOnFlush)
    : syncOnFlush_(syncOnFlush), creationDate_(Date::date()),
      filePath_(filePath),
      fileBaseName_(fileBaseName),
      fileExtName_(fileExtName),
      switchOnLimitOnly_(switchOnLimitOnly),
      maxFiles_(maxFiles)
{
    open();

    if (maxFiles_ > 0)
    {
        initFilenameQueue();
    }
}
void AsyncFileLogger::LoggerFile::closeFile()
{
#if !defined(_WIN32) || defined(__MINGW32__)
    if (fd_ >= 0)
    {
        ::close(fd_);
        fd_ = -1;
    }
    fileSize_ = 0;
#else
    if (fp_)
    {
        fclose(fp_);
        fp_ = nullptr;
    }
#endif
}

void AsyncFileLogger::LoggerFile::open()
{
    fileFullName_ = filePath_ + fileBaseName_ + fileExtName_;
#if !defined(_WIN32) || defined(__MINGW32__)
    fd_ = ::open(fileFullName_.c_str(),
                 O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
                 0644);
    if (fd_ < 0)
    {
        std::cout << strerror_tl(errno) << std::endl;
        fileSize_ = 0;
    }
    else
    {
        struct stat st {};
        fileSize_ = (::fstat(fd_, &st) == 0)
                        ? static_cast<uint64_t>(st.st_size)
                        : 0;
    }
#else
    auto wFullName{utils::toNativePath(fileFullName_)};
    fp_ = _wfsopen(wFullName.c_str(), L"a+", _SH_DENYWR);
    if (fp_ == nullptr)
    {
        std::cout << strerror_tl(errno) << std::endl;
    }
#endif
}

std::atomic<uint64_t> AsyncFileLogger::LoggerFile::fileSeq_{0};
void AsyncFileLogger::LoggerFile::writeLog(const StringPtr buf)
{
#if !defined(_WIN32) || defined(__MINGW32__)
    if (fd_ >= 0)
    {
        size_t off = 0;
        while (off < buf->length())
        {
            auto n = ::write(fd_, buf->data() + off, buf->length() - off);
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                break;
            }
            off += static_cast<size_t>(n);
            fileSize_ += static_cast<uint64_t>(n);
        }
    }
#else
    if (fp_)
    {
        fwrite(buf->c_str(), 1, buf->length(), fp_);
    }
#endif
}

void AsyncFileLogger::LoggerFile::writeBatch(
    const std::vector<StringPtr> &bufs)
{
#if !defined(_WIN32) || defined(__MINGW32__)
    if (fd_ < 0)
    {
        return;
    }
    size_t bufIdx = 0;
    size_t bufOff = 0;
    while (bufIdx < bufs.size())
    {
        if (bufs[bufIdx]->empty())
        {
            ++bufIdx;
            continue;
        }
        struct iovec iov[256];
        size_t cnt = 0;
        for (size_t i = bufIdx; i < bufs.size() && cnt < 256; ++i)
        {
            const std::string &s = *bufs[i];
            size_t start = (i == bufIdx) ? bufOff : 0;
            if (start >= s.size())
            {
                continue;
            }
            iov[cnt].iov_base = const_cast<char *>(s.data() + start);
            iov[cnt].iov_len = s.size() - start;
            ++cnt;
        }
        if (cnt == 0)
        {
            break;
        }
        auto n = ::writev(fd_, iov, static_cast<int>(cnt));
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        fileSize_ += static_cast<uint64_t>(n);
        while (n > 0 && bufIdx < bufs.size())
        {
            size_t avail = bufs[bufIdx]->size() - bufOff;
            if (static_cast<size_t>(n) < avail)
            {
                bufOff += static_cast<size_t>(n);
                n = 0;
            }
            else
            {
                n -= static_cast<ssize_t>(avail);
                ++bufIdx;
                bufOff = 0;
            }
        }
    }
#else
    for (const auto &buf : bufs)
    {
        writeLog(buf);
    }
#endif
}

void AsyncFileLogger::LoggerFile::flush()
{
#if !defined(_WIN32) || defined(__MINGW32__)
    if (syncOnFlush_ && fd_ >= 0)
    {
        int r;
        do
        {
            r = ::fdatasync(fd_);
        } while (r != 0 && errno == EINTR);
    }
#else
    if (fp_)
    {
        fflush(fp_);
    }
#endif
}

uint64_t AsyncFileLogger::LoggerFile::getLength()
{
#if !defined(_WIN32) || defined(__MINGW32__)
    return fileSize_;
#else
    if (fp_)
        return ftell(fp_);
    return 0;
#endif
}
void AsyncFileLogger::LoggerFile::switchLog(bool openNewOne)
{
#if !defined(_WIN32) || defined(__MINGW32__)
    if (fd_ >= 0)
#else
    if (fp_)
#endif
    {
        closeFile();

        char seq[12];
        const uint64_t currentSeq =
            fileSeq_.fetch_add(1, std::memory_order_relaxed);
        snprintf(seq,
                 sizeof(seq),
                 ".%06llu",
                 static_cast<long long unsigned int>(currentSeq % 1000000));
        std::string newName =
            filePath_ + fileBaseName_ + "." +
            creationDate_.toCustomFormattedString("%y%m%d-%H%M%S") +
            std::string(seq) + fileExtName_;
#if !defined(_WIN32) || defined(__MINGW32__)
        rename(fileFullName_.c_str(), newName.c_str());
#else
        auto wFullName{utils::toNativePath(fileFullName_)};
        auto wNewName{utils::toNativePath(newName)};
        _wrename(wFullName.c_str(), wNewName.c_str());
#endif
        if (maxFiles_ > 0)
        {
            filenameQueue_.push_back(newName);
            if (filenameQueue_.size() > maxFiles_)
            {
                deleteOldFiles();
            }
        }
        if (openNewOne)
            open();
    }
}

AsyncFileLogger::LoggerFile::~LoggerFile()
{
    if (!switchOnLimitOnly_)
        switchLog(false);
    closeFile();
}

void AsyncFileLogger::LoggerFile::initFilenameQueue()
{
    if (maxFiles_ <= 0)
    {
        return;
    }
#if !defined(_WIN32) || defined(__MINGW32__)
    DIR *dp;
    struct dirent *dirp;
    struct stat st;

    if ((dp = opendir(filePath_.c_str())) == nullptr)
    {
        fprintf(stderr,
                "Can't open dir %s: %s\n",
                filePath_.c_str(),
                strerror_tl(errno));
        return;
    }

    while ((dirp = readdir(dp)) != nullptr)
    {
        std::string name = dirp->d_name;
        if (name.size() != fileBaseName_.size() + 21 + fileExtName_.size() ||
            name.compare(0, fileBaseName_.size(), fileBaseName_) != 0 ||
            name.compare(name.size() - fileExtName_.size(),
                         fileExtName_.size(),
                         fileExtName_) != 0)
        {
            continue;
        }
        std::string fullname = filePath_ + name;
        if (stat(fullname.c_str(), &st) == -1)
        {
            fprintf(stderr,
                    "Can't stat file %s: %s\n",
                    fullname.c_str(),
                    strerror_tl(errno));
            continue;
        }
        if (!S_ISREG(st.st_mode))
        {
            continue;
        }
        filenameQueue_.push_back(fullname);
        std::push_heap(filenameQueue_.begin(),
                       filenameQueue_.end(),
                       std::greater<>());
        if (filenameQueue_.size() > maxFiles_)
        {
            std::pop_heap(filenameQueue_.begin(),
                          filenameQueue_.end(),
                          std::greater<>());
            auto fileToRemove = std::move(filenameQueue_.back());
            filenameQueue_.pop_back();
            remove(fileToRemove.c_str());
        }
    }
    closedir(dp);
#else
    // Windows: enumerate pre-existing rotated files so maxFiles_ cleanup
    // also covers files left behind by previous runs (the POSIX branch
    // scans with opendir/readdir; mirror it with FindFirstFileW).
    WIN32_FIND_DATAW findData{};
    const std::wstring pattern =
        utils::toNativePath(filePath_ + fileBaseName_ + "*");
    const HANDLE hFind = ::FindFirstFileW(pattern.c_str(), &findData);
    if (hFind == INVALID_HANDLE_VALUE)
    {
        fprintf(stderr,
                "Can't open dir %s: error %lu\n",
                filePath_.c_str(),
                static_cast<unsigned long>(::GetLastError()));
        return;
    }
    do
    {
        if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            continue;
        }
        const std::string name = utils::fromNativePath(findData.cFileName);
        if (name.size() != fileBaseName_.size() + 21 + fileExtName_.size() ||
            name.compare(0, fileBaseName_.size(), fileBaseName_) != 0 ||
            name.compare(name.size() - fileExtName_.size(),
                         fileExtName_.size(),
                         fileExtName_) != 0)
        {
            continue;
        }
        const std::string fullname = filePath_ + name;
        filenameQueue_.push_back(fullname);
        std::push_heap(filenameQueue_.begin(),
                       filenameQueue_.end(),
                       std::greater<>());
        if (filenameQueue_.size() > maxFiles_)
        {
            std::pop_heap(filenameQueue_.begin(),
                          filenameQueue_.end(),
                          std::greater<>());
            auto fileToRemove = std::move(filenameQueue_.back());
            filenameQueue_.pop_back();
            const auto wName = utils::toNativePath(fileToRemove);
            ::_wremove(wName.c_str());
        }
    } while (::FindNextFileW(hFind, &findData));
    ::FindClose(hFind);
#endif

    std::sort(filenameQueue_.begin(), filenameQueue_.end(), std::less<>());
}

void AsyncFileLogger::LoggerFile::deleteOldFiles()
{
    while (filenameQueue_.size() > maxFiles_)
    {
        std::string filename = std::move(filenameQueue_.front());
        filenameQueue_.pop_front();

#if !defined(_WIN32) || defined(__MINGW32__)
        int r = remove(filename.c_str());
#else
        auto wName{utils::toNativePath(filename)};
        int r = _wremove(wName.c_str());
#endif
        if (r != 0)
        {
            fprintf(stderr,
                    "Failed to remove file %s: %s\n",
                    filename.c_str(),
                    strerror_tl(errno));
        }
    }
}

bool AsyncFileLogger::recycleBufferLocked(const StringPtr &buf)
{
    if (!nextBufferPtr_)
    {
        nextBufferPtr_ = buf;
        return true;
    }
    if (freeBuffers_.size() >= kFreeBufferCap)
        return false;
    size_t retained = nextBufferPtr_->capacity();
    for (const auto &freeBuf : freeBuffers_)
        retained += freeBuf->capacity();
    if (retained + buf->capacity() > kMaxRetainedFreeBytes)
        return false;
    freeBuffers_.push_back(buf);
    return true;
}

void AsyncFileLogger::swapBuffer()
{
    queuedBytes_ += logBufferPtr_->length();
    writeBuffers_.push(logBufferPtr_);
    while (queuedBytes_ > queueSizeLimit_ && !writeBuffers_.empty())
    {
        auto dropped = writeBuffers_.front();
        writeBuffers_.pop();
        queuedBytes_ -= dropped->length();
        droppedBytes_.fetch_add(dropped->length(),
                                std::memory_order_relaxed);
        dropped->clear();
        (void)recycleBufferLocked(dropped);
    }
    if (nextBufferPtr_)
    {
        logBufferPtr_ = nextBufferPtr_;
        nextBufferPtr_.reset();
        logBufferPtr_->clear();
    }
    else if (!freeBuffers_.empty())
    {
        logBufferPtr_ = freeBuffers_.front();
        freeBuffers_.pop_front();
        logBufferPtr_->clear();
    }
    else
    {
        logBufferPtr_ = std::make_shared<std::string>();
        logBufferPtr_->reserve(kInitialBufferSize);
    }
}
