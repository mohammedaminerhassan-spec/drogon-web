#include "CacheFile.h"
#include <ultrantor/utils/Logger.h>
#ifdef _WIN32
#include <mman.h>
#include <drogon/utils/Utilities.h>
#else
#include <unistd.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <cstdlib>
#include <vector>
#endif

using namespace drogon;

CacheFile::CacheFile(const std::string &path, bool autoDelete)
    : autoDelete_(autoDelete), path_(path)
{
#if defined(_WIN32) && defined(_MSC_VER)
    auto wPath{drogon::utils::toNativePath(path)};
    if (_wfopen_s(&file_, wPath.c_str(), L"wb+") != 0)
    {
        file_ = nullptr;
    }
#elif defined(_WIN32)
    file_ = fopen(path_.data(), "wb+");
#else
    std::string tmpl = path_ + ".XXXXXX";
    std::vector<char> tmplBuf(tmpl.begin(), tmpl.end());
    tmplBuf.push_back('\0');
    int fd = mkostemp(tmplBuf.data(), O_CLOEXEC);
    if (fd >= 0)
    {
        path_.assign(tmplBuf.data());
        file_ = fdopen(fd, "wb+");
        if (!file_)
        {
            close(fd);
            unlink(path_.data());
        }
    }
#endif
    if (!file_)
        LOG_SYSERR << "CacheFile create:";
}

CacheFile::~CacheFile()
{
    if (data_ && dataLength_ > 0)
    {
        munmap(data_, dataLength_);
    }
    if (autoDelete_ && file_)
    {
        fclose(file_);
#if defined(_WIN32) && !defined(__MINGW32__)
        auto wPath{drogon::utils::toNativePath(path_)};
        _wunlink(wPath.c_str());
#else
        unlink(path_.data());
#endif
    }
    else if (file_)
    {
        fclose(file_);
    }
}

bool CacheFile::append(const char *data, size_t length)
{
    if (!file_)
    {
        LOG_SYSERR << "CacheFile append on invalid file";
        return false;
    }
    if (length == 0)
    {
        return true;
    }
    if (!data)
    {
        return false;
    }
    // Appending after data() mapped the file invalidates the cached
    // mapping length; drop it so the next data() remaps freshly.
    // Buffering is left to stdio: flushing happens in data() (before
    // mmap) and in the destructor (fclose), not per append.
    if (data_)
    {
        if (dataLength_ > 0)
            munmap(data_, dataLength_);
        data_ = nullptr;
        dataLength_ = 0;
    }
    if (fwrite(data, 1, length, file_) != length)
    {
        LOG_SYSERR << "CacheFile append:";
        return false;
    }
    return true;
}

size_t CacheFile::length()
{
    if (file_)
#ifdef _WIN32
        return _ftelli64(file_);
#else
        return ftell(file_);
#endif
    return 0;
}

char *CacheFile::data()
{
    if (!file_)
        return nullptr;
    if (!data_)
    {
        dataFailed_ = false;
        if (fflush(file_) != 0)
        {
            dataFailed_ = true;
            LOG_SYSERR << "CacheFile flush before mmap:";
            return nullptr;
        }
#ifdef _WIN32
        auto fd = _fileno(file_);
#else
        auto fd = fileno(file_);
        if (fsync(fd) != 0)
        {
            dataFailed_ = true;
            LOG_SYSERR << "CacheFile fsync before mmap:";
            return nullptr;
        }
#endif
#ifdef _WIN32
        auto rawLen = _ftelli64(file_);
#else
        auto rawLen = ftell(file_);
#endif
        if (rawLen < 0)
        {
            dataFailed_ = true;
            LOG_SYSERR << "CacheFile ftell:";
            return nullptr;
        }
        dataLength_ = static_cast<size_t>(rawLen);
        if (dataLength_ == 0)
        {
            // Zero-length file: an empty view, not a failure. The
            // sentinel pointer is never munmapped (length is 0).
            data_ = const_cast<char *>("");
            return data_;
        }
        data_ = static_cast<char *>(
            mmap(nullptr, dataLength_, PROT_READ, MAP_SHARED, fd, 0));
        if (data_ == MAP_FAILED)
        {
            data_ = nullptr;
            dataFailed_ = dataLength_ > 0;
            LOG_SYSERR << "CacheFile mmap:";
        }
    }
    return data_;
}
