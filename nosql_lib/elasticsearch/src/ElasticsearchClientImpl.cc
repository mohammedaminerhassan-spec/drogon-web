#include "ElasticsearchClientImpl.h"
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
constexpr size_t kMaxBulkOperations = 100000;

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
            throw ElasticsearchException(ElasticsearchErrorCode::kTimeout, msg);
        case ReqResult::NetworkFailure:
        case ReqResult::BadServerAddress:
        case ReqResult::HandshakeError:
        case ReqResult::InvalidCertificate:
        case ReqResult::EncryptionFailure:
            throw ElasticsearchException(ElasticsearchErrorCode::kConnection,
                                         msg);
        case ReqResult::BadResponse:
            throw ElasticsearchException(
                ElasticsearchErrorCode::kServerError, msg);
        default:
            throw ElasticsearchException(ElasticsearchErrorCode::kUnknown, msg);
    }
}

ElasticsearchException serverError(const HttpResponsePtr &resp)
{
    const int status = static_cast<int>(resp->statusCode());
    return ElasticsearchException(ElasticsearchErrorCode::kServerError,
                                  "Elasticsearch HTTP " +
                                      std::to_string(status) + ": " +
                                      excerpt(resp->body()),
                                  status);
}

ElasticsearchException invalidArgument(const std::string &message)
{
    return ElasticsearchException(ElasticsearchErrorCode::kInvalidArgument,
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

JsonValue parseJsonBody(const HttpResponsePtr &resp)
{
    const std::string_view body = resp->body();
    if (body.empty())
    {
        return JsonValue();
    }
    JsonValue value;
    std::string errs;
    if (!JsonValue::tryParse(body, value, &errs))
    {
        throw ElasticsearchException(
            ElasticsearchErrorCode::kConversionError,
            "invalid JSON in Elasticsearch response: " + excerpt(errs));
    }
    return value;
}

std::string segment(const std::string &name)
{
    return drogon::utils::urlEncodeComponent(name);
}

}

std::shared_ptr<ElasticsearchClient> ElasticsearchClient::newElasticsearchClient(
    const std::string &baseUrl, const ElasticsearchOptions &options)
{
    return std::make_shared<ElasticsearchClientImpl>(baseUrl, options);
}

ElasticsearchClientImpl::ElasticsearchClientImpl(std::string baseUrl,
                                                 ElasticsearchOptions options)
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
            "Elasticsearch baseUrl must start with http:// or https://");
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
            "Elasticsearch baseUrl must be an origin like "
            "http://host:9200 (no path or userinfo)");
    }
    if (!std::isfinite(options_.timeout) || options_.timeout <= 0)
    {
        throw invalidArgument("Elasticsearch timeout must be positive");
    }
    if (hasControlChar(options_.username) ||
        hasControlChar(options_.password) ||
        options_.username.find(':') != std::string::npos ||
        hasControlChar(options_.apiKey) ||
        hasControlChar(options_.apiKeyHeader) ||
        hasControlChar(options_.apiKeyScheme) ||
        options_.apiKeyHeader.empty())
    {
        throw invalidArgument("invalid Elasticsearch credentials");
    }
    if (!options_.apiKey.empty())
    {
        authHeaderName_ = options_.apiKeyHeader;
        authHeaderValue_ = options_.apiKeyScheme.empty()
                               ? options_.apiKey
                               : options_.apiKeyScheme + " " + options_.apiKey;
    }
    else if (!options_.username.empty() || !options_.password.empty())
    {
        const std::string creds = options_.username + ":" + options_.password;
        authHeaderName_ = "Authorization";
        authHeaderValue_ =
            "Basic " + drogon::utils::base64Encode(
                           reinterpret_cast<const unsigned char *>(creds.data()),
                           creds.size());
    }
    try
    {
        httpClient_ = HttpClient::newHttpClient(baseUrl_,
                                                options_.loop,
                                                options_.validateCert);
    }
    catch (const std::exception &e)
    {
        throw ElasticsearchException(
            ElasticsearchErrorCode::kConnection,
            std::string("failed to create HTTP client: ") + e.what());
    }
    if (!authHeaderName_.empty())
    {
        httpClient_->addHeader(authHeaderName_, authHeaderValue_);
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

ElasticsearchClientImpl::~ElasticsearchClientImpl() = default;

void ElasticsearchClientImpl::runOp(
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback,
    const Operation &operation)
{
    ElasticsearchResult result;
    std::optional<ElasticsearchException> error;
    try
    {
        result = operation();
        result.setOk(true);
    }
    catch (const ElasticsearchException &e)
    {
        error = e;
    }
    catch (const std::exception &e)
    {
        error = ElasticsearchException(ElasticsearchErrorCode::kInternalError,
                                       e.what());
    }
    catch (...)
    {
        error = ElasticsearchException(
            ElasticsearchErrorCode::kInternalError,
            "unknown error during Elasticsearch operation");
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

void ElasticsearchClientImpl::launch(
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback,
    Operation operation,
    size_t payloadBytes)
{
    const bool counted = options_.maxInFlight > 0;
    if (counted && inFlightOps_.fetch_add(1) >= options_.maxInFlight)
    {
        inFlightOps_.fetch_sub(1);
        if (exceptionCallback)
        {
            exceptionCallback(ElasticsearchException(
                ElasticsearchErrorCode::kOverloaded,
                "Elasticsearch operation rejected: maxInFlight reached"));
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
            onRejected(ElasticsearchException(
                ElasticsearchErrorCode::kOverloaded,
                "Elasticsearch operation rejected: shared worker pool is "
                "overloaded"));
        }
    }
}

ElasticsearchResult ElasticsearchClientImpl::doRequest(
    HttpMethod method,
    const std::string &path,
    const std::string &body,
    const std::string &contentType)
{
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(method);
    req->setPath(path);
    if (!body.empty())
    {
        req->setBody(body);
        if (!contentType.empty())
        {
            req->setContentTypeString(std::string_view(contentType));
        }
    }
    auto [res, resp] = httpClient_->sendRequest(req, options_.timeout);
    if (res != ReqResult::Ok || !resp)
    {
        throwForTransport(res == ReqResult::Ok ? ReqResult::NetworkFailure
                                                : res);
    }
    if (static_cast<int>(resp->statusCode()) >= 400)
    {
        throw serverError(resp);
    }
    ElasticsearchResult result;
    result.setHttpStatusCode(static_cast<int>(resp->statusCode()));
    result.setBody(parseJsonBody(resp));
    result.setOk(true);
    return result;
}

namespace
{
void requireName(const std::string &name, const char *what)
{
    if (name.empty() || hasControlChar(name))
    {
        throw invalidArgument(std::string("invalid ") + what + " name");
    }
}
std::string indexPrefix(const std::string &index)
{
    requireName(index, "index");
    return "/" + segment(index);
}
std::string bodyJson(const JsonValue &value)
{
    JsonValueWriteOptions options;
    options.emitUTF8 = true;
    return (value.isNull() ? JsonValue(JsonValue::Type::Object) : value)
        .toJsonString(options);
}
}

ElasticsearchResult ElasticsearchClientImpl::doPing()
{
    return doRequest(Get, "/", "", "");
}

ElasticsearchResult ElasticsearchClientImpl::doHealth(const std::string &index)
{
    if (index.empty())
    {
        return doRequest(Get, "/_cluster/health", "", "");
    }
    return doRequest(Get, indexPrefix(index) + "/_health", "", "");
}

ElasticsearchResult ElasticsearchClientImpl::doCreateIndex(
    const std::string &index, const JsonValue &settings)
{
    return doRequest(Put, indexPrefix(index), bodyJson(settings),
                     "application/json");
}

ElasticsearchResult ElasticsearchClientImpl::doDeleteIndex(
    const std::string &index)
{
    return doRequest(Delete, indexPrefix(index), "", "");
}

ElasticsearchResult ElasticsearchClientImpl::doIndexExists(
    const std::string &index)
{
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(Head);
    req->setPath(indexPrefix(index));
    auto [res, resp] = httpClient_->sendRequest(req, options_.timeout);
    if (res != ReqResult::Ok || !resp)
    {
        throwForTransport(res == ReqResult::Ok ? ReqResult::NetworkFailure
                                                : res);
    }
    const int status = static_cast<int>(resp->statusCode());
    ElasticsearchResult result;
    result.setHttpStatusCode(status);
    JsonValue body(JsonValue::Type::Object);
    if (status == 200)
    {
        body.insertOrAssign("exists", JsonValue(true));
    }
    else if (status == 404)
    {
        body.insertOrAssign("exists", JsonValue(false));
    }
    else
    {
        throw serverError(resp);
    }
    result.setBody(std::move(body));
    result.setOk(true);
    return result;
}

ElasticsearchResult ElasticsearchClientImpl::doIndexDocument(
    const std::string &index, const std::string &id, const JsonValue &document)
{
    if (id.empty())
    {
        return doRequest(Post, indexPrefix(index) + "/_doc", bodyJson(document),
                         "application/json");
    }
    return doRequest(Put, indexPrefix(index) + "/_doc/" + segment(id),
                     bodyJson(document), "application/json");
}

ElasticsearchResult ElasticsearchClientImpl::doGetDocument(
    const std::string &index, const std::string &id)
{
    requireName(id, "document id");
    return doRequest(Get, indexPrefix(index) + "/_doc/" + segment(id), "",
                     "");
}

ElasticsearchResult ElasticsearchClientImpl::doUpdateDocument(
    const std::string &index, const std::string &id, const JsonValue &update)
{
    requireName(id, "document id");
    return doRequest(Post, indexPrefix(index) + "/_update/" + segment(id),
                     bodyJson(update), "application/json");
}

ElasticsearchResult ElasticsearchClientImpl::doDeleteDocument(
    const std::string &index, const std::string &id)
{
    requireName(id, "document id");
    return doRequest(Delete, indexPrefix(index) + "/_doc/" + segment(id), "",
                     "");
}

ElasticsearchResult ElasticsearchClientImpl::doSearch(const std::string &index,
                                                      const JsonValue &query)
{
    return doRequest(Post, indexPrefix(index) + "/_search", bodyJson(query),
                     "application/json");
}

ElasticsearchResult ElasticsearchClientImpl::doCount(const std::string &index,
                                                     const JsonValue &query)
{
    const std::string path =
        index.empty() ? "/_count" : indexPrefix(index) + "/_count";
    return doRequest(Post, path, bodyJson(query), "application/json");
}

ElasticsearchResult ElasticsearchClientImpl::doBulk(
    const std::string &index, const std::vector<JsonValue> &operations)
{
    if (operations.empty() || operations.size() > kMaxBulkOperations)
    {
        throw invalidArgument("bulk needs between 1 and 100000 operations");
    }
    std::string body;
    for (const auto &operation : operations)
    {
        JsonValueWriteOptions options;
        options.emitUTF8 = true;
        operation.writeToString(body, options);
        body.push_back('\n');
    }
    return doBulkRaw(index, std::move(body));
}

ElasticsearchResult ElasticsearchClientImpl::doBulkRaw(
    const std::string &index, std::string ndjsonBody)
{
    if (ndjsonBody.empty())
    {
        throw invalidArgument("bulkRaw body must not be empty");
    }
    // Request body cap: maxRequestBytes when set, otherwise maxResponseBytes
    // (the previous conflated behavior, kept as the default so existing
    // configurations are unchanged).
    const size_t requestCap = options_.maxRequestBytes > 0
                                  ? options_.maxRequestBytes
                                  : options_.maxResponseBytes;
    if (requestCap > 0 && ndjsonBody.size() > requestCap)
    {
        throw invalidArgument(
            options_.maxRequestBytes > 0
                ? "bulk body exceeds maxRequestBytes cap"
                : "bulk body exceeds maxResponseBytes cap");
    }
    if (ndjsonBody.back() != '\n')
    {
        ndjsonBody.push_back('\n');
    }
    return doRequest(Post, indexPrefix(index) + "/_bulk", ndjsonBody,
                     "application/x-ndjson");
}

void ElasticsearchClientImpl::ping(
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this]() { return doPing(); });
}
void ElasticsearchClientImpl::health(
    const std::string &index,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index]() { return doHealth(index); });
}
void ElasticsearchClientImpl::createIndex(
    const std::string &index,
    const JsonValue &settings,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index, settings]() { return doCreateIndex(index, settings); },
           estimateJsonPayloadBytes(settings) + index.size());
}
void ElasticsearchClientImpl::deleteIndex(
    const std::string &index,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index]() { return doDeleteIndex(index); });
}
void ElasticsearchClientImpl::indexExists(
    const std::string &index,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index]() { return doIndexExists(index); });
}
void ElasticsearchClientImpl::indexDocument(
    const std::string &index,
    const std::string &id,
    const JsonValue &document,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index, id, document]() {
               return doIndexDocument(index, id, document);
           },
           estimateJsonPayloadBytes(document) + index.size() +
               id.size());
}
void ElasticsearchClientImpl::getDocument(
    const std::string &index,
    const std::string &id,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index, id]() { return doGetDocument(index, id); });
}
void ElasticsearchClientImpl::updateDocument(
    const std::string &index,
    const std::string &id,
    const JsonValue &update,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index, id, update]() {
               return doUpdateDocument(index, id, update);
           },
           estimateJsonPayloadBytes(update) + index.size() + id.size());
}
void ElasticsearchClientImpl::deleteDocument(
    const std::string &index,
    const std::string &id,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index, id]() { return doDeleteDocument(index, id); });
}
void ElasticsearchClientImpl::search(
    const std::string &index,
    const JsonValue &query,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index, query]() { return doSearch(index, query); },
           estimateJsonPayloadBytes(query) + index.size());
}
void ElasticsearchClientImpl::count(
    const std::string &index,
    const JsonValue &query,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index, query]() { return doCount(index, query); },
           estimateJsonPayloadBytes(query) + index.size());
}
void ElasticsearchClientImpl::bulk(
    const std::string &index,
    const std::vector<JsonValue> &operations,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index, operations]() { return doBulk(index, operations); },
           estimateJsonPayloadBytes(operations) + index.size());
}
void ElasticsearchClientImpl::bulkRaw(
    const std::string &index,
    std::string ndjsonBody,
    ElasticsearchResultCallback &&resultCallback,
    ElasticsearchExceptionCallback &&exceptionCallback)
{
    const size_t payloadBytes = ndjsonBody.size() + index.size();
    launch(std::move(resultCallback), std::move(exceptionCallback),
           [this, index, ndjsonBody = std::move(ndjsonBody)]() mutable {
               return doBulkRaw(index, std::move(ndjsonBody));
           },
           payloadBytes);
}

}
}
