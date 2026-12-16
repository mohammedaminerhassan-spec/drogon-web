#include "MilvusClientImpl.h"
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
            throw MilvusException(MilvusErrorCode::kTimeout, msg);
        case ReqResult::NetworkFailure:
        case ReqResult::BadServerAddress:
        case ReqResult::HandshakeError:
        case ReqResult::InvalidCertificate:
        case ReqResult::EncryptionFailure:
            throw MilvusException(MilvusErrorCode::kConnection, msg);
        case ReqResult::BadResponse:
            throw MilvusException(MilvusErrorCode::kServerError, msg);
        default:
            throw MilvusException(MilvusErrorCode::kUnknown, msg);
    }
}

MilvusException invalidArgument(const std::string &message)
{
    return MilvusException(MilvusErrorCode::kInvalidArgument, message);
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

std::string bodyJson(const JsonValue &value)
{
    JsonValueWriteOptions options;
    options.emitUTF8 = true;
    return value.toJsonString(options);
}

JsonValue withCollection(JsonValue body, const std::string &collection)
{
    requireName(collection, "collection");
    if (body.isNull())
    {
        body = JsonValue(JsonValue::Type::Object);
    }
    if (!body.isObject())
    {
        throw invalidArgument("request body must be a JSON object");
    }
    body.insertOrAssign("collectionName", JsonValue(collection));
    return body;
}
}

std::shared_ptr<MilvusClient> MilvusClient::newMilvusClient(
    const std::string &baseUrl, const MilvusOptions &options)
{
    return std::make_shared<MilvusClientImpl>(baseUrl, options);
}

MilvusClientImpl::MilvusClientImpl(std::string baseUrl, MilvusOptions options)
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
            "Milvus baseUrl must start with http:// or https://");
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
            "Milvus baseUrl must be an origin like http://host:19530 "
            "(no path or userinfo)");
    }
    if (!std::isfinite(options_.timeout) || options_.timeout <= 0)
    {
        throw invalidArgument("Milvus timeout must be positive");
    }
    if (hasControlChar(options_.apiKey) ||
        hasControlChar(options_.apiKeyHeader) ||
        hasControlChar(options_.apiKeyScheme) ||
        options_.apiKeyHeader.empty())
    {
        throw invalidArgument("invalid Milvus credentials");
    }
    try
    {
        httpClient_ = HttpClient::newHttpClient(baseUrl_,
                                                options_.loop,
                                                options_.validateCert);
    }
    catch (const std::exception &e)
    {
        throw MilvusException(MilvusErrorCode::kConnection,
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

MilvusClientImpl::~MilvusClientImpl() = default;

void MilvusClientImpl::runOp(MilvusResultCallback &&resultCallback,
                             MilvusExceptionCallback &&exceptionCallback,
                             const Operation &operation)
{
    MilvusResult result;
    std::optional<MilvusException> error;
    try
    {
        result = operation();
        result.setOk(true);
    }
    catch (const MilvusException &e)
    {
        error = e;
    }
    catch (const std::exception &e)
    {
        error = MilvusException(MilvusErrorCode::kInternalError, e.what());
    }
    catch (...)
    {
        error = MilvusException(MilvusErrorCode::kInternalError,
                                "unknown error during Milvus operation");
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

void MilvusClientImpl::launch(MilvusResultCallback &&resultCallback,
                              MilvusExceptionCallback &&exceptionCallback,
                              Operation operation,
                size_t payloadBytes)
{
    const bool counted = options_.maxInFlight > 0;
    if (counted && inFlightOps_.fetch_add(1) >= options_.maxInFlight)
    {
        inFlightOps_.fetch_sub(1);
        if (exceptionCallback)
        {
            exceptionCallback(MilvusException(
                MilvusErrorCode::kOverloaded,
                "Milvus operation rejected: maxInFlight reached"));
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
            onRejected(MilvusException(
                MilvusErrorCode::kOverloaded,
                "Milvus operation rejected: shared worker pool is "
                "overloaded"));
        }
    }
}

MilvusResult MilvusClientImpl::doPost(const std::string &path,
                                      const JsonValue &body)
{
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(Post);
    req->setPath(path);
    req->setBody(bodyJson(body));
    req->setContentTypeString(std::string_view("application/json"));
    auto [res, resp] = httpClient_->sendRequest(req, options_.timeout);
    if (res != ReqResult::Ok || !resp)
    {
        throwForTransport(res == ReqResult::Ok ? ReqResult::NetworkFailure
                                                : res);
    }
    const int status = static_cast<int>(resp->statusCode());
    if (status >= 400)
    {
        throw MilvusException(MilvusErrorCode::kServerError,
                              "Milvus HTTP " + std::to_string(status) + ": " +
                                  excerpt(resp->body()),
                              status);
    }
    MilvusResult result;
    result.setHttpStatusCode(status);
    const std::string_view text = resp->body();
    if (!text.empty())
    {
        JsonValue value;
        std::string errs;
        if (!JsonValue::tryParse(text, value, &errs))
        {
            throw MilvusException(MilvusErrorCode::kConversionError,
                                  "invalid JSON in Milvus response: " +
                                      excerpt(errs));
        }
        if (value.isObject() && value.isMember("code") &&
            value["code"].isIntegral() && value["code"].asInt64() != 0)
        {
            std::string message = "Milvus application error";
            if (value.isMember("message") && value["message"].isString())
            {
                message = value["message"].asString();
            }
            throw MilvusException(MilvusErrorCode::kServerError,
                                  std::move(message), status);
        }
        result.setBody(std::move(value));
    }
    result.setOk(true);
    return result;
}

void MilvusClientImpl::ping(MilvusResultCallback &&resultCallback,
                            MilvusExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this]() {
               return doPost("/v2/vectordb/collections/list",
                             JsonValue(JsonValue::Type::Object));
           });
}
void MilvusClientImpl::createCollection(
    const std::string &collection,
    const JsonValue &schema,
    MilvusResultCallback &&resultCallback,
    MilvusExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection, schema]() {
               return doPost("/v2/vectordb/collections/create",
                             withCollection(schema, collection));
           },
           estimateJsonPayloadBytes(schema) + collection.size());
}
void MilvusClientImpl::describeCollection(
    const std::string &collection,
    MilvusResultCallback &&resultCallback,
    MilvusExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection]() {
               JsonValue body(JsonValue::Type::Object);
               return doPost("/v2/vectordb/collections/describe",
                             withCollection(std::move(body), collection));
           });
}
void MilvusClientImpl::dropCollection(
    const std::string &collection,
    MilvusResultCallback &&resultCallback,
    MilvusExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection]() {
               JsonValue body(JsonValue::Type::Object);
               return doPost("/v2/vectordb/collections/drop",
                             withCollection(std::move(body), collection));
           });
}
void MilvusClientImpl::listCollections(
    MilvusResultCallback &&resultCallback,
    MilvusExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this]() {
               return doPost("/v2/vectordb/collections/list",
                             JsonValue(JsonValue::Type::Object));
           });
}
void MilvusClientImpl::insertEntities(
    const std::string &collection,
    const JsonValue &rows,
    const std::string &partitionName,
    MilvusResultCallback &&resultCallback,
    MilvusExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection, rows, partitionName]() {
               if (!rows.isArray() || rows.empty())
               {
                   throw invalidArgument(
                       "insertEntities needs a non-empty rows array");
               }
               JsonValue body(JsonValue::Type::Object);
               body.insertOrAssign("data", rows);
               if (!partitionName.empty())
               {
                   body.insertOrAssign("partitionName",
                                       JsonValue(partitionName));
               }
               return doPost("/v2/vectordb/entities/insert",
                             withCollection(std::move(body), collection));
           },
           estimateJsonPayloadBytes(rows) + collection.size() +
               partitionName.size());
}
void MilvusClientImpl::upsertEntities(
    const std::string &collection,
    const JsonValue &rows,
    const std::string &partitionName,
    MilvusResultCallback &&resultCallback,
    MilvusExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection, rows, partitionName]() {
               if (!rows.isArray() || rows.empty())
               {
                   throw invalidArgument(
                       "upsertEntities needs a non-empty rows array");
               }
               JsonValue body(JsonValue::Type::Object);
               body.insertOrAssign("data", rows);
               if (!partitionName.empty())
               {
                   body.insertOrAssign("partitionName",
                                       JsonValue(partitionName));
               }
               return doPost("/v2/vectordb/entities/upsert",
                             withCollection(std::move(body), collection));
           },
           estimateJsonPayloadBytes(rows) + collection.size() +
               partitionName.size());
}
void MilvusClientImpl::queryEntities(
    const std::string &collection,
    const JsonValue &filter,
    const std::vector<std::string> &outputFields,
    int64_t limit,
    MilvusResultCallback &&resultCallback,
    MilvusExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection, filter, outputFields, limit]() {
               JsonValue body(JsonValue::Type::Object);
               if (!filter.isNull())
               {
                   body.insertOrAssign("filter", filter);
               }
               JsonValue fields(JsonValue::Type::Array);
               for (const auto &field : outputFields)
               {
                   fields.append(JsonValue(field));
               }
               body.insertOrAssign("outputFields", std::move(fields));
               if (limit > 0)
               {
                   body.insertOrAssign("limit", JsonValue(limit));
               }
               return doPost("/v2/vectordb/entities/query",
                             withCollection(std::move(body), collection));
           },
           estimateJsonPayloadBytes(filter) + collection.size());
}
void MilvusClientImpl::searchEntities(
    const std::string &collection,
    const JsonValue &params,
    MilvusResultCallback &&resultCallback,
    MilvusExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection, params]() {
               return doPost("/v2/vectordb/entities/search",
                             withCollection(params, collection));
           },
           estimateJsonPayloadBytes(params) + collection.size());
}
void MilvusClientImpl::deleteEntities(
    const std::string &collection,
    const JsonValue &filter,
    MilvusResultCallback &&resultCallback,
    MilvusExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, collection, filter]() {
               JsonValue body(JsonValue::Type::Object);
               if (!filter.isNull())
               {
                   body.insertOrAssign("filter", filter);
               }
               return doPost("/v2/vectordb/entities/delete",
                             withCollection(std::move(body), collection));
           },
           estimateJsonPayloadBytes(filter) + collection.size());
}

}
}
