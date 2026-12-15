#pragma once

#include "impl_forwards.h"
#include "MiddlewaresFunction.h"
#include <drogon/CacheMap.h>
#include <drogon/IOThreadStorage.h>
#include <cstdint>
#include <ctime>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <memory>
#include <filesystem>

namespace drogon
{
// One stat result threaded from route() into the static responder so
// a request pays for a single stat/upfront probe instead of repeated
// status/canonical/stat calls at each layer.
struct FileStat
{
    size_t fileSize_{0};
    std::tm modifiedTime_{};
    std::string modifiedTimeStr_;
    bool timeStrFormatted_{false};
    std::int64_t mtimeSec_{0};
    std::int64_t mtimeNsec_{0};
    std::uint64_t ino_{0};
    std::uint64_t dev_{0};
};

class StaticFileRouter
{
  public:
    static StaticFileRouter &instance()
    {
        static StaticFileRouter inst;
        return inst;
    }

    void route(const HttpRequestImplPtr &req,
               std::function<void(const HttpResponsePtr &)> &&callback);
    void setFileTypes(const std::vector<std::string> &types);

    void setStaticFilesCacheTime(int cacheTime)
    {
        staticFilesCacheTime_ = cacheTime;
    }

    int staticFilesCacheTime() const
    {
        return staticFilesCacheTime_;
    }

    void setGzipStatic(bool useGzipStatic)
    {
        gzipStaticFlag_ = useGzipStatic;
    }

    void setBrStatic(bool useBrStatic)
    {
        brStaticFlag_ = useBrStatic;
    }

    void init(const std::vector<ultrantor::EventLoop *> &ioLoops);
    void reset();

    void sendStaticFileResponse(
        const std::string &filePath,
        const HttpRequestImplPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback,
        const std::string_view &defaultContentType);

    void addALocation(const std::string &uriPrefix,
                      const std::string &defaultContentType,
                      const std::string &alias,
                      bool isCaseSensitive,
                      bool allowAll,
                      bool isRecursive,
                      const std::vector<std::string> &middlewareNames)
    {
        locations_.emplace_back(uriPrefix,
                                defaultContentType,
                                alias,
                                isCaseSensitive,
                                allowAll,
                                isRecursive,
                                middlewareNames);
    }

    void setStaticFileHeaders(
        const std::vector<std::pair<std::string, std::string>> &headers)
    {
        headers_ = headers;
    }

    void setImplicitPageEnable(bool useImplicitPage)
    {
        implicitPageEnable_ = useImplicitPage;
    }

    bool isImplicitPageEnabled() const
    {
        return implicitPageEnable_;
    }

    void setImplicitPage(const std::string &implicitPageFile)
    {
        implicitPage_ = implicitPageFile;
    }

    const std::string &getImplicitPage() const
    {
        return implicitPage_;
    }

    void setDefaultHandler(DefaultHandler &&handler)
    {
        defaultHandler_ = std::move(handler);
    }

  private:
    static void defaultHandler(
        const HttpRequestPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback);
    void sendStaticFileResponse(
        const std::filesystem::path &rootPath,
        const std::string &filePath,
        const HttpRequestImplPtr &req,
        std::function<void(const HttpResponsePtr &)> &&callback,
        const std::string_view &defaultContentType,
        std::optional<FileStat> preStat = std::nullopt);
    struct CachedFileStat
    {
        bool valid_{false};
        size_t size_{0};
        std::int64_t mtimeSec_{0};
        std::int64_t mtimeNsec_{0};
        std::uint64_t ino_{0};
        std::uint64_t dev_{0};
    };

    struct CachedStaticResponse
    {
        HttpResponsePtr response_;
        CachedFileStat stat_;
    };

    std::set<std::string> fileTypeSet_{"html",
                                       "js",
                                       "css",
                                       "xml",
                                       "xsl",
                                       "txt",
                                       "svg",
                                       "ttf",
                                       "otf",
                                       "woff2",
                                       "woff",
                                       "eot",
                                       "png",
                                       "jpg",
                                       "jpeg",
                                       "gif",
                                       "bmp",
                                       "ico",
                                       "icns"};

    int staticFilesCacheTime_{5};
    bool enableLastModify_{true};
    bool enableRange_{true};
    bool gzipStaticFlag_{true};
    bool brStaticFlag_{true};
    std::unique_ptr<
        IOThreadStorage<std::unique_ptr<CacheMap<std::string, char>>>>
        staticFilesCacheMap_;
    std::unique_ptr<IOThreadStorage<
        std::unordered_map<std::string, CachedStaticResponse>>>
        staticFilesCache_;
    std::vector<std::pair<std::string, std::string>> headers_;
    bool implicitPageEnable_{true};
    std::string implicitPage_{"index.html"};
    DefaultHandler defaultHandler_ = StaticFileRouter::defaultHandler;
    std::filesystem::path documentRootPath_;
    std::filesystem::path documentRootCanonicalPath_;
    std::shared_ptr<int> documentRootFd_;

    struct Location
    {
        std::string uriPrefix_;
        std::string defaultContentType_;
        std::string alias_;
        std::string realLocation_;
        std::filesystem::path rootPath_;
        std::filesystem::path canonicalRootPath_;
        std::shared_ptr<int> rootFd_;
        bool isCaseSensitive_;
        bool allowAll_;
        bool isRecursive_;
        std::vector<std::shared_ptr<drogon::HttpMiddlewareBase>> middlewares_;

        Location(const std::string &uriPrefix,
                 const std::string &defaultContentType,
                 const std::string &alias,
                 bool isCaseSensitive,
                 bool allowAll,
                 bool isRecursive,
                 const std::vector<std::string> &middlewares)
            : uriPrefix_(uriPrefix),
              alias_(alias),
              isCaseSensitive_(isCaseSensitive),
              allowAll_(allowAll),
              isRecursive_(isRecursive),
              middlewares_(middlewares_function::createMiddlewares(middlewares))
        {
            if (!defaultContentType.empty())
            {
                defaultContentType_ =
                    std::string{"content-type: "} + defaultContentType + "\r\n";
            }
        }
    };

    // Resolves a Location's real/canonical root paths and root fd
    // exactly once (at init); route() only calls this as a no-op
    // fallback for locations registered after init.
    void ensureLocationResolved(Location &location);

    std::shared_ptr<IOThreadStorage<std::vector<Location>>> ioLocationsPtr_;
    std::vector<Location> locations_;
};
}
