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
    auto normalized =
        std::filesystem::absolute(utils::toNativePath(target), err)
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
static bool isInSubdirectory(const std::string &relativePath)
{
    auto normalized = std::filesystem::path(utils::toNativePath(relativePath))
                          .lexically_normal()
                          .relative_path();
    return std::distance(normalized.begin(), normalized.end()) > 1;
}

void StaticFileRouter::init(const std::vector<trantor::EventLoop *> &ioLoops)
{
    documentRootPath_ =
        normalizedRoot(HttpAppFrameworkImpl::instance().getDocumentRoot());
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
}

void StaticFileRouter::route(
    const HttpRequestImplPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    const std::string &path = req->path();

    auto lPath = path;
    std::transform(lPath.begin(),
                   lPath.end(),
                   lPath.begin(),
                   [](unsigned char c) { return tolower(c); });

    for (auto &location : **ioLocationsPtr_)
    {
        auto &URI = location.uriPrefix_;
        if (location.realLocation_.empty())
        {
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
            if (location.realLocation_[location.realLocation_.length() - 1] !=
                '/')
            {
                location.realLocation_.append(1, '/');
            }
            location.rootPath_ = normalizedRoot(location.realLocation_);
            if (!location.isCaseSensitive_)
            {
                std::transform(URI.begin(),
                               URI.end(),
                               URI.begin(),
                               [](unsigned char c) { return tolower(c); });
            }
        }
        auto &tmpPath = location.isCaseSensitive_ ? path : lPath;
        if (tmpPath.length() >= URI.length() &&
            std::equal(tmpPath.begin(),
                       tmpPath.begin() + URI.length(),
                       URI.begin()))
        {
            std::string_view restOfThePath{path.data() + URI.length(),
                                           path.length() - URI.length()};
            std::string relativePath{restOfThePath.data(),
                                     restOfThePath.length()};
            std::string filePath = location.realLocation_ + relativePath;
            if (!isUnderRoot(location.rootPath_, filePath))
            {
                callback(app().getCustomErrorHandler()(k403Forbidden, req));
                return;
            }
            if (!location.isRecursive_ && isInSubdirectory(relativePath))
            {
                callback(app().getCustomErrorHandler()(k403Forbidden, req));
                return;
            }
            std::filesystem::path fsFilePath(utils::toNativePath(filePath));
            std::error_code err;
            if (!std::filesystem::exists(fsFilePath, err))
            {
                defaultHandler_(req, std::move(callback));
                return;
            }
            if (std::filesystem::is_directory(fsFilePath, err))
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
            if (existingPathEscapesRoot(location.rootPath_, filePath))
            {
                callback(app().getCustomErrorHandler()(k403Forbidden, req));
                return;
            }

            if (location.middlewares_.empty())
            {
                sendStaticFileResponse(location.rootPath_,
                                       filePath,
                                       req,
                                       std::move(callback),
                                       std::string_view{
                                           location.defaultContentType_});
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
                         std::string_view{location.defaultContentType_}](
                        std::function<void(const HttpResponsePtr &)>
                            &&middlewarePostCb) mutable {
                        sendStaticFileResponse(rootPath,
                                               filePath,
                                               req,
                                               std::move(middlewarePostCb),
                                               contentType);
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
    std::filesystem::path fsDirectoryPath(utils::toNativePath(directoryPath));
    std::error_code err;
    if (std::filesystem::exists(fsDirectoryPath, err))
    {
        if (std::filesystem::is_directory(fsDirectoryPath, err))
        {
            if (implicitPageEnable_)
            {
                std::string filePath = directoryPath + "/" + implicitPage_;
                if (existingPathEscapesRoot(documentRootPath_, filePath))
                {
                    callback(
                        app().getCustomErrorHandler()(k403Forbidden, req));
                    return;
                }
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
        else
        {
            auto pos = path.rfind('.');
            if (pos == std::string::npos)
            {
                callback(app().getCustomErrorHandler()(k403Forbidden, req));
                return;
            }
            std::string filetype = lPath.substr(pos + 1);
            if (fileTypeSet_.find(filetype) != fileTypeSet_.end())
            {
                std::string filePath = directoryPath;
                if (existingPathEscapesRoot(documentRootPath_, filePath))
                {
                    callback(
                        app().getCustomErrorHandler()(k403Forbidden, req));
                    return;
                }
                sendStaticFileResponse(documentRootPath_,
                                       filePath,
                                       req,
                                       std::move(callback),
                                       "");
                return;
            }
        }
    }
    defaultHandler_(req, std::move(callback));
}
struct FileStat
{
    size_t fileSize_;
    struct tm modifiedTime_;
    std::string modifiedTimeStr_;
    std::int64_t mtimeSec_{0};
    std::int64_t mtimeNsec_{0};
    std::uint64_t ino_{0};
    std::uint64_t dev_{0};
};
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
        LOG_TRACE << "last modify time:" << fileStat.st_mtime;
#ifdef _WIN32
        gmtime_s(&myStat.modifiedTime_, &fileStat.st_mtime);
#else
        gmtime_r(&fileStat.st_mtime, &myStat.modifiedTime_);
#endif
        std::string &timeStr = myStat.modifiedTimeStr_;
        timeStr.resize(64);
        size_t len = strftime((char *)timeStr.data(),
                              timeStr.size(),
                              "%a, %d %b %Y %H:%M:%S GMT",
                              &myStat.modifiedTime_);
        timeStr.resize(len);

        myStat.fileSize_ = fileStat.st_size;
        myStat.mtimeSec_ = static_cast<std::int64_t>(fileStat.st_mtime);
#ifndef _WIN32
        myStat.mtimeNsec_ = fileStat.st_mtim.tv_nsec;
#endif
        myStat.ino_ = static_cast<std::uint64_t>(fileStat.st_ino);
        myStat.dev_ = static_cast<std::uint64_t>(fileStat.st_dev);
        return true;
    }

    return false;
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
    const std::string_view &defaultContentType)
{
    if (req->method() != Get)
    {
        callback(app().getCustomErrorHandler()(k405MethodNotAllowed, req));
        return;
    }
    const std::string cacheScope = rootPath.string();
    const auto escapesRoot = [this, &rootPath](const std::string &candidate) {
        std::error_code err;
        if (!std::filesystem::exists(utils::toNativePath(candidate), err))
        {
            return false;
        }
        if (!rootPath.empty())
        {
            return existingPathEscapesRoot(rootPath, candidate);
        }
        if (!documentRootPath_.empty() &&
            !existingPathEscapesRoot(documentRootPath_, candidate))
        {
            return false;
        }
        if (ioLocationsPtr_)
        {
            for (const auto &location : **ioLocationsPtr_)
            {
                if (!location.rootPath_.empty() &&
                    !existingPathEscapesRoot(location.rootPath_, candidate))
                {
                    return false;
                }
            }
        }
        return true;
    };
    if (escapesRoot(filePath))
    {
        callback(app().getCustomErrorHandler()(k403Forbidden, req));
        return;
    }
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
            const auto &vary = response->getHeader("vary");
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
    const std::string &rangeStr = req->getHeaderBy("range");
    if (enableRange_ && !rangeStr.empty())
    {
        if (!getFileStat(filePath, fileStat))
        {
            defaultHandler_(req, std::move(callback));
            return;
        }
        fileExists = true;
        const std::string &modiStr = req->getHeaderBy("if-modified-since");
        if (enableLastModify_ && modiStr == fileStat.modifiedTimeStr_)
        {
            LOG_TRACE << "Not modified!";
            std::shared_ptr<HttpResponseImpl> resp =
                std::make_shared<HttpResponseImpl>();
            resp->setStatusCode(k304NotModified);
            resp->setContentTypeCode(CT_NONE);
            addVary(resp);
            callback(resp);
            return;
        }
        const std::string &ifRange = req->getHeaderBy("if-range");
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
                    auto resp =
                        HttpResponse::newFileResponse(canonicalForOpen(filePath),
                                                      firstRange.start,
                                                      firstRange.end -
                                                          firstRange.start,
                                                      true,
                                                      "",
                                                      ct.first,
                                                      std::string(ct.second),
                                                      req);
                    if (!fileStat.modifiedTimeStr_.empty())
                    {
                        resp->addHeader("Last-Modified",
                                        fileStat.modifiedTimeStr_);
                        if (staticFilesCacheTime_ > 0)
                        {
                            time_t expiry =
                                time(nullptr) +
                                static_cast<time_t>(staticFilesCacheTime_);
                            struct tm expiryTm;
#ifdef _WIN32
                            gmtime_s(&expiryTm, &expiry);
#else
                            gmtime_r(&expiry, &expiryTm);
#endif
                            char buf[64];
                            size_t len = strftime(buf,
                                                  sizeof(buf),
                                                  "%a, %d %b %Y %H:%M:%S GMT",
                                                  &expiryTm);
                            resp->addHeader("Expires", std::string(buf, len));
                        }
                    }
                    callback(resp);
                    return;
                }
                case FileRangeParseResult::NotSatisfiable:
                {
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

    auto selectedFilePath = filePath;
    std::string contentEncoding;
    HttpResponsePtr cachedResp;
    CachedFileStat cachedFingerprint;
    auto &cacheMap = staticFilesCache_->getThreadData();
    const auto cacheKeyFor = [&](const std::string &encoding) {
        return cacheScope + '|' + encoding + '|' + filePath;
    };
    const auto findCachedResponse = [&](const std::string &encoding) {
        auto iter = cacheMap.find(cacheKeyFor(encoding));
        if (iter == cacheMap.end())
        {
            return false;
        }
        cachedResp = iter->second.response_;
        cachedFingerprint = iter->second.stat_;
        return true;
    };
    const auto dropCachedResponse = [&](const std::string &encoding) {
        cacheMap.erase(cacheKeyFor(encoding));
        staticFilesCacheMap_->getThreadData()->erase(cacheKeyFor(encoding));
        cachedResp.reset();
        cachedFingerprint = CachedFileStat{};
    };
    const auto &acceptEncoding = req->getHeaderBy("accept-encoding");
    const auto selectCompressedFile = [&](const char *encoding,
                                          const char *extension) {
        if (acceptEncoding.find(encoding) == std::string::npos)
        {
            return false;
        }
        auto compressedFilePath = filePath + extension;
        if (findCachedResponse(encoding))
        {
            FileStat servedStat;
            if (getFileStat(compressedFilePath, servedStat) &&
                fingerprintMatches(servedStat, cachedFingerprint))
            {
                contentEncoding = encoding;
                selectedFilePath = std::move(compressedFilePath);
                return true;
            }
            dropCachedResponse(encoding);
        }
        std::error_code err;
        if (!std::filesystem::is_regular_file(
                utils::toNativePath(compressedFilePath), err))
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
            FileStat servedStat;
            if (!getFileStat(filePath, servedStat) ||
                !fingerprintMatches(servedStat, cachedFingerprint))
            {
                dropCachedResponse("");
            }
        }
    }
    const auto cacheKey = cacheKeyFor(contentEncoding);
    if (escapesRoot(selectedFilePath))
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
                req->getHeaderBy("if-modified-since"))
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
            if (!fileExists && !getFileStat(filePath, fileStat))
            {
                defaultHandler_(req, std::move(callback));
                return;
            }
            fileExists = true;
            const std::string &modiStr = req->getHeaderBy("if-modified-since");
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
    if (!fileExists)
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
    auto resp = HttpResponse::newFileResponse(canonicalForOpen(selectedFilePath),
                                              "",
                                              ct.first,
                                              std::string(ct.second),
                                              req);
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
        if (!fileStat.modifiedTimeStr_.empty())
        {
            resp->addHeader("Last-Modified", fileStat.modifiedTimeStr_);
            if (staticFilesCacheTime_ > 0)
            {
                time_t expiry =
                    time(nullptr) + static_cast<time_t>(staticFilesCacheTime_);
                struct tm expiryTm;
#ifdef _WIN32
                gmtime_s(&expiryTm, &expiry);
#else
                gmtime_r(&expiry, &expiryTm);
#endif
                char buf[64];
                size_t len = strftime(buf,
                                      sizeof(buf),
                                      "%a, %d %b %Y %H:%M:%S GMT",
                                      &expiryTm);
                resp->addHeader("Expires", std::string(buf, len));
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
            CachedStaticResponse cached;
            cached.response_ = resp;
            FileStat servedStat;
            if (getFileStat(selectedFilePath, servedStat))
            {
                cached.stat_ = fingerprintOf(servedStat);
            }
            staticFilesCache_->getThreadData()[cacheKey] = std::move(cached);
            staticFilesCacheMap_->getThreadData()->insert(
                cacheKey, 0, staticFilesCacheTime_, [this, cacheKey]() {
                    LOG_TRACE << "Erase cache";
                    auto &threadCache = staticFilesCache_->getThreadData();
                    auto iter = threadCache.find(cacheKey);
                    if (iter != threadCache.end())
                    {
                        threadCache.erase(iter);
                    }
                });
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
