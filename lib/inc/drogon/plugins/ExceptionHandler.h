#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/plugins/Plugin.h>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace drogon
{
namespace plugin
{
class DROGON_EXPORT ExceptionHandler
    : public drogon::Plugin<ExceptionHandler>,
      public std::enable_shared_from_this<ExceptionHandler>
{
  public:
    ExceptionHandler()
    {
    }

    ~ExceptionHandler() override = default;

    void initAndStart(const Json::Value &config) override;
    void shutdown() override;
    bool enabled() const
    {
        return enabled_;
    }

  private:
    enum class ExceptionKind
    {
        DbArgument,
        Db,
        InvalidArgument,
        DomainError,
        OutOfRange,
        RuntimeError,
        HttpClient,
        Other,
    };

    struct Mapping
    {
        ExceptionKind kind{ExceptionKind::Other};
        int status{500};
        std::string error;
        bool exposeWhat{false};
    };

    static ExceptionKind classify(const std::exception &ex);
    static const char *kindName(ExceptionKind kind);

    HttpResponsePtr makeErrorResponse(int status,
                                      const std::string &error,
                                      const std::string *detail) const;
    void handle(const std::exception &ex,
                const HttpRequestPtr &req,
                std::function<void(const HttpResponsePtr &)> &&callback);

    bool enabled_{true};
    int dbExceptionStatus_{503};
    std::string dbExceptionError_{"service_unavailable"};
    int badRequestStatus_{400};
    std::string badRequestError_{"bad_request"};
    std::string internalError_{"internal_error"};
    bool exposeWhatForBadRequest_{false};
    bool includeStatusField_{true};
    std::vector<Mapping> mappings_;
};
}
}
