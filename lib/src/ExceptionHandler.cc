#include <drogon/plugins/ExceptionHandler.h>

#include <drogon/DrClassMap.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/orm/Exception.h>
#include <drogon/utils/Utilities.h>
#include <trantor/utils/Logger.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <typeinfo>
#ifdef __cpp_impl_coroutine
#include <drogon/HttpClient.h>
#endif

namespace
{
std::string toLowerTrimmed(std::string_view value)
{
    const auto trimmed = drogon::utils::trim(value);
    std::string out(trimmed);
    std::transform(out.begin(),
                   out.end(),
                   out.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return out;
}

bool readBool(const Json::Value &config,
              const char *key,
              bool fallback,
              const char *pluginName)
{
    if (!config.isMember(key))
        return fallback;
    const auto &value = config[key];
    if (!value.isBool())
    {
        LOG_ERROR << pluginName << ": config '" << key
                  << "' must be a boolean, using "
                  << (fallback ? "true" : "false");
        return fallback;
    }
    return value.asBool();
}

bool isValidErrorCode(std::string_view code)
{
    if (code.empty() || code.size() > 64)
        return false;
    const auto first = static_cast<unsigned char>(code.front());
    if (first < 'a' || first > 'z')
        return false;
    for (const char ch : code)
    {
        const auto c = static_cast<unsigned char>(ch);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-'))
        {
            return false;
        }
    }
    return true;
}

int readStatusCode(const Json::Value &config,
                   const char *key,
                   int fallback,
                   const char *pluginName)
{
    if (!config.isMember(key))
        return fallback;
    const auto &value = config[key];
    if (!value.isNumeric())
    {
        LOG_ERROR << pluginName << ": config '" << key
                  << "' must be a number, using " << fallback;
        return fallback;
    }
    const int64_t status = value.asInt64();
    if (status < 400 || status > 599)
    {
        LOG_ERROR << pluginName << ": config '" << key << "' value "
                  << status << " is outside [400, 599], using "
                  << fallback;
        return fallback;
    }
    return static_cast<int>(status);
}

std::string readErrorCode(const Json::Value &config,
                          const char *key,
                          const std::string &fallback,
                          const char *pluginName)
{
    if (!config.isMember(key))
        return fallback;
    const auto &value = config[key];
    if (!value.isString())
    {
        LOG_ERROR << pluginName << ": config '" << key
                  << "' must be a string, using '" << fallback << "'";
        return fallback;
    }
    const auto code =
        drogon::utils::trim(std::string_view(value.asString()));
    if (!isValidErrorCode(code))
    {
        LOG_ERROR << pluginName << ": config '" << key << "' value '"
                  << value.asString()
                  << "' is not a valid error code ([a-z][a-z0-9_-]*, "
                     "at most 64 chars), using '"
                  << fallback << "'";
        return fallback;
    }
    return std::string(code);
}

// Generic 500 used after the plugin object is gone (the framework
// slot cannot be uninstalled at shutdown). Kept free of member
// state so the expired-weak_ptr path still answers safely.
drogon::HttpResponsePtr makeFallbackErrorResponse()
{
    Json::Value body(Json::objectValue);
    body["error"] = "internal_error";
    body["status"] = 500;
    auto resp = drogon::HttpResponse::newHttpJsonResponse(body);
    resp->setStatusCode(drogon::k500InternalServerError);
    resp->addHeader("Cache-Control", "no-store");
    return resp;
}
}  // namespace

namespace drogon
{
namespace plugin
{

ExceptionHandler::ExceptionKind ExceptionHandler::classify(
    const std::exception &ex)
{
    // Order follows the documented table. ArgumentError first:
    // it is both a DrogonDbException and a std::invalid_argument,
    // and its semantics are the bad-request class. The generic
    // database rule next: every remaining DB type (Failure and
    // its SqlError relatives, InternalError, TimeoutError,
    // UsageError, ConversionError, RangeError) is a dependency
    // failure regardless of its std::exception relative.
    if (dynamic_cast<const orm::ArgumentError *>(&ex) != nullptr)
        return ExceptionKind::DbArgument;
    if (dynamic_cast<const orm::DrogonDbException *>(&ex) != nullptr)
        return ExceptionKind::Db;
#ifdef __cpp_impl_coroutine
    if (dynamic_cast<const HttpException *>(&ex) != nullptr)
        return ExceptionKind::HttpClient;
#endif
    if (dynamic_cast<const std::invalid_argument *>(&ex) != nullptr)
        return ExceptionKind::InvalidArgument;
    if (dynamic_cast<const std::domain_error *>(&ex) != nullptr)
        return ExceptionKind::DomainError;
    if (dynamic_cast<const std::out_of_range *>(&ex) != nullptr)
        return ExceptionKind::OutOfRange;
    if (dynamic_cast<const std::runtime_error *>(&ex) != nullptr)
        return ExceptionKind::RuntimeError;
    return ExceptionKind::Other;
}

const char *ExceptionHandler::kindName(ExceptionKind kind)
{
    switch (kind)
    {
        case ExceptionKind::DbArgument:
            return "db_argument";
        case ExceptionKind::Db:
            return "db";
        case ExceptionKind::InvalidArgument:
            return "invalid_argument";
        case ExceptionKind::DomainError:
            return "domain_error";
        case ExceptionKind::OutOfRange:
            return "out_of_range";
        case ExceptionKind::RuntimeError:
            return "runtime_error";
        case ExceptionKind::HttpClient:
            return "http_client";
        case ExceptionKind::Other:
        default:
            return "other";
    }
}

HttpResponsePtr ExceptionHandler::makeErrorResponse(
    int status,
    const std::string &error,
    const std::string *detail) const
{
    Json::Value body(Json::objectValue);
    body["error"] = error;
    if (includeStatusField_)
        body["status"] = status;
    if (detail != nullptr)
        body["detail"] = *detail;
    auto resp = HttpResponse::newHttpJsonResponse(body);
    resp->setStatusCode(static_cast<HttpStatusCode>(status));
    resp->addHeader("Cache-Control", "no-store");
    return resp;
}

void ExceptionHandler::handle(
    const std::exception &ex,
    const HttpRequestPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    const auto kind = classify(ex);
    std::string pathWithQuery;
    if (req)
    {
        pathWithQuery = req->path();
        if (!req->query().empty())
            pathWithQuery += "?" + req->query();
    }
    const char *whatText = ex.what() != nullptr ? ex.what() : "";
    LOG_ERROR << "ExceptionHandler: unhandled exception "
              << DrClassMap::demangle(typeid(ex).name().c_str()) << " ("
              << kindName(kind) << ") in "
              << (req ? req->methodString() : "?") << " " << pathWithQuery
              << ", what(): " << whatText;

    int status = 500;
    std::string error = internalError_;
    bool exposeWhat = false;
    bool matched = false;
    for (const auto &mapping : mappings_)
    {
        if (mapping.kind == kind)
        {
            status = mapping.status;
            error = mapping.error;
            exposeWhat = mapping.exposeWhat;
            matched = true;
            break;
        }
    }
    if (!matched)
    {
        switch (kind)
        {
            case ExceptionKind::DbArgument:
            case ExceptionKind::InvalidArgument:
            case ExceptionKind::DomainError:
            case ExceptionKind::OutOfRange:
                status = badRequestStatus_;
                error = badRequestError_;
                exposeWhat = exposeWhatForBadRequest_;
                break;
            case ExceptionKind::Db:
                status = dbExceptionStatus_;
                error = dbExceptionError_;
                break;
#ifdef __cpp_impl_coroutine
            case ExceptionKind::HttpClient:
                status = 502;
                error = "bad_gateway";
                break;
#endif
            case ExceptionKind::RuntimeError:
            case ExceptionKind::Other:
            default:
                status = 500;
                error = internalError_;
                break;
        }
    }

    std::string detail;
    const std::string *detailPtr = nullptr;
    if (exposeWhat && ex.what() != nullptr && ex.what()[0] != '\0')
    {
        detail = ex.what();
        detailPtr = &detail;
    }
    callback(makeErrorResponse(status, error, detailPtr));
}

void ExceptionHandler::initAndStart(const Json::Value &config)
{
    const Json::Value emptyObject(Json::objectValue);
    const Json::Value &cfg = config.isObject() ? config : emptyObject;
    if (!config.isNull() && !config.isObject())
    {
        LOG_ERROR << "ExceptionHandler: plugin config must be an "
                     "object, using defaults";
    }
    enabled_ = readBool(cfg, "enabled", true, "ExceptionHandler");
    dbExceptionStatus_ =
        readStatusCode(cfg, "db_exception_status", 503, "ExceptionHandler");
    dbExceptionError_ = readErrorCode(cfg,
                                      "db_exception_error",
                                      "service_unavailable",
                                      "ExceptionHandler");
    badRequestStatus_ =
        readStatusCode(cfg, "bad_request_status", 400, "ExceptionHandler");
    badRequestError_ = readErrorCode(cfg,
                                     "bad_request_error",
                                     "bad_request",
                                     "ExceptionHandler");
    internalError_ = readErrorCode(cfg,
                                   "internal_error",
                                   "internal_error",
                                   "ExceptionHandler");
    exposeWhatForBadRequest_ =
        readBool(cfg, "expose_what_for_bad_request", false,
                 "ExceptionHandler");
    includeStatusField_ =
        readBool(cfg, "include_status_field", true, "ExceptionHandler");

    mappings_.clear();
    if (cfg.isMember("mappings"))
    {
        const auto &mappings = cfg["mappings"];
        if (!mappings.isArray())
        {
            LOG_ERROR << "ExceptionHandler: config 'mappings' must "
                         "be an array of objects";
        }
        else
        {
            for (const auto &entry : mappings)
            {
                if (!entry.isObject() || !entry.isMember("type") ||
                    !entry["type"].isString())
                {
                    LOG_ERROR << "ExceptionHandler: mappings entries "
                                 "must be objects with a string "
                                 "'type', skipping entry";
                    continue;
                }
                const auto typeName = toLowerTrimmed(
                    std::string_view(entry["type"].asString()));
                Mapping mapping;
                bool known = true;
                if (typeName == "db_argument")
                    mapping.kind = ExceptionKind::DbArgument;
                else if (typeName == "db")
                    mapping.kind = ExceptionKind::Db;
                else if (typeName == "invalid_argument")
                    mapping.kind = ExceptionKind::InvalidArgument;
                else if (typeName == "domain_error")
                    mapping.kind = ExceptionKind::DomainError;
                else if (typeName == "out_of_range")
                    mapping.kind = ExceptionKind::OutOfRange;
                else if (typeName == "runtime_error")
                    mapping.kind = ExceptionKind::RuntimeError;
                else if (typeName == "http_client")
                    mapping.kind = ExceptionKind::HttpClient;
                else
                {
                    LOG_ERROR << "ExceptionHandler: mappings entry "
                                 "type '"
                              << entry["type"].asString()
                              << "' is not supported, skipping entry";
                    known = false;
                }
                if (!known)
                    continue;

                const bool badRequestClass =
                    mapping.kind == ExceptionKind::DbArgument ||
                    mapping.kind == ExceptionKind::InvalidArgument ||
                    mapping.kind == ExceptionKind::DomainError ||
                    mapping.kind == ExceptionKind::OutOfRange;
                std::string defaultError = internalError_;
                if (mapping.kind == ExceptionKind::Db)
                    defaultError = dbExceptionError_;
                else if (badRequestClass)
                    defaultError = badRequestError_;
                else if (mapping.kind == ExceptionKind::HttpClient)
                    defaultError = "bad_gateway";

                mapping.status = badRequestClass ? badRequestStatus_ : 500;
                if (entry.isMember("status"))
                {
                    const auto &statusValue = entry["status"];
                    if (!statusValue.isNumeric() ||
                        statusValue.asInt64() < 400 ||
                        statusValue.asInt64() > 599)
                    {
                        LOG_ERROR << "ExceptionHandler: mappings "
                                     "entry '"
                                  << entry["type"].asString()
                                  << "' has an invalid 'status', "
                                     "using "
                                  << mapping.status;
                    }
                    else
                    {
                        mapping.status =
                            static_cast<int>(statusValue.asInt64());
                    }
                }
                mapping.error = defaultError;
                if (entry.isMember("error"))
                {
                    const auto &errorValue = entry["error"];
                    if (!errorValue.isString())
                    {
                        LOG_ERROR << "ExceptionHandler: mappings "
                                     "entry '"
                                  << entry["type"].asString()
                                  << "' has a non-string 'error', "
                                     "using '"
                                  << defaultError << "'";
                    }
                    else
                    {
                        const auto code = drogon::utils::trim(
                            std::string_view(errorValue.asString()));
                        if (!isValidErrorCode(code))
                        {
                            LOG_ERROR << "ExceptionHandler: mappings "
                                         "entry '"
                                      << entry["type"].asString()
                                      << "' has an invalid 'error' "
                                         "code, using '"
                                      << defaultError << "'";
                        }
                        else
                        {
                            mapping.error = std::string(code);
                        }
                    }
                }
                mapping.exposeWhat =
                    readBool(entry, "expose_what", false,
                             "ExceptionHandler");
                mappings_.push_back(std::move(mapping));
            }
        }
    }

    if (!enabled_)
    {
        LOG_WARN << "ExceptionHandler: disabled by config 'enabled': "
                    "false; the framework exception handler slot is "
                    "left untouched";
        return;
    }

    std::weak_ptr<ExceptionHandler> weakPtr = shared_from_this();
    drogon::app().setExceptionHandler(
        [weakPtr](const std::exception &ex, const HttpRequestPtr &req,
                  std::function<void(const HttpResponsePtr &)> &&callback) {
            auto thisPtr = weakPtr.lock();
            if (thisPtr)
            {
                thisPtr->handle(ex, req, std::move(callback));
            }
            else
            {
                callback(makeFallbackErrorResponse());
            }
        });
    LOG_TRACE << "ExceptionHandler: installed (db_status="
              << dbExceptionStatus_
              << ", bad_request_status=" << badRequestStatus_
              << ", mappings=" << mappings_.size() << ")";
}

void ExceptionHandler::shutdown()
{
    // The framework slot cannot be uninstalled through the public
    // API; the installed callback keeps answering with the static
    // fallback body once this object is destroyed. See the class
    // documentation.
    LOG_TRACE << "ExceptionHandler plugin is shutdown!";
}

}  // namespace plugin
}  // namespace drogon
