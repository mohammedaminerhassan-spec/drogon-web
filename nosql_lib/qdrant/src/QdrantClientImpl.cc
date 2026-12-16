#include "QdrantClientImpl.h"
#include "../../BoundedExecutor.h"

#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <thread>
#include <utility>

namespace drogon
{
namespace nosql
{
namespace
{
constexpr size_t kMaxErrorExcerpt = 512;
// Payload byte estimate for BoundedExecutor byte admission. Estimate
// only: ~64 bytes per JsonValue node plus string/key bytes, explicit
// stack (no recursion), saturated above the executor limit.
size_t estimateJsonPayloadBytes(const JsonValue &value)
{
    constexpr size_t kSaturation = 256 * 1024 * 1024;
    size_t total = 0;
    std::vector<const JsonValue *> stack;
    stack.push_back(&value);
    while (!stack.empty())
    {
        const JsonValue *node = stack.back();
        stack.pop_back();
        total += 64;
        if (total >= kSaturation)
        {
            return total;
        }
        if (node->isString())
        {
            total += node->asStringView().size();
        }
        else if (node->isObject())
        {
            for (const auto &member : node->members())
            {
                total += member.first.size();
                stack.push_back(&member.second);
            }
        }
        else if (node->isArray())
        {
            for (const auto &element : node->elements())
            {
                stack.push_back(&element);
            }
        }
    }
    return total;
}
// Vector overload kept for batch-payload accounting; the current call
// sites pass single JsonValue payloads (the scalar overload above).
[[maybe_unused]] size_t estimateJsonPayloadBytes(
    const std::vector<JsonValue> &values)
{
    size_t total = 0;
    for (const auto &value : values)
    {
        total += estimateJsonPayloadBytes(value);
        if (total >= 256 * 1024 * 1024)
        {
            break;
        }
    }
    return total;
}

std::string excerpt(std::string_view body)
{
    if (body.size() > kMaxErrorExcerpt)
    {
        body = body.substr(0, kMaxErrorExcerpt);
    }
    return std::string(body);
}

[[noreturn]] void throwForTransport(ReqResult res)
{
    auto msg = std::string(to_string_view(res));
    switch (res)
    {
        case ReqResult::Timeout:
            throw QdrantException(QdrantErrorCode::kTimeout, msg);
        case ReqResult::NetworkFailure:
        case ReqResult::BadServerAddress:
        case ReqResult::HandshakeError:
        case ReqResult::InvalidCertificate:
        case ReqResult::EncryptionFailure:
            throw QdrantException(QdrantErrorCode::kConnection, msg);
        case ReqResult::BadResponse:
            throw QdrantException(QdrantErrorCode::kServerError, msg);
        default:
            throw QdrantException(QdrantErrorCode::kUnknown, msg);
    }
}

QdrantException invalidArgument(const std::string &message)
{
    return QdrantException(QdrantErrorCode::kInvalidArgument, message);
}

bool hasControlChar(const std::string &s)
{
    for (unsigned char c : s)
    {
        if (c < 0x20 || c == 0x7f)
        {
            return true;
        }
    }
    return false;
}

void requireName(const std::string &name, const char *what)
{
    if (name.empty() || hasControlChar(name))
    {
        throw invalidArgument(std::string("invalid ") + what + " name");
    }
}

std::string segment(const std::string &name)
{
    return drogon::utils::urlEncodeComponent(name);
}

std::string collectionPath(const std::string &name)
{
    requireName(name, "collection");
    return "/collections/" + segment(name);
}

std::string bodyJson(const JsonValue &value)
{
    JsonValueWriteOptions options;
    options.emitUTF8 = true;
    return value.toJsonString(options);
}
}

std::shared_ptr<QdrantClient> QdrantClient::newQdrantClient(
    const std::string &baseUrl, const QdrantOptions &options)
{
    return std::make_shared<QdrantClientImpl>(baseUrl, options);
}

QdrantClientImpl::QdrantClientImpl(std::string baseUrl, QdrantOptions options)
    : baseUrl_(std::move(baseUrl)), options_(std::move(options))
{
    auto lowerPrefix = [this](const char *prefix) {
        const size_t n = std::strlen(prefix);
        if (baseUrl_.size() < n)
        {
            return false;
        }
        for (size_t i = 0; i < n; ++i)
        {
            if (std::tolower(static_cast<unsigned char>(baseUrl_[i])) !=
                prefix[i])
            {
                return false;
            }
        }
        return true;
    };
    size_t schemeLen = 0;
    if (lowerPrefix("https://"))
    {
        schemeLen = 8;
    }
    else if (lowerPrefix("http://"))
    {
        schemeLen = 7;
    }
    else
    {
        throw invalidArgument(
            "Qdrant baseUrl must start with http:// or https://");
    }
    while (baseUrl_.size() > schemeLen && baseUrl_.back() == '/')
    {
        baseUrl_.pop_back();
    }
    const std::string authority = baseUrl_.substr(schemeLen);
    if (authority.empty() ||
        authority.find_first_of("/?#@") != std::string::npos)
    {
        throw invalidArgument(
            "Qdrant baseUrl must be an origin like http://host:6333 "
            "(no path or userinfo)");
    }
    if (!std::isfinite(options_.timeout) || options_.timeout <= 0)
    {
        throw invalidArgument("Qdrant timeout must be positive");
    }
    if (hasControlChar(options_.apiKey) ||
        hasControlChar(options_.apiKeyHeader) ||
        hasControlChar(options_.apiKeyScheme) ||
        options_.apiKeyHeader.empty())
    {
        throw invalidArgument("invalid Qdrant credentials");
    }
    try
    {
        httpClient_ = HttpClient::newHttpClient(baseUrl_,
                                                options_.loop,
                                                options_.validateCert);
    }
    catch (const std::exception &e)
    {
        throw QdrantException(QdrantErrorCode::kConnection,
                              std::string("failed to create HTTP client: ") +
                                  e.what());
    }
    if (!options_.apiKey.empty())
    {
        const std::string value = options_.apiKeyScheme.empty()
                                      ? options_.apiKey
                                      : options_.apiKeyScheme + " " +
                                            options_.apiKey;
        httpClient_->addHeader(options_.apiKeyHeader, value);
    }
    for (const auto &[field, value] : options_.headers)
    {
        httpClient_->addHeader(field, value);
    }
    if (options_.maxResponseBytes > 0)
    {
        httpClient_->setMaxResponseBodySize(options_.maxResponseBytes);
    }
    httpClient_->setMaxPooledConnections(options_.poolSize);
}

QdrantClientImpl::~QdrantClientImpl() = default;

void QdrantClientImpl::runOp(QdrantResultCallback &&resultCallback,
                             QdrantExceptionCallback &&exceptionCallback,
                             const Operation &operation)
{
    QdrantResult result;
    std::optional<QdrantException> error;
    try
    {
        result = operation();
        result.setOk(true);
    }
    catch (const QdrantException &e)
    {
        error = e;
    }
    catch (const std::exception &e)
    {
        error = QdrantException(QdrantErrorCode::kInternalError, e.what());
    }
    catch (...)
    {
        error = QdrantException(QdrantErrorCode::kInternalError,
                                "unknown error during Qdrant operation");
    }
    if (error)
    {
        if (exceptionCallback)
        {
            exceptionCallback(*error);
        }
    }
    else if (resultCallback)
    {
        resultCallback(result);
    }
}

void QdrantClientImpl::launch(QdrantResultCallback &&resultCallback,
                              QdrantExceptionCallback &&exceptionCallback,
                              Operation operation,
                size_t payloadBytes)
{
    const bool counted = options_.maxInFlight > 0;
    if (counted && inFlightOps_.fetch_add(1) >= options_.maxInFlight)
    {
        inFlightOps_.fetch_sub(1);
        if (exceptionCallback)
        {
            exceptionCallback(QdrantException(
                QdrantErrorCode::kOverloaded,
                "Qdrant operation rejected: maxInFlight reached"));
        }
        return;
    }
    auto self = shared_from_this();
    auto onRejected = exceptionCallback;
    const bool submitted = sharedBoundedExecutor().trySubmit(
        [self,
         counted,
         resultCallback = std::move(resultCallback),
         exceptionCallback = std::move(exceptionCallback),
         operation = std::move(operation)]() mutable {
            try
            {
                self->runOp(std::move(resultCallback),
                            std::move(exceptionCallback), operation);
            }
            catch (...)
            {
            }
            if (counted)
            {
                self->inFlightOps_.fetch_sub(1);
            }
        },
        payloadBytes);
    if (!submitted)
    {
        if (counted)
        {
            inFlightOps_.fetch_sub(1);
        }
        if (onRejected)
        {
            onRejected(QdrantException(
                QdrantErrorCode::kOverloaded,
                "Qdrant operation rejected: shared worker pool is "
                "overloaded"));
        }
    }
}

QdrantResult QdrantClientImpl::doRequest(
    HttpMethod method,
    const std::string &path,
    const std::string &body,
    const std::vector<std::pair<std::string, std::string>> &query)
{
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(method);
    req->setPath(path);
    for (const auto &[key, value] : query)
    {
        req->setQueryParameter(key, value);
    }
    if (!body.empty())
    {
        req->setBody(body);
        req->setContentTypeString(std::string_view("application/json"));
    }
    auto [res, resp] = httpClient_->sendRequest(req, options_.timeout);
    if (res != ReqResult::Ok || !resp)
    {
        throwForTransport(res == ReqResult::Ok ? ReqResult::NetworkFailure
                                                : res);
    }
    const int status = static_cast<int>(resp->statusCode());
    if (status >= 400)
    {
        throw QdrantException(QdrantErrorCode::kServerError,
                              "Qdrant HTTP " + std::to_string(status) + ": " +
                                  excerpt(resp->body()),
                              status);
    }
    QdrantResult result;
    result.setHttpStatusCode(status);
    const std::string_view text = resp->body();
    if (!text.empty())
    {
        JsonValue value;
        std::string errs;
        if (!JsonValue::tryParse(text, value, &errs))
        {
            throw QdrantException(QdrantErrorCode::kConversionError,
                                  "invalid JSON in Qdrant response: " +
                                      excerpt(errs));
        }
        result.setBody(std::move(value));
    }
    result.setOk(true);
    return result;
}

void QdrantClientImpl::ping(QdrantResultCallback &&resultCallback,
                            QdrantExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this]() { return doRequest(Get, "/healthz", ""); });
}
void QdrantClientImpl::createCollection(
    const std::string &name,
    const JsonValue &config,
    QdrantResultCallback &&resultCallback,
    QdrantExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, name, config]() {
               return doRequest(Put, collectionPath(name), bodyJson(config));
           },
           estimateJsonPayloadBytes(config) + name.size());
}
void QdrantClientImpl::deleteCollection(
    const std::string &name,
    QdrantResultCallback &&resultCallback,
    QdrantExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, name]() { return doRequest(Delete, collectionPath(name), ""); });
}
void QdrantClientImpl::getCollection(
    const std::string &name,
    QdrantResultCallback &&resultCallback,
    QdrantExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, name]() { return doRequest(Get, collectionPath(name), ""); });
}
void QdrantClientImpl::upsertPoints(
    const std::string &collection,
    const JsonValue &points,
    QdrantResultCallback &&resultCallback,
    QdrantExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection, points]() {
               if (!points.isArray() || points.empty())
               {
                   throw invalidArgument(
                       "upsertPoints needs a non-empty points array");
               }
               JsonValue body(JsonValue::Type::Object);
               body.insertOrAssign("points", points);
               return doRequest(Put, collectionPath(collection) + "/points",
                                bodyJson(body), {{"wait", "true"}});
           },
           estimateJsonPayloadBytes(points) + collection.size());
}
void QdrantClientImpl::searchPoints(
    const std::string &collection,
    const JsonValue &query,
    QdrantResultCallback &&resultCallback,
    QdrantExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection, query]() {
               return doRequest(Post,
                                collectionPath(collection) + "/points/search",
                                bodyJson(query));
           },
           estimateJsonPayloadBytes(query) + collection.size());
}
void QdrantClientImpl::deletePoints(
    const std::string &collection,
    const JsonValue &ids,
    QdrantResultCallback &&resultCallback,
    QdrantExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection, ids]() {
               if (!ids.isArray() || ids.empty())
               {
                   throw invalidArgument(
                       "deletePoints needs a non-empty id array");
               }
               JsonValue body(JsonValue::Type::Object);
               body.insertOrAssign("points", ids);
               return doRequest(Post,
                                collectionPath(collection) + "/points/delete",
                                bodyJson(body), {{"wait", "true"}});
           },
           estimateJsonPayloadBytes(ids) + collection.size());
}
void QdrantClientImpl::scrollPoints(
    const std::string &collection,
    const JsonValue &query,
    QdrantResultCallback &&resultCallback,
    QdrantExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection, query]() {
               return doRequest(Post,
                                collectionPath(collection) + "/points/scroll",
                                bodyJson(query));
           },
           estimateJsonPayloadBytes(query) + collection.size());
}

}
}
