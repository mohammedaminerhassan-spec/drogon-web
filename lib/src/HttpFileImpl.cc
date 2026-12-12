#include "HttpFileImpl.h"
#include "HttpAppFrameworkImpl.h"
#include <drogon/MultiPart.h>
#include <drogon/utils/Utilities.h>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <algorithm>
#include <filesystem>
#include <fcntl.h>
#include <unistd.h>

using namespace drogon;

namespace
{
bool hasNulOrControl(std::string_view value)
{
    for (const unsigned char c : value)
    {
        if (c < 0x20 || c == 0x7f)
        {
            return true;
        }
    }
    return false;
}
}

int HttpFileImpl::save() const noexcept
{
    return save(HttpAppFrameworkImpl::instance().getUploadPath());
}

int HttpFileImpl::save(const std::string &path) const noexcept
{
    assert(!path.empty());
    if (fileName_.empty() || hasNulOrControl(fileName_))
        return -1;
    std::filesystem::path fsUploadDir(utils::toNativePath(path));

    std::error_code ec;
    if (fsUploadDir.is_absolute())
    {
    }
    else if ((!fsUploadDir.has_parent_path() ||
              (fsUploadDir.begin()->string() != "." &&
               fsUploadDir.begin()->string() != "..")))
    {
        fsUploadDir = utils::toNativePath(
                          HttpAppFrameworkImpl::instance().getUploadPath()) /
                      fsUploadDir;
    }
    else
    {
        auto curPath = std::filesystem::current_path(ec);
        if (ec)
        {
            LOG_ERROR << "Failed to get current path: " << ec.message();
            return -1;
        }
        fsUploadDir = curPath / fsUploadDir;
    }

    fsUploadDir = std::filesystem::weakly_canonical(fsUploadDir, ec);
    if (ec)
    {
        LOG_ERROR << "Failed to canonicalize upload directory: "
                  << ec.message();
        return -1;
    }

    const bool directoryExists = std::filesystem::exists(fsUploadDir, ec);
    if (ec)
    {
        LOG_ERROR << "Failed to check upload directory: " << ec.message();
        return -1;
    }

    if (!directoryExists)
    {
        LOG_TRACE << "create path:" << fsUploadDir;
        std::filesystem::create_directories(fsUploadDir, ec);
        if (ec)
        {
            LOG_ERROR << "Failed to create upload directory: " << ec.message();
            return -1;
        }
    }

    std::filesystem::path fsSaveToPath = std::filesystem::weakly_canonical(
        fsUploadDir / utils::toNativePath(fileName_), ec);
    if (ec)
    {
        LOG_ERROR << "Failed to canonicalize save path: " << ec.message();
        return -1;
    }
    LOG_TRACE << "save to path:" << fsSaveToPath;
    if (std::mismatch(fsUploadDir.begin(),
                      fsUploadDir.end(),
                      fsSaveToPath.begin(),
                      fsSaveToPath.end())
            .first != fsUploadDir.end())
    {
        LOG_ERROR
            << "Attempt writing outside of upload directory detected. Path: "
            << fileName_;
        return -1;
    }

    return saveTo(fsSaveToPath);
}

int HttpFileImpl::saveAs(const std::string &fileName) const noexcept
{
    assert(!fileName.empty());
    if (fileName.empty() || hasNulOrControl(fileName))
    {
        return -1;
    }
    std::error_code ec;
    const std::filesystem::path fsUploadPath = std::filesystem::weakly_canonical(
        utils::toNativePath(HttpAppFrameworkImpl::instance().getUploadPath()),
        ec);
    if (ec)
    {
        LOG_ERROR << "Failed to canonicalize upload directory: "
                  << ec.message();
        return -1;
    }
    std::filesystem::path fsFileName(utils::toNativePath(fileName));
    if (!fsFileName.is_absolute())
    {
        fsFileName = fsUploadPath / fsFileName;
    }
    fsFileName = std::filesystem::weakly_canonical(fsFileName, ec);
    if (ec)
    {
        LOG_ERROR << "Failed to canonicalize save path: " << ec.message();
        return -1;
    }
    LOG_TRACE << "save to path:" << fsFileName;
    if (fsFileName == fsUploadPath ||
        std::mismatch(fsUploadPath.begin(),
                      fsUploadPath.end(),
                      fsFileName.begin(),
                      fsFileName.end())
                .first != fsUploadPath.end())
    {
        LOG_ERROR << "Attempt writing outside of upload directory detected. "
                     "Path: "
                  << fileName;
        return -1;
    }
    if (fsFileName.has_parent_path())
    {
        LOG_TRACE << "create path:" << fsFileName.parent_path();
        std::filesystem::create_directories(fsFileName.parent_path(), ec);
        if (ec)
        {
            LOG_ERROR << "Failed to create directory: " << ec.message();
            return -1;
        }
    }
    return saveTo(fsFileName);
}

int HttpFileImpl::saveTo(
    const std::filesystem::path &pathAndFileName) const noexcept
{
    LOG_TRACE << "save uploaded file:" << pathAndFileName;
    const auto nativePath = utils::toNativePath(pathAndFileName.native());
    if (hasNulOrControl(nativePath))
    {
        LOG_ERROR << "save failed: control character in path";
        return -1;
    }
    const std::filesystem::path fsPath{nativePath};
    const auto leaf = fsPath.filename();
    if (leaf.empty())
    {
        LOG_ERROR << "save failed: no file name in path";
        return -1;
    }
    constexpr int kOpenFlags =
        O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC;
    int fd = -1;
    // Keep the parent dirfd alive for the whole call: on any failure
    // after the leaf has been created/truncated by this call, the
    // partial file is unlinked through it (N7) so it cannot masquerade
    // as a complete upload. AT_FDCWD covers the bare-filename case.
    int dirFd = AT_FDCWD;
    const auto parent = fsPath.parent_path();
    if (!parent.empty())
    {
        dirFd =
            ::open(parent.native().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dirFd < 0)
        {
            LOG_ERROR << "save failed: " << std::strerror(errno);
            return -1;
        }
    }
    fd = ::openat(dirFd, leaf.native().c_str(), kOpenFlags, 0600);
    if (fd < 0)
    {
        const int openErrno = errno;
        if (dirFd != AT_FDCWD)
        {
            ::close(dirFd);
        }
        LOG_ERROR << "save failed: " << std::strerror(openErrno);
        return -1;
    }
    // N7: from here on this call created or truncated (O_TRUNC) the
    // leaf. If it pre-existed, its old contents are already gone, so
    // unlinking on failure matches "no partial corrupt file" semantics
    // instead of leaving a truncated husk under the upload name.
    const auto unlinkLeaf = [&dirFd, &leaf]() {
        if (::unlinkat(dirFd, leaf.native().c_str(), 0) != 0)
        {
            LOG_ERROR << "save failed: could not remove partial file: "
                      << std::strerror(errno);
        }
    };
    size_t offset = 0;
    while (offset < fileContent_.size())
    {
        const ssize_t written =
            ::write(fd, fileContent_.data() + offset,
                    fileContent_.size() - offset);
        if (written < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            LOG_ERROR << "save failed: " << std::strerror(errno);
            ::close(fd);
            unlinkLeaf();
            if (dirFd != AT_FDCWD)
            {
                ::close(dirFd);
            }
            return -1;
        }
        if (written == 0)
        {
            LOG_ERROR << "save failed: short write";
            ::close(fd);
            unlinkLeaf();
            if (dirFd != AT_FDCWD)
            {
                ::close(dirFd);
            }
            return -1;
        }
        offset += static_cast<size_t>(written);
    }
    int result = 0;
    if (::fsync(fd) != 0)
    {
        LOG_ERROR << "save failed: " << std::strerror(errno);
        result = -1;
    }
    if (::close(fd) != 0)
    {
        if (result == 0)
        {
            LOG_ERROR << "save failed: " << std::strerror(errno);
        }
        result = -1;
    }
    if (result != 0)
    {
        unlinkLeaf();
    }
    if (dirFd != AT_FDCWD)
    {
        ::close(dirFd);
    }
    return result;
}

std::string HttpFileImpl::getMd5() const noexcept
{
    return utils::getMd5(fileContent_.data(), fileContent_.size());
}

std::string HttpFileImpl::getSha256() const noexcept
{
    return utils::getSha256(fileContent_.data(), fileContent_.size());
}

std::string HttpFileImpl::getSha3() const noexcept
{
    return utils::getSha3(fileContent_.data(), fileContent_.size());
}

const std::string &HttpFile::getFileName() const noexcept
{
    return implPtr_->getFileName();
}

void HttpFile::setFileName(const std::string &fileName) noexcept
{
    implPtr_->setFileName(fileName);
}

std::string_view HttpFile::getFileExtension() const noexcept
{
    return implPtr_->getFileExtension();
}

FileType HttpFile::getFileType() const noexcept
{
    return implPtr_->getFileType();
}

void HttpFile::setFile(const char *data, size_t length) noexcept
{
    implPtr_->setFile(data, length);
}

int HttpFile::save() const noexcept
{
    return implPtr_->save();
}

int HttpFile::save(const std::string &path) const noexcept
{
    return implPtr_->save(path);
}

int HttpFile::saveAs(const std::string &fileName) const noexcept
{
    return implPtr_->saveAs(fileName);
}

size_t HttpFile::fileLength() const noexcept
{
    return implPtr_->fileLength();
}

drogon::ContentType HttpFile::getContentType() const noexcept
{
    return implPtr_->getContentType();
}

const char *HttpFile::fileData() const noexcept
{
    return implPtr_->fileData();
}

std::string HttpFile::getMd5() const noexcept
{
    return implPtr_->getMd5();
}

const std::string &HttpFile::getContentTransferEncoding() const noexcept
{
    return implPtr_->getContentTransferEncoding();
}

HttpFile::HttpFile(std::shared_ptr<HttpFileImpl> &&implPtr) noexcept
    : implPtr_(std::move(implPtr))
{
}

const std::string &HttpFile::getItemName() const noexcept
{
    return implPtr_->getItemName();
}
