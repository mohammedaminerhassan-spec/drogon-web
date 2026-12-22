#include "HttpResponseImpl.h"
#include "AOPAdvice.h"
#include "HttpAppFrameworkImpl.h"
#include "HttpUtils.h"
#include "JsonicBridge.h"
#include <drogon/HttpViewData.h>
#include <drogon/IOThreadStorage.h>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
#else
#include <io.h>  // _close()
#endif
#include <ultrantor/utils/Logger.h>
#include <ultrantor/net/TcpConnection.h>

using namespace ultrantor;
using namespace drogon;
using namespace std::literals::string_literals;
using namespace std::placeholders;
#ifdef _WIN32
#undef max
#endif

namespace drogon
{
static const size_t httpFullDateStringLength = 29;

namespace
{
// Per-thread pool of response objects, recycled from the shared_ptr
// deleter when the last reference drops. Reset is assignment from a
// default-constructed response, which clears every field (headers,
// cookies, body, stream callbacks, sendfile state, render caches).
std::vector<HttpResponseImpl *> &responsePool()
{
    thread_local std::vector<HttpResponseImpl *> pool;
    return pool;
}

void recycleResponse(HttpResponseImpl *resp)
{
    *resp = HttpResponseImpl();
    auto &pool = responsePool();
    if (pool.size() < 32)
        pool.push_back(resp);
    else
        delete resp;
}

std::shared_ptr<HttpResponseImpl> acquireResponse()
{
    auto &pool = responsePool();
    HttpResponseImpl *raw = nullptr;
    if (!pool.empty())
    {
        raw = pool.back();
        pool.pop_back();
    }
    else
    {
        raw = new HttpResponseImpl();
    }
    return std::shared_ptr<HttpResponseImpl>(raw, &recycleResponse);
}

std::shared_ptr<HttpResponseImpl> acquireResponse(HttpStatusCode code,
                                                  ContentType type)
{
    auto res = acquireResponse();
    res->setStatusCode(code);
    res->setContentTypeCode(type);
    return res;
}
}  // namespace

static inline HttpResponsePtr genHttpResponse(const std::string &viewName,
                                              const HttpViewData &data,
                                              const HttpRequestPtr &req)
{
    auto templ = DrTemplateBase::newTemplate(viewName);
    if (templ)
    {
        auto res = HttpResponse::newHttpResponse();
        res->setBody(templ->genText(data));
        return res;
    }
    return drogon::HttpResponse::newNotFoundResponse(req);
}
}
static std::optional<std::string> contentDispositionAttachment(
    std::string_view fileName)
{
    std::string value = "attachment; filename=\"";
    for (const unsigned char c : fileName)
    {
        if (c < 0x20 || c == 0x7F)
        {
            LOG_ERROR << "Invalid character in attachment filename, "
                         "Content-Disposition header omitted";
            return std::nullopt;
        }
        if (c == '"' || c == '\\')
            value.push_back('\\');
        value.push_back(static_cast<char>(c));
    }
    value.push_back('"');
    return value;
}
void HttpResponseImpl::setAllowCompression(bool allow)
{
    allowCompression_ = allow;
}

bool HttpResponseImpl::allowCompression() const
{
    return allowCompression_;
}

HttpResponsePtr HttpResponse::newHttpResponse()
{
    auto res = acquireResponse(k200OK, CT_TEXT_HTML);
    AopAdvice::instance().passResponseCreationAdvices(res);
    return res;
}

HttpResponsePtr HttpResponse::newHttpResponse(HttpStatusCode code,
                                              ContentType type)
{
    auto res = acquireResponse(code, type);
    AopAdvice::instance().passResponseCreationAdvices(res);
    return res;
}

HttpResponsePtr HttpResponse::newHttpJsonResponse(const JsonValue &data)
{
    auto res = acquireResponse(k200OK, CT_APPLICATION_JSON);
    res->setJsonObject(data);
    AopAdvice::instance().passResponseCreationAdvices(res);
    return res;
}

HttpResponsePtr HttpResponse::newHttpJsonResponse(JsonValue &&data)
{
    auto res = acquireResponse(k200OK, CT_APPLICATION_JSON);
    res->setJsonObject(std::move(data));
    AopAdvice::instance().passResponseCreationAdvices(res);
    return res;
}

const char *HttpResponseImpl::versionString() const
{
    const char *result = "UNKNOWN";
    switch (version_)
    {
        case Version::kHttp10:
            result = "HTTP/1.0";
            break;

        case Version::kHttp11:
            result = "HTTP/1.1";
            break;

        default:
            break;
    }
    return result;
}

void HttpResponseImpl::generateBodyFromJson() const
{
    if (!jsonPtr_ || flagForSerializingJson_)
    {
        return;
    }
    flagForSerializingJson_ = true;
    if (app().isUnicodeEscapingUsedInJson() &&
        app().getFloatPrecisionInJson().first == 0)
    {
        bodyPtr_ = std::make_shared<HttpMessageStringBody>(
            detail::writeJsonFast(*jsonPtr_));
        return;
    }
    JsonValueWriteOptions options;
    options.emitUTF8 = !app().isUnicodeEscapingUsedInJson();
    const auto prec = app().getFloatPrecisionInJson();
    if (prec.first != 0)
    {
        options.precision = prec.first;
        options.precisionType =
            prec.second == "decimal"
                ? JsonValueWriteOptions::FloatPrecisionType::DecimalPlaces
                : JsonValueWriteOptions::FloatPrecisionType::SignificantDigits;
    }
    bodyPtr_ = std::make_shared<HttpMessageStringBody>(
        jsonPtr_->toJsonString(options));
}

HttpResponsePtr HttpResponse::newNotFoundResponse(const HttpRequestPtr &req)
{
    auto loop = ultrantor::EventLoop::getEventLoopOfCurrentThread();
    auto &resp = HttpAppFrameworkImpl::instance().getCustom404Page();
    if (resp)
    {
        return HttpResponsePtr{
            new HttpResponseImpl(*static_cast<HttpResponseImpl *>(resp.get()))};
    }
    else
    {
        if (HttpAppFrameworkImpl::instance().isUsingCustomErrorHandler())
        {
            return app().getCustomErrorHandler()(k404NotFound, req);
        }
        else if (loop && loop->index() < app().getThreadNum())
        {
            static std::once_flag threadOnce;
            static IOThreadStorage<HttpResponsePtr> thread404Pages;
            std::call_once(threadOnce, [req = req] {
                thread404Pages.init([req = req](drogon::HttpResponsePtr &resp,
                                                size_t ) {
                    HttpViewData data;
                    data.insert("version", drogon::getVersion());
                    resp = HttpResponse::newHttpViewResponse("drogon::NotFound",
                                                             data);
                    resp->setStatusCode(k404NotFound);
                    resp->setExpiredTime(0);
                });
            });
            LOG_TRACE << "Use cached 404 response";
            return thread404Pages.getThreadData();
        }
        else
        {
            HttpViewData data;
            data.insert("version", drogon::getVersion());
            auto notFoundResp =
                HttpResponse::newHttpViewResponse("drogon::NotFound", data);
            notFoundResp->setStatusCode(k404NotFound);
            return notFoundResp;
        }
    }
}

HttpResponsePtr HttpResponse::newRedirectionResponse(
    const std::string &location,
    HttpStatusCode status)
{
    auto res = acquireResponse();
    res->setStatusCode(status);
    res->redirect(location);
    AopAdvice::instance().passResponseCreationAdvices(res);
    return res;
}

HttpResponsePtr HttpResponse::newHttpViewResponse(const std::string &viewName,
                                                  const HttpViewData &data,
                                                  const HttpRequestPtr &req)
{
    return genHttpResponse(viewName, data, req);
}

HttpResponsePtr HttpResponse::newFileResponse(
    const unsigned char *pBuffer,
    size_t bufferLength,
    const std::string &attachmentFileName,
    ContentType type,
    const std::string &typeString)
{
    auto resp = acquireResponse();
    resp->setBody(
        std::string(reinterpret_cast<const char *>(pBuffer), bufferLength));
    resp->setStatusCode(k200OK);
    if (!typeString.empty())
    {
        if (type == CT_NONE)
            type = parseContentType(typeString);
        if (type == CT_NONE)
            type = CT_APPLICATION_OCTET_STREAM;
        static_cast<HttpResponse *>(resp.get())
            ->setContentTypeCodeAndCustomString(type,
                                                typeString.c_str(),
                                                typeString.size());
    }
    else if (type != CT_NONE)
    {
        resp->setContentTypeCode(type);
    }
    else if (!attachmentFileName.empty())
    {
        resp->setContentTypeCode(drogon::getContentType(attachmentFileName));
    }
    else
    {
        resp->setContentTypeCode(
            CT_APPLICATION_OCTET_STREAM);
    }
    if (!attachmentFileName.empty())
    {
        if (auto disposition =
                contentDispositionAttachment(attachmentFileName))
            resp->addHeader("Content-Disposition", *disposition);
    }
    AopAdvice::instance().passResponseCreationAdvices(resp);
    return resp;
}

HttpResponsePtr HttpResponse::newFileResponse(
    const std::string &fullPath,
    const std::string &attachmentFileName,
    ContentType type,
    const std::string &typeString,
    const HttpRequestPtr &req)
{
    return newFileResponse(
        fullPath, 0, 0, false, attachmentFileName, type, typeString, req);
}

HttpResponsePtr HttpResponse::newFileResponse(
    const std::string &fullPath,
    size_t offset,
    size_t length,
    bool setContentRange,
    const std::string &attachmentFileName,
    ContentType type,
    const std::string &typeString,
    const HttpRequestPtr &req)
{
    std::ifstream infile(utils::toNativePath(fullPath), std::ifstream::binary);
    LOG_TRACE << "send http file:" << fullPath << " offset " << offset
              << " length " << length;
    if (!infile)
    {
        auto resp = HttpResponse::newNotFoundResponse(req);
        return resp;
    }
    auto resp = acquireResponse();
    std::streambuf *pbuf = infile.rdbuf();
    size_t filesize =
        static_cast<size_t>(pbuf->pubseekoff(0, std::ifstream::end));
    if (offset > filesize || length > filesize ||
        offset + length > filesize)
    {
        resp->setStatusCode(k416RequestedRangeNotSatisfiable);
        if (setContentRange)
        {
            char buf[64];
            snprintf(buf, sizeof(buf), "bytes */%zu", filesize);
            resp->addHeader("Content-Range", std::string(buf));
        }
        return resp;
    }
    if (length == 0)
    {
        length = filesize - offset;
    }
    pbuf->pubseekoff(offset, std::ifstream::beg);

    if (HttpAppFrameworkImpl::instance().useSendfile() &&
        length > 200 * 1024)
    {
        resp->setSendfile(fullPath);
        resp->setSendfileRange(offset, length);
    }
    else
    {
        std::string str;
        str.resize(length);
        pbuf->sgetn(&str[0], length);
        resp->setBody(std::move(str));
        resp->setSendfileRange(offset, length);
    }
    if (length < filesize)
    {
        resp->setStatusCode(k206PartialContent);
    }
    else
    {
        resp->setStatusCode(k200OK);
    }
    if (type == CT_NONE)
    {
        if (!typeString.empty())
        {
            auto r = static_cast<HttpResponse *>(resp.get());
            if (type == CT_NONE)
                type = parseContentType(typeString);
            if (type == CT_NONE)
                type = CT_CUSTOM;
            r->setContentTypeCodeAndCustomString(type, typeString);
        }
        else if (!attachmentFileName.empty())
        {
            resp->setContentTypeCode(
                drogon::getContentType(attachmentFileName));
        }
        else
        {
            resp->setContentTypeCode(drogon::getContentType(fullPath));
        }
    }
    else
    {
        if (typeString.empty())
            resp->setContentTypeCode(type);
        else
        {
            auto r = static_cast<HttpResponse *>(resp.get());
            if (type == CT_NONE)
                type = parseContentType(typeString);
            if (type == CT_NONE)
                type = CT_CUSTOM;
            r->setContentTypeCodeAndCustomString(type, typeString);
        }
    }
    if (!attachmentFileName.empty())
    {
        if (auto disposition =
                contentDispositionAttachment(attachmentFileName))
            resp->addHeader("Content-Disposition", *disposition);
    }
    if (setContentRange && length > 0)
    {
        char buf[128];
        snprintf(buf,
                 sizeof(buf),
                 "bytes %zu-%zu/%zu",
                 offset,
                 offset + length - 1,
                 filesize);
        resp->addHeader("Content-Range", std::string(buf));
    }
    AopAdvice::instance().passResponseCreationAdvices(resp);
    return resp;
}

[[maybe_unused]] static HttpResponsePtr makeFileResponseFromFdKnownSize(
    int fd,
    size_t filesize,
    size_t offset,
    size_t length,
    bool setContentRange,
    const std::string &attachmentFileName,
    ContentType type,
    const std::string &typeString,
    const HttpRequestPtr &
)
{
#ifndef _WIN32
    LOG_TRACE << "send http file from fd:" << fd << " offset " << offset
              << " length " << length;
    if (offset > filesize || length > filesize ||
        offset + length > filesize)
    {
        close(fd);
        auto resp = acquireResponse();
        resp->setStatusCode(k416RequestedRangeNotSatisfiable);
        if (setContentRange)
        {
            char buf[64];
            snprintf(buf, sizeof(buf), "bytes */%zu", filesize);
            resp->addHeader("Content-Range", std::string(buf));
        }
        return resp;
    }
    if (length == 0)
    {
        length = filesize - offset;
    }
    auto resp = acquireResponse();
    if (HttpAppFrameworkImpl::instance().useSendfile() &&
        length > 200 * 1024)
    {
        resp->setSendfileFd(fd);
        resp->setSendfileRange(offset, length);
    }
    else
    {
        std::string str;
        str.resize(length);
        size_t done = 0;
        while (done < length)
        {
            auto n = pread(fd,
                           &str[done],
                           length - done,
                           static_cast<off_t>(offset + done));
            if (n > 0)
            {
                done += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
        close(fd);
        str.resize(done);
        length = done;
        resp->setBody(std::move(str));
        resp->setSendfileRange(offset, length);
    }
    if (length < filesize)
    {
        resp->setStatusCode(k206PartialContent);
    }
    else
    {
        resp->setStatusCode(k200OK);
    }
    if (type == CT_NONE)
    {
        if (!typeString.empty())
        {
            auto r = static_cast<HttpResponse *>(resp.get());
            type = parseContentType(typeString);
            if (type == CT_NONE)
                type = CT_CUSTOM;
            r->setContentTypeCodeAndCustomString(type, typeString);
        }
        else if (!attachmentFileName.empty())
        {
            resp->setContentTypeCode(
                drogon::getContentType(attachmentFileName));
        }
        else
        {
            resp->setContentTypeCode(CT_APPLICATION_OCTET_STREAM);
        }
    }
    else
    {
        if (typeString.empty())
            resp->setContentTypeCode(type);
        else
        {
            auto r = static_cast<HttpResponse *>(resp.get());
            if (type == CT_NONE)
                type = parseContentType(typeString);
            if (type == CT_NONE)
                type = CT_CUSTOM;
            r->setContentTypeCodeAndCustomString(type, typeString);
        }
    }
    if (!attachmentFileName.empty())
    {
        if (auto disposition =
                contentDispositionAttachment(attachmentFileName))
            resp->addHeader("Content-Disposition", *disposition);
    }
    if (setContentRange && length > 0)
    {
        char buf[128];
        snprintf(buf,
                 sizeof(buf),
                 "bytes %zu-%zu/%zu",
                 offset,
                 offset + length - 1,
                 filesize);
        resp->addHeader("Content-Range", std::string(buf));
    }
    AopAdvice::instance().passResponseCreationAdvices(resp);
    return resp;
#else
    (void)fd;
    (void)filesize;
    (void)offset;
    (void)length;
    (void)setContentRange;
    (void)attachmentFileName;
    (void)type;
    (void)typeString;
    return HttpResponse::newNotFoundResponse();
#endif
}

HttpResponsePtr HttpResponse::newFileResponseFromFd(
    int fd,
    size_t offset,
    size_t length,
    bool setContentRange,
    const std::string &attachmentFileName,
    ContentType type,
    const std::string &typeString,
    const HttpRequestPtr &req)
{
#ifndef _WIN32
    struct stat fileStat {};
    if (fd < 0 || fstat(fd, &fileStat) != 0 || !S_ISREG(fileStat.st_mode))
    {
        if (fd >= 0)
            close(fd);
        return HttpResponse::newNotFoundResponse(req);
    }
    return makeFileResponseFromFdKnownSize(
        fd,
        static_cast<size_t>(fileStat.st_size),
        offset,
        length,
        setContentRange,
        attachmentFileName,
        type,
        typeString,
        req);
#else
    // Take ownership of fd (as the POSIX path does) and close it; returning a
    // 404 without closing would leak the caller's descriptor.
    if (fd >= 0)
    {
        _close(fd);
    }
    (void)offset;
    (void)length;
    (void)setContentRange;
    (void)attachmentFileName;
    (void)type;
    (void)typeString;
    return HttpResponse::newNotFoundResponse(req);
#endif
}

HttpResponsePtr HttpResponse::newFileResponseFromFd(
    int fd,
    size_t fileSize,
    size_t offset,
    size_t length,
    bool setContentRange,
    const std::string &attachmentFileName,
    ContentType type,
    const std::string &typeString,
    const HttpRequestPtr &req)
{
#ifndef _WIN32
    if (fd < 0)
        return HttpResponse::newNotFoundResponse(req);
    return makeFileResponseFromFdKnownSize(fd,
                                           fileSize,
                                           offset,
                                           length,
                                           setContentRange,
                                           attachmentFileName,
                                           type,
                                           typeString,
                                           req);
#else
    // Take ownership of fd (as the POSIX path does) and close it.
    if (fd >= 0)
    {
        _close(fd);
    }
    (void)fileSize;
    (void)offset;
    (void)length;
    (void)setContentRange;
    (void)attachmentFileName;
    (void)type;
    (void)typeString;
    return HttpResponse::newNotFoundResponse(req);
#endif
}

HttpResponsePtr HttpResponse::newStreamResponse(
    const std::function<std::size_t(char *, std::size_t)> &callback,
    const std::string &attachmentFileName,
    ContentType type,
    const std::string &typeString,
    const HttpRequestPtr &
)
{
    LOG_TRACE << "send stream as "s
              << (attachmentFileName.empty() ? "raw data"s
                                             : "file: "s + attachmentFileName);
    if (!callback)
    {
        auto resp = HttpResponse::newNotFoundResponse();
        return resp;
    }
    auto resp = acquireResponse();
    resp->setStreamCallback(callback);
    resp->setStatusCode(k200OK);
    if (type == CT_NONE)
    {
        if (!typeString.empty())
        {
            auto r = static_cast<HttpResponse *>(resp.get());
            if (type == CT_NONE)
                type = parseContentType(typeString);
            if (type == CT_NONE)
                type = CT_CUSTOM;
            r->setContentTypeCodeAndCustomString(type, typeString);
        }
        else if (!attachmentFileName.empty())
        {
            resp->setContentTypeCode(
                drogon::getContentType(attachmentFileName));
        }
    }
    else
    {
        if (typeString.empty())
            resp->setContentTypeCode(type);
        else
        {
            auto r = static_cast<HttpResponse *>(resp.get());
            if (type == CT_NONE)
                type = parseContentType(typeString);
            if (type == CT_NONE)
                type = CT_CUSTOM;
            r->setContentTypeCodeAndCustomString(type, typeString);
        }
    }
    if (!attachmentFileName.empty())
    {
        if (auto disposition =
                contentDispositionAttachment(attachmentFileName))
            resp->addHeader("Content-Disposition", *disposition);
    }
    AopAdvice::instance().passResponseCreationAdvices(resp);
    return resp;
}

HttpResponsePtr HttpResponse::newAsyncStreamResponse(
    const std::function<void(ResponseStreamPtr)> &callback,
    bool disableKickoffTimeout)
{
    if (!callback)
    {
        auto resp = HttpResponse::newNotFoundResponse();
        return resp;
    }
    auto resp = acquireResponse();
    resp->setAsyncStreamCallback(callback, disableKickoffTimeout);
    resp->setStatusCode(k200OK);
    AopAdvice::instance().passResponseCreationAdvices(resp);
    return resp;
}

HttpResponsePtr HttpResponse::newOptionsResponse(
    const HttpRequestPtr &request,
    const std::function<bool(std::string_view)> &originValidator,
    bool allowNullOrigin,
    bool allowCredentials,
    bool allowPNA,
    std::optional<unsigned int> maxAgeSeconds,
    const std::optional<std::set<std::string_view>> &allowedHeaders)
{
    if (!request || (request->method() != HttpMethod::Options))
        return {};
    auto methods =
        request->attributes()->get<std::string>("drogon.corsMethods");
    if (methods.empty())
        methods = "OPTIONS";

    auto response = newHttpResponse(HttpStatusCode::k204NoContent,
                                    drogon::ContentType::CT_NONE);
    response->addHeader("Cache-Control"s, "no-store"s);
    response->addHeader("Vary"s, "Origin");
    if (!request->isCorsPreflightRequest())
    {
        response->addHeader("Allow", methods);
        return response;
    }
    std::string_view origin = drogon::utils::trim(request->getHeader("Origin"));
    if (origin.empty())
    {
        response->setStatusCode(HttpStatusCode::k400BadRequest);
        response->addHeader("X-Cors-Error",
                            "invalid empty Origin");
        return response;
    }
    if (drogon::utils::ci_equals(origin, "null") && !allowNullOrigin)
    {
        response->setStatusCode(HttpStatusCode::k403Forbidden);
        response->addHeader("X-Cors-Error",
                            "null Origin not allowed");
        return response;
    }
    if (originValidator && !originValidator(origin))
    {
        response->setStatusCode(HttpStatusCode::k403Forbidden);
        response->addHeader("X-Cors-Error",
                            "origin not allowed");
        return response;
    }
    response->addHeader("Access-Control-Allow-Origin", std::string(origin));
    response->addHeader("Access-Control-Allow-Methods", methods);
    auto acrMethod = drogon::utils::trim(
        request->getHeader("Access-Control-Request-Method"));
    if (acrMethod.empty())
    {
        response->setStatusCode(HttpStatusCode::k400BadRequest);
        response->addHeader(
            "X-Cors-Error",
            "invalid empty Access-Control-Request-Method");
        return response;
    }
    const auto allowedMethods = drogon::utils::splitStringView(methods, ",");
    if (std::find_if(allowedMethods.begin(),
                     allowedMethods.end(),
                     [&acrMethod](const std::string_view &method) {
                         return drogon::utils::ci_equals(method, acrMethod);
                     }) == allowedMethods.end())
    {
        response->setStatusCode(HttpStatusCode::k405MethodNotAllowed);
        response->addHeader("Allow",
                            methods);
        response->addHeader("X-Cors-Error",
                            "method not allowed: "s.append(
                                acrMethod));
        return response;
    }
    auto requestedHeaders = drogon::utils::splitStringViewToSet(
        request->getHeader("Access-Control-Request-Headers"), ",");
    if (allowedHeaders.has_value())
    {
        auto &validHeaders = allowedHeaders.value();
        if (requestedHeaders.empty())
            requestedHeaders = {validHeaders.begin(), validHeaders.end()};
        else
        {
            for (auto it = requestedHeaders.begin();
                 it != requestedHeaders.end();)
            {
                auto &reqHeader = *it;
                if (std::find_if(validHeaders.begin(),
                                 validHeaders.end(),
                                 [&reqHeader](const std::string_view &header) {
                                     return drogon::utils::ci_equals(
                                         reqHeader,
                                         drogon::utils::trim(header));
                                 }) != validHeaders.end())
                {
                    ++it;
                    continue;
                }
                response->setStatusCode(
                    HttpStatusCode::k403Forbidden);
                response->addHeader("X-Cors-Error",
                                    "disallowed header: "s.append(
                                        reqHeader));
                requestedHeaders = {validHeaders.begin(), validHeaders.end()};
                break;
            }
        }
    }
    if (!requestedHeaders.empty())
        response->addHeader("Access-Control-Allow-Headers",
                            drogon::utils::joinStringViews(requestedHeaders,
                                                           ","));
    if (response->statusCode() == HttpStatusCode::k403Forbidden)
        return response;
    if (allowCredentials)
        response->addHeader("Access-Control-Allow-Credentials", "true");
    if (allowPNA &&
        drogon::utils::ci_equals(request->getHeader(
                                     "Access-Control-Request-Private-Network"),
                                 "true"))
        response->addHeader("Access-Control-Allow-Private-Network", "true");
    if (maxAgeSeconds.has_value())
        response->addHeader("Access-Control-Max-Age",
                            std::to_string(maxAgeSeconds.value()));
    return response;
}

void HttpResponse::addCorsHeaders(
    const HttpRequestPtr &request,
    const std::set<std::string_view> &exposedHeaders,
    const std::optional<bool> &allowCredentials)
{
    if (!request || !request->isCorsRequest() ||
        request->isCorsPreflightRequest())
        return;
    auto vary = drogon::utils::splitStringViewToSet(getHeader("Vary"), ",");
    if (std::find_if(vary.begin(), vary.end(), [](const auto &val) {
            return drogon::utils::ci_equals(val, "Origin");
        }) == vary.end())
    {
        vary.insert("Origin");
        addHeader("Vary", drogon::utils::joinStringViews(vary, ","));
    }
    if (headers().find("access-control-allow-origin") == headers().end())
        addHeader("Access-Control-Allow-Origin",
                  std::string(
                      drogon::utils::trim(request->getHeader("Origin"))));
    if (!exposedHeaders.empty())
    {
        auto exposed = drogon::utils::splitStringViewToSet(
            getHeader("Access-Control-Expose-Headers"), ",");
        bool changed = false;
        for (auto &header : exposedHeaders)
        {
            if (std::find_if(exposed.begin(),
                             exposed.end(),
                             [&header](const auto &val) {
                                 return drogon::utils::ci_equals(val, header);
                             }) != exposed.end())
                continue;
            exposed.insert(header);
            changed = true;
        }
        if (changed)
            addHeader("Access-Control-Expose-Headers",
                      drogon::utils::joinStringViews(exposed, ","));
    }
    if (!allowCredentials.has_value())
        return;
    if (allowCredentials.value())
        addHeader("Access-Control-Allow-Credentials", "true");
    else
        removeHeader("Access-Control-Allow-Credentials");
}

namespace
{
std::string_view statusLinePrefix(Version version, int code)
{
    const bool http11 = version == Version::kHttp11;
    switch (code)
    {
        case 100: return http11 ? "HTTP/1.1 100 " : "HTTP/1.0 100 ";
        case 101: return http11 ? "HTTP/1.1 101 " : "HTTP/1.0 101 ";
        case 102: return http11 ? "HTTP/1.1 102 " : "HTTP/1.0 102 ";
        case 200: return http11 ? "HTTP/1.1 200 " : "HTTP/1.0 200 ";
        case 201: return http11 ? "HTTP/1.1 201 " : "HTTP/1.0 201 ";
        case 202: return http11 ? "HTTP/1.1 202 " : "HTTP/1.0 202 ";
        case 204: return http11 ? "HTTP/1.1 204 " : "HTTP/1.0 204 ";
        case 206: return http11 ? "HTTP/1.1 206 " : "HTTP/1.0 206 ";
        case 301: return http11 ? "HTTP/1.1 301 " : "HTTP/1.0 301 ";
        case 302: return http11 ? "HTTP/1.1 302 " : "HTTP/1.0 302 ";
        case 303: return http11 ? "HTTP/1.1 303 " : "HTTP/1.0 303 ";
        case 304: return http11 ? "HTTP/1.1 304 " : "HTTP/1.0 304 ";
        case 307: return http11 ? "HTTP/1.1 307 " : "HTTP/1.0 307 ";
        case 308: return http11 ? "HTTP/1.1 308 " : "HTTP/1.0 308 ";
        case 400: return http11 ? "HTTP/1.1 400 " : "HTTP/1.0 400 ";
        case 401: return http11 ? "HTTP/1.1 401 " : "HTTP/1.0 401 ";
        case 403: return http11 ? "HTTP/1.1 403 " : "HTTP/1.0 403 ";
        case 404: return http11 ? "HTTP/1.1 404 " : "HTTP/1.0 404 ";
        case 405: return http11 ? "HTTP/1.1 405 " : "HTTP/1.0 405 ";
        case 408: return http11 ? "HTTP/1.1 408 " : "HTTP/1.0 408 ";
        case 409: return http11 ? "HTTP/1.1 409 " : "HTTP/1.0 409 ";
        case 410: return http11 ? "HTTP/1.1 410 " : "HTTP/1.0 410 ";
        case 411: return http11 ? "HTTP/1.1 411 " : "HTTP/1.0 411 ";
        case 413: return http11 ? "HTTP/1.1 413 " : "HTTP/1.0 413 ";
        case 414: return http11 ? "HTTP/1.1 414 " : "HTTP/1.0 414 ";
        case 416: return http11 ? "HTTP/1.1 416 " : "HTTP/1.0 416 ";
        case 422: return http11 ? "HTTP/1.1 422 " : "HTTP/1.0 422 ";
        case 429: return http11 ? "HTTP/1.1 429 " : "HTTP/1.0 429 ";
        case 431: return http11 ? "HTTP/1.1 431 " : "HTTP/1.0 431 ";
        case 500: return http11 ? "HTTP/1.1 500 " : "HTTP/1.0 500 ";
        case 501: return http11 ? "HTTP/1.1 501 " : "HTTP/1.0 501 ";
        case 502: return http11 ? "HTTP/1.1 502 " : "HTTP/1.0 502 ";
        case 503: return http11 ? "HTTP/1.1 503 " : "HTTP/1.0 503 ";
        case 504: return http11 ? "HTTP/1.1 504 " : "HTTP/1.0 504 ";
        default: return {};
    }
}
}

void HttpResponseImpl::makeHeaderString(ultrantor::MsgBuffer &buffer)
{
    buffer.ensureWritableBytes(128);
    int len{0};
    const int effectiveCode =
        customStatusCode_ >= 0 ? customStatusCode_
                                : static_cast<int>(statusCode_);
    const std::string_view prefix = statusLinePrefix(version_, effectiveCode);
    if (!prefix.empty())
    {
        std::memcpy(buffer.beginWrite(), prefix.data(), prefix.size());
        len = static_cast<int>(prefix.size());
    }
    else if (version_ == Version::kHttp11)
    {
        len = snprintf(buffer.beginWrite(),
                       buffer.writableBytes(),
                       "HTTP/1.1 %d ",
                       effectiveCode);
    }
    else
    {
        len = snprintf(buffer.beginWrite(),
                       buffer.writableBytes(),
                       "HTTP/1.0 %d ",
                       effectiveCode);
    }

    buffer.hasWritten(len);

    if (!statusMessage_.empty())
        buffer.append(statusMessage_.data(), statusMessage_.length());
    buffer.append("\r\n");
    generateBodyFromJson();
    if (!passThrough_)
    {
        buffer.ensureWritableBytes(64);
        if (!contentLengthIsAllowed())
        {
            len = 0;
            if ((bodyPtr_ && bodyPtr_->length() > 0) ||
                !sendfileName_.empty() || streamCallback_ ||
                asyncStreamCallback_)
            {
                LOG_ERROR << "The body should be empty when the content-length "
                             "is not allowed!";
            }
        }
        else if (streamCallback_ || asyncStreamCallback_)
        {
            if (version_ != Version::kHttp10 &&
                headers_.find("content-length") == headers_.end())
            {
                LOG_DEBUG << "send stream with transfer-encoding chunked";
                headers_["transfer-encoding"] = "chunked";
            }
            len = 0;
        }
        else if (sendfileName_.empty())
        {
            auto bodyLength = bodyPtr_ ? bodyPtr_->length() : 0;
            char numBuf[32];
            const auto numResult =
                std::to_chars(numBuf, numBuf + sizeof(numBuf), bodyLength);
            buffer.append("content-length: ");
            buffer.append(numBuf,
                          static_cast<size_t>(numResult.ptr - numBuf));
            buffer.append("\r\n");
            len = 0;
        }
        else
        {
            auto bodyLength = sendfileRange_.second;
            char numBuf[32];
            const auto numResult =
                std::to_chars(numBuf, numBuf + sizeof(numBuf), bodyLength);
            buffer.append("content-length: ");
            buffer.append(numBuf,
                          static_cast<size_t>(numResult.ptr - numBuf));
            buffer.append("\r\n");
            len = 0;
        }
        buffer.hasWritten(len);
        if (headers_.find("connection") == headers_.end())
        {
            if (closeConnection_)
            {
                buffer.append("connection: close\r\n");
            }
            else if (version_ == Version::kHttp10)
            {
                buffer.append("connection: Keep-Alive\r\n");
            }
        }

        if (!contentTypeString_.empty())
        {
            buffer.append("content-type: ");
            buffer.append(contentTypeString_);
            buffer.append("\r\n");
        }
        if (HttpAppFrameworkImpl::instance().sendServerHeader())
        {
            buffer.append(
                HttpAppFrameworkImpl::instance().getServerHeaderString());
        }
    }

    for (auto it = headers_.begin(); it != headers_.end(); ++it)
    {
        buffer.append(it->first);
        buffer.append(": ");
        buffer.append(it->second);
        buffer.append("\r\n");
    }
}

void HttpResponseImpl::appendCookiesToBuffer(ultrantor::MsgBuffer &buffer)
{
    for (auto it = cookies_.begin(); it != cookies_.end(); ++it)
    {
        buffer.append(it->second.cookieString());
    }
}

void HttpResponseImpl::renderToBuffer(ultrantor::MsgBuffer &buffer)
{
    if (expriedTime_ >= 0)
    {
        auto strPtr = renderToBuffer();
        buffer.append(strPtr->peek(), strPtr->readableBytes());
        return;
    }

    if (!fullHeaderString_)
    {
        makeHeaderString(buffer);
    }
    else
    {
        buffer.append(*fullHeaderString_);
    }
    appendCookiesToBuffer(buffer);
    if (!passThrough_ &&
        drogon::HttpAppFrameworkImpl::instance().sendDateHeader())
    {
        buffer.append("date: ");
        buffer.append(utils::getHttpFullDateStr(ultrantor::Date::date()));
        buffer.append("\r\n\r\n");
    }
    else
    {
        buffer.append("\r\n");
    }
    if (bodyPtr_ && contentLengthIsAllowed())
        buffer.append(bodyPtr_->data(), bodyPtr_->length());
}

std::shared_ptr<ultrantor::MsgBuffer> HttpResponseImpl::renderToBuffer()
{
    if (expriedTime_ >= 0)
    {
        if (!passThrough_ &&
            drogon::HttpAppFrameworkImpl::instance().sendDateHeader())
        {
            if (datePos_ != static_cast<size_t>(-1))
            {
                auto now = ultrantor::Date::now();
                bool isDateChanged =
                    ((now.microSecondsSinceEpoch() /
                      ultrantor::Date::MICRO_SECONDS_PER_SEC) != httpStringDate_);
                assert(httpString_);
                if (isDateChanged)
                {
                    httpStringDate_ = now.microSecondsSinceEpoch() /
                                      ultrantor::Date::MICRO_SECONDS_PER_SEC;
                    auto newDate = utils::getHttpFullDate(now);
                    if (httpString_.unique())
                    {
                        memcpy((void *)&(*httpString_)[datePos_],
                               newDate,
                               httpFullDateStringLength);
                        return httpString_;
                    }
                    httpString_ =
                        std::make_shared<ultrantor::MsgBuffer>(*httpString_);
                    memcpy((void *)&(*httpString_)[datePos_],
                           newDate,
                           httpFullDateStringLength);
                    return httpString_;
                }

                return httpString_;
            }
        }
        else
        {
            if (httpString_)
                return httpString_;
        }
    }
    auto httpString = std::make_shared<ultrantor::MsgBuffer>(256);
    if (!fullHeaderString_)
    {
        makeHeaderString(*httpString);
    }
    else
    {
        httpString->append(*fullHeaderString_);
    }
    appendCookiesToBuffer(*httpString);
    if (!passThrough_ &&
        drogon::HttpAppFrameworkImpl::instance().sendDateHeader())
    {
        httpString->append("date: ");
        auto datePos = httpString->readableBytes();
        httpString->append(utils::getHttpFullDateStr(ultrantor::Date::date()));
        httpString->append("\r\n\r\n");
        datePos_ = datePos;
    }
    else
    {
        httpString->append("\r\n");
    }

    LOG_TRACE << "response(no body):"
              << std::string_view{httpString->peek(),
                                  httpString->readableBytes()};
    if (bodyPtr_ && contentLengthIsAllowed())
        httpString->append(bodyPtr_->data(), bodyPtr_->length());
    if (expriedTime_ >= 0)
    {
        httpString_ = httpString;
    }
    return httpString;
}

void HttpResponseImpl::renderHeaderForHeadMethod(ultrantor::MsgBuffer &buffer)
{
    if (!fullHeaderString_)
    {
        makeHeaderString(buffer);
    }
    else
    {
        buffer.append(*fullHeaderString_);
    }
    appendCookiesToBuffer(buffer);
    if (!passThrough_ &&
        drogon::HttpAppFrameworkImpl::instance().sendDateHeader())
    {
        buffer.append("date: ");
        buffer.append(utils::getHttpFullDate(ultrantor::Date::date()),
                      httpFullDateStringLength);
        buffer.append("\r\n\r\n");
    }
    else
    {
        buffer.append("\r\n");
    }
}

std::shared_ptr<ultrantor::MsgBuffer> HttpResponseImpl::
    renderHeaderForHeadMethod()
{
    auto httpString = std::make_shared<ultrantor::MsgBuffer>(256);
    renderHeaderForHeadMethod(*httpString);
    return httpString;
}

void HttpResponseImpl::appendToIovecs(std::vector<ultrantor::IoSlice> &out)
{
    if (expriedTime_ >= 0 || streamCallback_ || asyncStreamCallback_ ||
        !sendfileName_.empty())
    {
        auto httpString = renderToBuffer();
        if (httpString && httpString->readableBytes() > 0)
        {
            out.push_back(ultrantor::IoSlice{httpString->peek(),
                                           httpString->readableBytes()});
        }
        return;
    }
    ultrantor::IoSlice slices[2];
    const size_t sliceCount = appendToIovecs(slices, 2);
    for (size_t i = 0; i < sliceCount; ++i)
    {
        out.push_back(slices[i]);
    }
}

size_t HttpResponseImpl::appendToIovecs(ultrantor::IoSlice *out,
                                        size_t capacity)
{
    if (out == nullptr || capacity == 0 || streamCallback_ ||
        asyncStreamCallback_ || !sendfileName_.empty())
        return 0;
    if (expriedTime_ >= 0)
    {
        // Cached response: renderToBuffer() refreshes the Date header and
        // keeps the rendered bytes in httpString_, which the response object
        // keeps alive for the duration of the caller's send. Hand it to
        // writev as one slice instead of copying the whole response (and
        // allocating a MsgBuffer) on every cache hit.
        auto buf = renderToBuffer();
        if (!buf || buf->readableBytes() == 0)
            return 0;
        out[0] = ultrantor::IoSlice{buf->peek(), buf->readableBytes()};
        return 1;
    }
    iovHeaderBuffer_.retrieveAll();
    renderHeaderForHeadMethod(iovHeaderBuffer_);
    size_t sliceCount = 0;
    if (iovHeaderBuffer_.readableBytes() > 0)
    {
        out[sliceCount++] = ultrantor::IoSlice{iovHeaderBuffer_.peek(),
                                             iovHeaderBuffer_.readableBytes()};
    }
    if (bodyPtr_ && contentLengthIsAllowed() && bodyPtr_->length() > 0 &&
        sliceCount < capacity)
    {
        out[sliceCount++] =
            ultrantor::IoSlice{bodyPtr_->data(), bodyPtr_->length()};
    }
    return sliceCount;
}

bool HttpResponseImpl::addHeader(std::string_view line)
{
    auto [fieldView, valueView] = internal::parseHeaderLineSwar(
        line.data(), line.data() + line.size());
    if (valueView.data() == nullptr)
        return false;
    if (!isValidHeader(fieldView, valueView))
        return false;
    fullHeaderString_.reset();
    std::string field(fieldView);
    internal::lowercaseAsciiInPlace(field);
    while (!valueView.empty() &&
           (valueView.front() == ' ' || valueView.front() == '\t'))
        valueView.remove_prefix(1);
    while (!valueView.empty() &&
           (valueView.back() == ' ' || valueView.back() == '\t'))
        valueView.remove_suffix(1);
    std::string value(valueView);

    if (field == "set-cookie")
    {
        Cookie cookie;
        cookie.setHttpOnly(false);
        std::string_view remaining = value;
        internal::HeaderParameter parameter;
        size_t i = 0;
        while (internal::nextHeaderParameter(remaining, parameter))
        {
            if (parameter.name.empty() && !parameter.hasValue)
                continue;
            if (i++ == 0)
            {
                cookie.setKey(std::string(parameter.name));
                cookie.setValue(std::string(parameter.value));
            }
            else
            {
                if (utils::ci_equals(parameter.name, "path"))
                {
                    cookie.setPath(std::string(parameter.value));
                }
                else if (utils::ci_equals(parameter.name, "domain"))
                {
                    cookie.setDomain(std::string(parameter.value));
                }
                else if (utils::ci_equals(parameter.name, "expires"))
                {
                    cookie.setExpiresDate(
                        utils::getHttpDate(std::string(parameter.value)));
                }
                else if (utils::ci_equals(parameter.name, "secure"))
                {
                    cookie.setSecure(true);
                }
                else if (utils::ci_equals(parameter.name, "httponly"))
                {
                    cookie.setHttpOnly(true);
                }
                else if (utils::ci_equals(parameter.name, "samesite"))
                {
                    cookie.setSameSite(
                        cookie.convertString2SameSite(parameter.value));
                }
                else if (utils::ci_equals(parameter.name, "max-age"))
                {
                    const std::string_view maxAgeValue =
                        utils::trim(parameter.value);
                    int maxAge;
                    const char *begin = maxAgeValue.data();
                    const char *valueEnd = begin + maxAgeValue.size();
                    auto result = std::from_chars(begin, valueEnd, maxAge);
                    if (result.ptr == valueEnd)
                    {
                        if (result.ec == std::errc{})
                        {
                            cookie.setMaxAge(maxAge);
                        }
                        else if (result.ec == std::errc::result_out_of_range)
                        {
                            cookie.setMaxAge(
                                maxAgeValue.front() == '-'
                                    ? (std::numeric_limits<int>::min)()
                                    : (std::numeric_limits<int>::max)());
                        }
                    }
                }
            }
        }
        if (!cookie.key().empty() && isValidCookie(cookie))
        {
            cookies_[cookie.key()] = std::move(cookie);
        }
    }
    else
    {
        if (field == "connection")
        {
            auto it = headers_.find(field);
            if (it != headers_.end())
            {
                it->second.append(", ").append(value);
                return true;
            }
        }
        if (field == "transfer-encoding" || field == "content-length")
        {
            auto inserted =
                headers_.emplace(std::move(field), std::move(value));
            return inserted.second;
        }
        headers_[std::move(field)] = std::move(value);
    }
    return true;
}
void HttpResponseImpl::swap(HttpResponseImpl &that) noexcept
{
    using std::swap;
    headers_.swap(that.headers_);
    cookies_.swap(that.cookies_);
    swap(customStatusCode_, that.customStatusCode_);
    swap(statusCode_, that.statusCode_);
    swap(statusMessage_, that.statusMessage_);
    swap(ownedStatusMessage_, that.ownedStatusMessage_);
    swap(creationDate_, that.creationDate_);
    swap(version_, that.version_);
    swap(closeConnection_, that.closeConnection_);
    swap(closeConnectionSetByUser_, that.closeConnectionSetByUser_);
    bodyPtr_.swap(that.bodyPtr_);
    swap(expriedTime_, that.expriedTime_);
    swap(sendfileName_, that.sendfileName_);
    swap(sendfileFd_, that.sendfileFd_);
    swap(sendfileRange_, that.sendfileRange_);
    swap(streamCallback_, that.streamCallback_);
    swap(asyncStreamCallback_, that.asyncStreamCallback_);
    swap(asyncStreamDisableKickoff_, that.asyncStreamDisableKickoff_);
    jsonPtr_.swap(that.jsonPtr_);
    fullHeaderString_.swap(that.fullHeaderString_);
    swap(peerCertificate_, that.peerCertificate_);
    httpString_.swap(that.httpString_);
    swap(datePos_, that.datePos_);
    swap(httpStringDate_, that.httpStringDate_);
    swap(flagForParsingJson_, that.flagForParsingJson_);
    swap(flagForSerializingJson_, that.flagForSerializingJson_);
    swap(contentType_, that.contentType_);
    swap(flagForParsingContentType_, that.flagForParsingContentType_);
    swap(jsonParsingErrorPtr_, that.jsonParsingErrorPtr_);
    swap(contentTypeString_, that.contentTypeString_);
    swap(passThrough_, that.passThrough_);
    swap(allowCompression_, that.allowCompression_);
    iovHeaderBuffer_.retrieveAll();
    that.iovHeaderBuffer_.retrieveAll();
}

HttpResponseImpl::~HttpResponseImpl()
{
    closeSendfileFd();
}
HttpResponseImpl::HttpResponseImpl(const HttpResponseImpl &other)
    : HttpResponse(other),
      allowCompression_(other.allowCompression_),
      headers_(other.headers_),
      cookies_(other.cookies_),
      customStatusCode_(other.customStatusCode_),
      statusCode_(other.statusCode_),
      statusMessage_(other.statusMessage_),
      ownedStatusMessage_(other.ownedStatusMessage_),
      creationDate_(other.creationDate_),
      version_(other.version_),
      closeConnection_(other.closeConnection_),
      closeConnectionSetByUser_(other.closeConnectionSetByUser_),
      bodyPtr_(other.bodyPtr_),
      expriedTime_(other.expriedTime_),
      sendfileName_(other.sendfileName_),
      sendfileFd_(-1),
      sendfileRange_(other.sendfileRange_),
      streamCallback_(other.streamCallback_),
      asyncStreamCallback_(other.asyncStreamCallback_),
      asyncStreamDisableKickoff_(other.asyncStreamDisableKickoff_),
      jsonPtr_(other.jsonPtr_),
      fullHeaderString_(other.fullHeaderString_),
      peerCertificate_(other.peerCertificate_),
      httpString_(other.httpString_),
      datePos_(other.datePos_),
      httpStringDate_(other.httpStringDate_),
      flagForParsingJson_(other.flagForParsingJson_),
      flagForSerializingJson_(other.flagForSerializingJson_),
      contentType_(other.contentType_),
      flagForParsingContentType_(other.flagForParsingContentType_),
      jsonParsingErrorPtr_(other.jsonParsingErrorPtr_),
      contentTypeString_(other.contentTypeString_),
      passThrough_(other.passThrough_)
{
    dupSendfileFdFrom(other);
}

HttpResponseImpl &HttpResponseImpl::operator=(const HttpResponseImpl &other)
{
    if (this == &other)
    {
        return *this;
    }
    closeSendfileFd();
    allowCompression_ = other.allowCompression_;
    headers_ = other.headers_;
    cookies_ = other.cookies_;
    customStatusCode_ = other.customStatusCode_;
    statusCode_ = other.statusCode_;
    statusMessage_ = other.statusMessage_;
    ownedStatusMessage_ = other.ownedStatusMessage_;
    creationDate_ = other.creationDate_;
    version_ = other.version_;
    closeConnection_ = other.closeConnection_;
    closeConnectionSetByUser_ = other.closeConnectionSetByUser_;
    bodyPtr_ = other.bodyPtr_;
    expriedTime_ = other.expriedTime_;
    sendfileName_ = other.sendfileName_;
    sendfileRange_ = other.sendfileRange_;
    streamCallback_ = other.streamCallback_;
    asyncStreamCallback_ = other.asyncStreamCallback_;
    asyncStreamDisableKickoff_ = other.asyncStreamDisableKickoff_;
    jsonPtr_ = other.jsonPtr_;
    fullHeaderString_ = other.fullHeaderString_;
    peerCertificate_ = other.peerCertificate_;
    httpString_ = other.httpString_;
    datePos_ = other.datePos_;
    httpStringDate_ = other.httpStringDate_;
    flagForParsingJson_ = other.flagForParsingJson_;
    flagForSerializingJson_ = other.flagForSerializingJson_;
    contentType_ = other.contentType_;
    flagForParsingContentType_ = other.flagForParsingContentType_;
    jsonParsingErrorPtr_ = other.jsonParsingErrorPtr_;
    contentTypeString_ = other.contentTypeString_;
    passThrough_ = other.passThrough_;
    dupSendfileFdFrom(other);
    iovHeaderBuffer_.retrieveAll();
    return *this;
}

#ifndef _WIN32
namespace
{
// Path that re-opens an already-open descriptor for sendfile(). Linux exposes
// fds under /proc/self/fd; other POSIX systems (macOS/BSD) use /dev/fd. The
// previous hard-coded /proc path broke fd-based static responses on macOS.
std::string sendfileFdPath(int fd)
{
#if defined(__linux__)
    return "/proc/self/fd/" + std::to_string(fd);
#else
    return "/dev/fd/" + std::to_string(fd);
#endif
}
}  // namespace
#endif

void HttpResponseImpl::dupSendfileFdFrom(const HttpResponseImpl &other)
{
#ifndef _WIN32
    if (other.sendfileFd_ < 0)
    {
        return;
    }
    int dupFd = ::fcntl(other.sendfileFd_, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0)
    {
        LOG_ERROR << "HttpResponseImpl copy: dup of sendfile fd failed "
                     "(errno="
                  << errno << "); sendfile cleared on the copy";
        sendfileName_.clear();
        sendfileRange_ = SendfileRange{0, 0};
        sendfileFd_ = -1;
        return;
    }
    sendfileFd_ = dupFd;
    sendfileName_ = sendfileFdPath(dupFd);
#else
    (void)other;
    sendfileFd_ = -1;
    sendfileName_.clear();
    sendfileRange_ = SendfileRange{0, 0};
#endif
}

void HttpResponseImpl::closeSendfileFd()
{
#ifndef _WIN32
    if (sendfileFd_ >= 0)
    {
        close(sendfileFd_);
        sendfileFd_ = -1;
    }
#endif
}

void HttpResponseImpl::setSendfile(const std::string &filename)
{
    closeSendfileFd();
    sendfileName_ = filename;
}

void HttpResponseImpl::setSendfileFd(int fd)
{
    closeSendfileFd();
    sendfileFd_ = fd;
#ifndef _WIN32
    sendfileName_ = sendfileFdPath(fd);
#else
    sendfileName_.clear();
#endif
}

void HttpResponseImpl::clear()
{
    statusCode_ = kUnknown;
    customStatusCode_ = -1;
    version_ = Version::kHttp11;
    statusMessage_ = std::string_view{};
    ownedStatusMessage_.reset();
    closeConnection_ = false;
    closeConnectionSetByUser_ = false;
    passThrough_ = false;
    allowCompression_ = true;
    asyncStreamDisableKickoff_ = false;
    creationDate_ = ultrantor::Date::now();
    peerCertificate_.reset();
    contentType_ = CT_TEXT_PLAIN;
    contentTypeString_ = "text/html; charset=utf-8";
    flagForSerializingJson_ = true;
    invalidateRenderCache();
    jsonParsingErrorPtr_.reset();
    closeSendfileFd();
    sendfileName_.clear();
    sendfileRange_ = SendfileRange{0, 0};
    if (streamCallback_)
    {
        LOG_TRACE << "Cleanup HttpResponse stream callback";
        streamCallback_(nullptr, 0);
        streamCallback_ = {};
    }
    if (asyncStreamCallback_)
    {
        asyncStreamCallback_ = {};
    }
    headers_.clear();
    cookies_.clear();
    iovHeaderBuffer_.retrieveAll();
    bodyPtr_.reset();
    jsonPtr_.reset();
    expriedTime_ = -1;
    flagForParsingContentType_ = false;
    flagForParsingJson_ = false;
}

namespace
{
// Bounded, log-safe preview of a response body for diagnostics: truncated and
// with control characters (including CR/LF) replaced by spaces, so a malformed
// body cannot forge log lines, flood the log, or exfiltrate its full contents.
std::string logBodyPreview(std::string_view body)
{
    constexpr size_t kMaxPreviewBytes = 256;
    const size_t n =
        body.size() < kMaxPreviewBytes ? body.size() : kMaxPreviewBytes;
    std::string out;
    out.reserve(n + 16);
    for (size_t i = 0; i < n; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(body[i]);
        out.push_back((c < 0x20 || c == 0x7F) ? ' ' : static_cast<char>(c));
    }
    if (body.size() > kMaxPreviewBytes)
    {
        out.append("...(truncated)");
    }
    return out;
}
}  // namespace

void HttpResponseImpl::parseJson() const
{
    if (bodyPtr_)
    {
        jsonPtr_ = std::make_shared<JsonValue>();
        drogon::detail::JsonicParseOptions options;
        const size_t stackLimit = drogon::app().getJsonParserStackLimit();
        if (stackLimit != 0)
        {
            options.maxDepth = stackLimit;
        }
        JsonValue value;
        std::string error;
        if (drogon::detail::tryParseJsonFast(bodyPtr_->getString(),
                                             value,
                                             &error,
                                             options))
        {
            *jsonPtr_ = std::move(value);
            jsonParsingErrorPtr_.reset();
            return;
        }
        LOG_ERROR << error;
        LOG_ERROR << "body: " << logBodyPreview(bodyPtr_->getString());
        jsonPtr_.reset();
        jsonParsingErrorPtr_ =
            std::make_shared<std::string>(std::move(error));
    }
    else
    {
        jsonPtr_.reset();
        jsonParsingErrorPtr_ =
            std::make_shared<std::string>("empty response body");
    }
}

bool HttpResponseImpl::shouldBeCompressed() const
{
    if (!allowCompression_)
    {
        return false;
    }

    if (streamCallback_ || asyncStreamCallback_ || !sendfileName_.empty() ||
        contentType() >= CT_APPLICATION_OCTET_STREAM ||
        getBody().length() < 1024 ||
        !(getHeaderBy("content-encoding").empty()) || !contentLengthIsAllowed())
    {
        return false;
    }
    return true;
}

void HttpResponseImpl::setContentTypeString(const char *typeString,
                                            size_t typeStringLength)
{
    std::string sv(typeString, typeStringLength);
    if (!isValidHeader("content-type", sv))
    {
        LOG_ERROR << "Invalid characters in content-type, ignored";
        return;
    }
    auto contentType = parseContentType(sv);
    if (contentType == CT_NONE)
        contentType = CT_CUSTOM;
    contentType_ = contentType;
    contentTypeString_ = std::string(sv);
    flagForParsingContentType_ = true;
}
