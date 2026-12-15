#include "MeilisearchClientImpl.h"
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
size_t estimateJsonPayloadBytes(const std::vector<JsonValue> &values)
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
constexpr size_t kMaxDocuments = 100000;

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
            throw MeilisearchException(MeilisearchErrorCode::kTimeout, msg);
        case ReqResult::NetworkFailure:
        case ReqResult::BadServerAddress:
        case ReqResult::HandshakeError:
        case ReqResult::InvalidCertificate:
        case ReqResult::EncryptionFailure:
            throw MeilisearchException(MeilisearchErrorCode::kConnection, msg);
        case ReqResult::BadResponse:
            throw MeilisearchException(MeilisearchErrorCode::kServerError, msg);
        default:
            throw MeilisearchException(MeilisearchErrorCode::kUnknown, msg);
    }
}

MeilisearchException invalidArgument(const std::string &message)
{
    return MeilisearchException(MeilisearchErrorCode::kInvalidArgument,
                                message);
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

std::string indexPath(const std::string &uid)
{
    requireName(uid, "index uid");
    return "/indexes/" + segment(uid);
}

std::string bodyJson(const JsonValue &value)
{
    JsonValueWriteOptions options;
    options.emitUTF8 = true;
    return value.toJsonString(options);
}
}

std::shared_ptr<MeilisearchClient> MeilisearchClient::newMeilisearchClient(
    const std::string &baseUrl, const MeilisearchOptions &options)
{
    return std::make_shared<MeilisearchClientImpl>(baseUrl, options);
}

MeilisearchClientImpl::MeilisearchClientImpl(std::string baseUrl,
                                             MeilisearchOptions options)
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
            "Meilisearch baseUrl must start with http:// or https://");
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
            "Meilisearch baseUrl must be an origin like "
            "http://host:7700 (no path or userinfo)");
    }
    if (!std::isfinite(options_.timeout) || options_.timeout <= 0)
    {
        throw invalidArgument("Meilisearch timeout must be positive");
    }
    if (hasControlChar(options_.apiKey) ||
        hasControlChar(options_.apiKeyHeader) ||
        hasControlChar(options_.apiKeyScheme) ||
        options_.apiKeyHeader.empty())
    {
        throw invalidArgument("invalid Meilisearch credentials");
    }
    try
    {
        httpClient_ = HttpClient::newHttpClient(baseUrl_,
                                                options_.loop,
                                                options_.validateCert);
    }
    catch (const std::exception &e)
    {
        throw MeilisearchException(
            MeilisearchErrorCode::kConnection,
            std::string("failed to create HTTP client: ") + e.what());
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

MeilisearchClientImpl::~MeilisearchClientImpl() = default;

void MeilisearchClientImpl::runOp(
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback,
    const Operation &operation)
{
    MeilisearchResult result;
    std::optional<MeilisearchException> error;
    try
    {
        result = operation();
        result.setOk(true);
    }
    catch (const MeilisearchException &e)
    {
        error = e;
    }
    catch (const std::exception &e)
    {
        error = MeilisearchException(MeilisearchErrorCode::kInternalError,
                                     e.what());
    }
    catch (...)
    {
        error = MeilisearchException(
            MeilisearchErrorCode::kInternalError,
            "unknown error during Meilisearch operation");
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

void MeilisearchClientImpl::launch(
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback,
    Operation operation,
    size_t payloadBytes)
{
    const bool counted = options_.maxInFlight > 0;
    if (counted && inFlightOps_.fetch_add(1) >= options_.maxInFlight)
    {
        inFlightOps_.fetch_sub(1);
        if (exceptionCallback)
        {
            exceptionCallback(MeilisearchException(
                MeilisearchErrorCode::kOverloaded,
                "Meilisearch operation rejected: maxInFlight reached"));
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
            onRejected(MeilisearchException(
                MeilisearchErrorCode::kOverloaded,
                "Meilisearch operation rejected: shared worker pool is "
                "overloaded"));
        }
    }
}

void MeilisearchClientImpl::appendQuery(HttpRequestPtr &req,
                                        const std::string &key,
                                        const std::string &value) const
{
    req->setQueryParameter(key, value);
}

MeilisearchResult MeilisearchClientImpl::doRequest(HttpMethod method,
                                                   const std::string &path,
                                                   const std::string &body)
{
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(method);
    req->setPath(path);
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
        throw MeilisearchException(MeilisearchErrorCode::kServerError,
                                   "Meilisearch HTTP " +
                                       std::to_string(status) + ": " +
                                       excerpt(resp->body()),
                                   status);
    }
    MeilisearchResult result;
    result.setHttpStatusCode(status);
    const std::string_view text = resp->body();
    if (!text.empty())
    {
        JsonValue value;
        std::string errs;
        if (!JsonValue::tryParse(text, value, &errs))
        {
            throw MeilisearchException(
                MeilisearchErrorCode::kConversionError,
                "invalid JSON in Meilisearch response: " + excerpt(errs));
        }
        result.setBody(std::move(value));
    }
    result.setOk(true);
    return result;
}

void MeilisearchClientImpl::ping(
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this]() { return doRequest(Get, "/health", ""); });
}
void MeilisearchClientImpl::health(
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this]() { return doRequest(Get, "/health", ""); });
}
void MeilisearchClientImpl::createIndex(
    const std::string &uid,
    const std::string &primaryKey,
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, uid, primaryKey]() {
               requireName(uid, "index uid");
               JsonValue body(JsonValue::Type::Object);
               body.insertOrAssign("uid", JsonValue(uid));
               if (!primaryKey.empty())
               {
                   body.insertOrAssign("primaryKey", JsonValue(primaryKey));
               }
               return doRequest(Post, "/indexes", bodyJson(body));
           });
}
void MeilisearchClientImpl::getIndex(
    const std::string &uid,
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, uid]() { return doRequest(Get, indexPath(uid), ""); });
}
void MeilisearchClientImpl::deleteIndex(
    const std::string &uid,
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, uid]() { return doRequest(Delete, indexPath(uid), ""); });
}
void MeilisearchClientImpl::indexDocuments(
    const std::string &uid,
    const std::vector<JsonValue> &documents,
    const std::string &primaryKey,
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, uid, documents, primaryKey]() {
               if (documents.empty() || documents.size() > kMaxDocuments)
               {
                   throw invalidArgument(
                       "indexDocuments needs between 1 and 100000 documents");
               }
               auto req = HttpRequest::newHttpRequest();
               req->setMethod(Post);
               req->setPath(indexPath(uid) + "/documents");
               if (!primaryKey.empty())
               {
                   appendQuery(req, "primaryKey", primaryKey);
               }
               JsonValue body(JsonValue::Type::Array);
               for (const auto &document : documents)
               {
                   body.append(document);
               }
               req->setBody(bodyJson(body));
               req->setContentTypeString(
                   std::string_view("application/json"));
               auto [res, resp] =
                   httpClient_->sendRequest(req, options_.timeout);
               if (res != ReqResult::Ok || !resp)
               {
                   throwForTransport(res == ReqResult::Ok
                                         ? ReqResult::NetworkFailure
                                         : res);
               }
               const int status = static_cast<int>(resp->statusCode());
               if (status >= 400)
               {
                   throw MeilisearchException(
                       MeilisearchErrorCode::kServerError,
                       "Meilisearch HTTP " + std::to_string(status) + ": " +
                           excerpt(resp->body()),
                       status);
               }
               MeilisearchResult result;
               result.setHttpStatusCode(status);
               const std::string_view text = resp->body();
               if (!text.empty())
               {
                   JsonValue value;
                   std::string errs;
                   if (!JsonValue::tryParse(text, value, &errs))
                   {
                       throw MeilisearchException(
                           MeilisearchErrorCode::kConversionError,
                           "invalid JSON in Meilisearch response: " +
                               excerpt(errs));
                   }
                   result.setBody(std::move(value));
               }
               result.setOk(true);
               return result;
           },
           estimateJsonPayloadBytes(documents) + uid.size() +
               primaryKey.size());
}
void MeilisearchClientImpl::getDocument(
    const std::string &uid,
    const std::string &id,
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, uid, id]() {
               requireName(id, "document id");
               return doRequest(
                   Get, indexPath(uid) + "/documents/" + segment(id), "");
           });
}
void MeilisearchClientImpl::deleteDocument(
    const std::string &uid,
    const std::string &id,
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, uid, id]() {
               requireName(id, "document id");
               return doRequest(
                   Delete, indexPath(uid) + "/documents/" + segment(id), "");
           });
}
void MeilisearchClientImpl::deleteDocuments(
    const std::string &uid,
    const JsonValue &ids,
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, uid, ids]() {
               if (!ids.isArray() || ids.empty())
               {
                   throw invalidArgument(
                       "deleteDocuments needs a non-empty id array");
               }
               return doRequest(
                   Post, indexPath(uid) + "/documents/delete", bodyJson(ids));
           },
           estimateJsonPayloadBytes(ids) + uid.size());
}
void MeilisearchClientImpl::search(
    const std::string &uid,
    const JsonValue &query,
    MeilisearchResultCallback &&resultCallback,
    MeilisearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, uid, query]() {
               return doRequest(Post, indexPath(uid) + "/search",
                                bodyJson(query));
           },
           estimateJsonPayloadBytes(query) + uid.size());
}

}
}
