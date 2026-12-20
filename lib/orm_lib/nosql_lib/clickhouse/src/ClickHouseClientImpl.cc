#include "ClickHouseClientImpl.h"
#include "../../BoundedExecutor.h"

#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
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
constexpr size_t kMaxStreamLineBytes = 16 * 1024 * 1024;
void invokeCallbackSafely(const std::function<void()> &fn, const char *what)
{
    try
    {
        fn();
    }
    catch (const std::exception &e)
    {
        LOG_ERROR << "clickhouse " << what << " callback threw: " << e.what();
    }
    catch (...)
    {
        LOG_ERROR << "clickhouse " << what << " callback threw unknown exception";
    }
}

bool isIdentifierChar(char c, bool first)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_')
    {
        return true;
    }
    return !first && c >= '0' && c <= '9';
}
bool isValidIdentifier(const std::string &name)
{
    if (name.empty())
    {
        return false;
    }
    for (size_t i = 0; i < name.size(); ++i)
    {
        if (!isIdentifierChar(name[i], i == 0))
        {
            return false;
        }
    }
    return true;
}
bool isValidTableName(const std::string &table)
{
    auto dot = table.find('.');
    if (dot == std::string::npos)
    {
        return isValidIdentifier(table);
    }
    if (table.find('.', dot + 1) != std::string::npos)
    {
        return false;
    }
    return isValidIdentifier(table.substr(0, dot)) &&
           isValidIdentifier(table.substr(dot + 1));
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
            throw ClickHouseException(ClickHouseErrorCode::kTimeout, msg);
        case ReqResult::NetworkFailure:
        case ReqResult::BadServerAddress:
        case ReqResult::HandshakeError:
        case ReqResult::InvalidCertificate:
        case ReqResult::EncryptionFailure:
            throw ClickHouseException(ClickHouseErrorCode::kConnection, msg);
        case ReqResult::BadResponse:
            throw ClickHouseException(ClickHouseErrorCode::kServerError, msg);
        default:
            throw ClickHouseException(ClickHouseErrorCode::kUnknown, msg);
    }
}

void checkHttpOk(const HttpResponsePtr &resp)
{
    int status = static_cast<int>(resp->statusCode());
    if (status >= 400)
    {
        throw ClickHouseException(
            ClickHouseErrorCode::kServerError,
            "ClickHouse HTTP " + std::to_string(status) + ": " +
                excerpt(resp->body()),
            status);
    }
}

int64_t summaryCount(const JsonValue &summary, const char *key)
{
    if (!summary.isMember(key))
    {
        return -1;
    }
    const auto &v = summary[key];
    if (v.isUInt64())
    {
        return static_cast<int64_t>(v.asUInt64());
    }
    if (v.isString())
    {
        const std::string_view s = v.asStringView();
        if (s.empty())
        {
            return -1;
        }
        uint64_t n = 0;
        for (char c : s)
        {
            if (c < '0' || c > '9')
            {
                return -1;
            }
            n = n * 10 + static_cast<uint64_t>(c - '0');
        }
        return static_cast<int64_t>(n);
    }
    if (v.isIntegral())
    {
        return v.asInt64();
    }
    return -1;
}
std::pair<bool, bool> applySummary(const HttpResponsePtr &resp,
                                   ClickHouseResult &result)
{
    const std::string &header = resp->getHeader("x-clickhouse-summary");
    result.setHttpStatusCode(static_cast<int>(resp->statusCode()));
    if (header.empty())
    {
        return {false, false};
    }
    JsonValue summary;
    std::string errs;
    if (!JsonValue::tryParse(std::string_view(header.data(), header.size()),
                             summary,
                             &errs) ||
        !summary.isObject())
    {
        return {false, false};
    }
    bool hadRead = false;
    bool hadWritten = false;
    int64_t read = summaryCount(summary, "read_rows");
    if (read >= 0)
    {
        result.setRowsRead(read);
        hadRead = true;
    }
    int64_t written = summaryCount(summary, "written_rows");
    if (written >= 0)
    {
        result.setRowsWritten(written);
        hadWritten = true;
    }
    return {hadRead, hadWritten};
}

struct StreamState
{
    std::string pending;
    std::string rawPrefix;
    size_t totalBytes{0};
    size_t rowsDelivered{0};
    size_t maxRows{(std::numeric_limits<size_t>::max)()};
    size_t maxBytes{(std::numeric_limits<size_t>::max)()};
    std::optional<ClickHouseException> error;
    ClickHouseRowCallback rowCallback;
};
bool deliverStreamLine(StreamState &state, std::string_view line)
{
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
    {
        line.remove_suffix(1);
    }
    if (line.empty())
    {
        return true;
    }
    JsonValue row;
    std::string errs;
    if (!JsonValue::tryParse(line, row, &errs))
    {
        state.error = ClickHouseException(
            ClickHouseErrorCode::kConversionError,
            "invalid JSONEachRow line: " + excerpt(errs));
        return false;
    }
    if (++state.rowsDelivered > state.maxRows)
    {
        state.error = ClickHouseException(
            ClickHouseErrorCode::kTooManyRows,
            "streamed rows exceed maxRows cap");
        return false;
    }
    if (state.rowCallback)
    {
        invokeCallbackSafely([&state, &row]() { state.rowCallback(row); },
                             "stream row");
    }
    return true;
}

}

std::shared_ptr<ClickHouseClient> ClickHouseClient::newClickHouseClient(
    const std::string &baseUrl, const ClickHouseOptions &options)
{
    return std::make_shared<ClickHouseClientImpl>(baseUrl, options);
}

ClickHouseClientImpl::ClickHouseClientImpl(std::string baseUrl,
                                           ClickHouseOptions options)
    : baseUrl_(std::move(baseUrl)), options_(std::move(options))
{
    const auto invalid = [](const std::string &what) {
        return ClickHouseException(ClickHouseErrorCode::kInvalidArgument,
                                   what);
    };
    auto lowerPrefix = [this](const char *prefix) {
        size_t n = std::strlen(prefix);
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
        throw invalid("ClickHouse baseUrl must start with http:// or https://");
    }
    while (baseUrl_.size() > schemeLen && baseUrl_.back() == '/')
    {
        baseUrl_.pop_back();
    }
    const std::string authority = baseUrl_.substr(schemeLen);
    if (authority.empty() || authority.find_first_of("/?#@") != std::string::npos)
    {
        throw invalid("ClickHouse baseUrl must be an origin like "
                      "http://host:8123 (no path or userinfo)");
    }
    if (!std::isfinite(options_.timeout) || options_.timeout <= 0)
    {
        throw invalid("ClickHouse timeout must be positive and finite");
    }
    if (!options_.database.empty() && !isValidIdentifier(options_.database))
    {
        throw invalid("invalid ClickHouse database identifier");
    }
    for (const auto &[key, value] : options_.settings)
    {
        if (!isValidIdentifier(key))
        {
            throw invalid("invalid ClickHouse setting name: " + key);
        }
        (void)value;
    }
    if (options_.username.find(':') != std::string::npos ||
        hasControlChar(options_.username) || hasControlChar(options_.password))
    {
        throw invalid("invalid ClickHouse credentials");
    }
    if (!options_.username.empty() || !options_.password.empty())
    {
        std::string creds = options_.username + ":" + options_.password;
        authHeader_ =
            "Basic " +
            drogon::utils::base64Encode(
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
        throw ClickHouseException(ClickHouseErrorCode::kConnection,
                                  std::string("failed to create HTTP client: ") +
                                      e.what());
    }
    configureClient(httpClient_);
    httpClient_->setMaxPooledConnections(options_.poolSize);
}

ClickHouseClientImpl::~ClickHouseClientImpl() = default;

void ClickHouseClientImpl::configureClient(const HttpClientPtr &client) const
{
    if (!authHeader_.empty())
    {
        client->addHeader("Authorization", authHeader_);
    }
    if (options_.maxBytes > 0)
    {
        client->setMaxResponseBodySize(options_.maxBytes);
    }
}

HttpRequestPtr ClickHouseClientImpl::makeRequest(
    HttpMethod method,
    const std::map<std::string, std::string> &extraParams) const
{
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(method);
    req->setPath("/");
    std::vector<std::pair<std::string_view, std::string_view>> params;
    params.reserve(1 + options_.settings.size() + extraParams.size());
    auto setParam = [&params](std::string_view key,
                              std::string_view value,
                              bool overwrite) {
        for (auto &entry : params)
        {
            if (entry.first == key)
            {
                if (overwrite)
                {
                    entry.second = value;
                }
                return;
            }
        }
        params.emplace_back(key, value);
    };
    if (!options_.database.empty())
    {
        setParam("database", options_.database, true);
    }
    for (const auto &[key, value] : options_.settings)
    {
        setParam(key, value, false);
    }
    for (const auto &[key, value] : extraParams)
    {
        setParam(key, value, true);
    }
    std::sort(params.begin(),
              params.end(),
              [](const auto &lhs, const auto &rhs) {
                  return lhs.first < rhs.first;
              });
    for (const auto &[key, value] : params)
    {
        req->setQueryParameter(std::string(key), std::string(value));
    }
    return req;
}

std::pair<ReqResult, HttpResponsePtr> ClickHouseClientImpl::sendSync(
    const HttpRequestPtr &req, const HttpClientPtr &client)
{
    return client->sendRequest(req, options_.timeout);
}

void ClickHouseClientImpl::runOp(ClickHouseResultCallback &&resultCallback,
                                 ClickHouseExceptionCallback &&exceptionCallback,
                                 const Operation &operation)
{
    ClickHouseResult result;
    std::optional<ClickHouseException> error;
    try
    {
        result = operation();
        result.setOk(true);
    }
    catch (const ClickHouseException &e)
    {
        error = e;
    }
    catch (const std::exception &e)
    {
        error = ClickHouseException(ClickHouseErrorCode::kInternalError,
                                    e.what());
    }
    catch (...)
    {
        error = ClickHouseException(ClickHouseErrorCode::kInternalError,
                                    "unknown error during ClickHouse operation");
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

void ClickHouseClientImpl::launch(
    ClickHouseResultCallback &&resultCallback,
    ClickHouseExceptionCallback &&exceptionCallback,
    Operation operation,
    size_t payloadBytes)
{
    const bool counted = options_.maxInFlight > 0;
    if (counted && inFlightOps_.fetch_add(1) >= options_.maxInFlight)
    {
        inFlightOps_.fetch_sub(1);
        if (exceptionCallback)
        {
            exceptionCallback(ClickHouseException(
                ClickHouseErrorCode::kOverloaded,
                "ClickHouse operation rejected: maxInFlight reached"));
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
                            std::move(exceptionCallback),
                            operation);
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
            onRejected(ClickHouseException(
                ClickHouseErrorCode::kOverloaded,
                "ClickHouse operation rejected: shared worker pool is "
                "overloaded"));
        }
    }
}

ClickHouseResult ClickHouseClientImpl::doPing()
{
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(Get);
    req->setPath("/ping");
    auto [res, resp] = sendSync(req, httpClient_);
    if (res != ReqResult::Ok || !resp)
    {
        throwForTransport(res == ReqResult::Ok ? ReqResult::NetworkFailure
                                               : res);
    }
    checkHttpOk(resp);
    ClickHouseResult result;
    result.setHttpStatusCode(static_cast<int>(resp->statusCode()));
    return result;
}

ClickHouseResult ClickHouseClientImpl::doInsertRows(
    const std::string &table, const std::vector<JsonValue> &rows)
{
    if (!isValidTableName(table))
    {
        throw ClickHouseException(
            ClickHouseErrorCode::kInvalidArgument,
            "invalid ClickHouse table identifier: " + table);
    }
    ClickHouseResult result;
    if (rows.empty())
    {
        return result;
    }
    if (options_.maxRows > 0 && rows.size() > options_.maxRows)
    {
        throw ClickHouseException(
            ClickHouseErrorCode::kInvalidArgument,
            "insertRows row count exceeds maxRows cap");
    }
    std::string body;
    for (const auto &row : rows)
    {
        row.writeToString(body, JsonValueWriteOptions::fastWriterDefaults());
    }
    if (options_.maxBytes > 0 && body.size() > options_.maxBytes)
    {
        throw ClickHouseException(
            ClickHouseErrorCode::kInvalidArgument,
            "insertRows body exceeds maxBytes cap");
    }
    auto req = makeRequest(Post,
                           {{"query",
                             "INSERT INTO " + table +
                                 " FORMAT JSONEachRow"}});
    req->setBody(std::move(body));
    auto [res, resp] = sendSync(req, httpClient_);
    if (res != ReqResult::Ok || !resp)
    {
        throwForTransport(res == ReqResult::Ok ? ReqResult::NetworkFailure
                                               : res);
    }
    checkHttpOk(resp);
    if (!applySummary(resp, result).second)
    {
        result.setRowsWritten(static_cast<int64_t>(rows.size()));
    }
    return result;
}

ClickHouseResult ClickHouseClientImpl::doSelect(std::string query,
                                                size_t maxRows)
{
    if (query.empty())
    {
        throw ClickHouseException(ClickHouseErrorCode::kInvalidArgument,
                                  "empty ClickHouse query");
    }
    const size_t cap = maxRows == 0 ? options_.maxRows : maxRows;
    auto req = makeRequest(Post, {{"format", "JSON"}});
    req->setBody(std::move(query));
    auto [res, resp] = sendSync(req, httpClient_);
    if (res != ReqResult::Ok || !resp)
    {
        throwForTransport(res == ReqResult::Ok ? ReqResult::NetworkFailure
                                               : res);
    }
    checkHttpOk(resp);
    auto root = resp->getJsonObject();
    if (!root || !root->isObject() || !root->isMember("data") ||
        !(*root)["data"].isArray())
    {
        throw ClickHouseException(
            ClickHouseErrorCode::kConversionError,
            "missing data array in FORMAT JSON response");
    }
    const auto &data = (*root)["data"];
    if (cap > 0 && data.size() > cap)
    {
        throw ClickHouseException(
            ClickHouseErrorCode::kTooManyRows,
            "select result exceeds maxRows cap (" + std::to_string(cap) +
                ")");
    }
    ClickHouseResult result;
    std::vector<JsonValue> rows;
    rows.reserve(data.size());
    for (const auto &row : data)
    {
        rows.push_back(row);
    }
    result.setRows(std::move(rows));
    if (!applySummary(resp, result).first)
    {
        result.setRowsRead(static_cast<int64_t>(result.rows().size()));
    }
    return result;
}

HttpClientPtr ClickHouseClientImpl::acquireStreamClient()
{
    {
        std::lock_guard<std::mutex> lock(streamPoolMutex_);
        if (!streamClientPool_.empty())
        {
            auto client = streamClientPool_.back();
            streamClientPool_.pop_back();
            return client;
        }
    }
    HttpClientPtr client;
    try
    {
        client = HttpClient::newHttpClient(baseUrl_,
                                           options_.loop,
                                           options_.validateCert);
    }
    catch (const std::exception &e)
    {
        throw ClickHouseException(ClickHouseErrorCode::kConnection,
                                  std::string("failed to create streaming "
                                              "HTTP client: ") +
                                      e.what());
    }
    configureClient(client);
    return client;
}

void ClickHouseClientImpl::releaseStreamClient(HttpClientPtr client)
{
    if (!client)
    {
        return;
    }
    client->setStreamCallback({});
    std::lock_guard<std::mutex> lock(streamPoolMutex_);
    if (streamClientPool_.size() < 4)
    {
        streamClientPool_.push_back(std::move(client));
    }
}

ClickHouseResult ClickHouseClientImpl::doSelectStream(
    std::string query,
    ClickHouseRowCallback &&rowCallback,
    size_t maxRows)
{
    if (query.empty())
    {
        throw ClickHouseException(ClickHouseErrorCode::kInvalidArgument,
                                  "empty ClickHouse query");
    }
    const size_t rowCap = maxRows == 0 ? options_.maxRows : maxRows;
    auto state = std::make_shared<StreamState>();
    state->rowCallback = std::move(rowCallback);
    state->maxRows = rowCap == 0 ? (std::numeric_limits<size_t>::max)()
                                 : rowCap;
    state->maxBytes = options_.maxBytes == 0
                          ? (std::numeric_limits<size_t>::max)()
                          : options_.maxBytes;
    HttpClientPtr client = acquireStreamClient();
    // Return the client to the pool on every exit path (returns and throws
    // alike). Streaming clients are held exclusively while checked out
    // because the stream callback is a per-client setting; sequential
    // streams then reuse the pooled connection instead of paying a fresh
    // connect (and TLS handshake) per query.
    struct StreamClientGuard
    {
        ClickHouseClientImpl *self;
        HttpClientPtr client;
        ~StreamClientGuard()
        {
            self->releaseStreamClient(std::move(client));
        }
    };
    [[maybe_unused]] StreamClientGuard streamGuard{this, client};
    client->setStreamCallback(
        [state](const char *data, size_t length) {
            if (state->error)
            {
                return;
            }
            state->totalBytes += length;
            if (state->totalBytes > state->maxBytes)
            {
                state->error = ClickHouseException(
                    ClickHouseErrorCode::kTooManyRows,
                    "streamed response exceeds maxBytes cap");
                return;
            }
            if (state->rawPrefix.size() < kMaxErrorExcerpt)
            {
                size_t room = kMaxErrorExcerpt - state->rawPrefix.size();
                state->rawPrefix.append(data, length < room ? length : room);
            }
            state->pending.append(data, length);
            if (state->pending.size() > kMaxStreamLineBytes)
            {
                state->error = ClickHouseException(
                    ClickHouseErrorCode::kTooManyRows,
                    "streamed row exceeds line size cap");
                return;
            }
            size_t start = 0;
            size_t pos;
            while (!state->error &&
                   (pos = state->pending.find('\n', start)) !=
                       std::string::npos)
            {
                deliverStreamLine(*state,
                                  std::string_view(
                                      state->pending.data() + start,
                                      pos - start));
                start = pos + 1;
            }
            if (start > 0)
            {
                state->pending.erase(0, start);
            }
        });

    auto req = makeRequest(Post, {{"format", "JSONEachRow"}});
    req->setBody(std::move(query));
    auto [res, resp] = sendSync(req, client);
    if (!state->error && !state->pending.empty())
    {
        deliverStreamLine(*state, state->pending);
        state->pending.clear();
    }

    ClickHouseResult result;
    if (res == ReqResult::Ok && resp &&
        static_cast<int>(resp->statusCode()) >= 400)
    {
        int status = static_cast<int>(resp->statusCode());
        throw ClickHouseException(
            ClickHouseErrorCode::kServerError,
            "ClickHouse HTTP " + std::to_string(status) + ": " +
                excerpt(state->rawPrefix),
            status);
    }
    if (state->error)
    {
        throw *state->error;
    }
    if (res != ReqResult::Ok || !resp)
    {
        throwForTransport(res == ReqResult::Ok ? ReqResult::NetworkFailure
                                               : res);
    }
    if (!applySummary(resp, result).first)
    {
        result.setRowsRead(static_cast<int64_t>(state->rowsDelivered));
    }
    return result;
}

ClickHouseResult ClickHouseClientImpl::doExec(std::string query)
{
    if (query.empty())
    {
        throw ClickHouseException(ClickHouseErrorCode::kInvalidArgument,
                                  "empty ClickHouse query");
    }
    auto req = makeRequest(Post, {});
    req->setBody(std::move(query));
    auto [res, resp] = sendSync(req, httpClient_);
    if (res != ReqResult::Ok || !resp)
    {
        throwForTransport(res == ReqResult::Ok ? ReqResult::NetworkFailure
                                               : res);
    }
    checkHttpOk(resp);
    ClickHouseResult result;
    applySummary(resp, result);
    return result;
}

void ClickHouseClientImpl::ping(ClickHouseResultCallback &&resultCallback,
                                ClickHouseExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback),
           std::move(exceptionCallback),
           [this]() { return doPing(); });
}

void ClickHouseClientImpl::insertRows(
    const std::string &table,
    const std::vector<JsonValue> &rows,
    ClickHouseResultCallback &&resultCallback,
    ClickHouseExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback),
           std::move(exceptionCallback),
           [this, table, rows]() { return doInsertRows(table, rows); },
           estimateJsonPayloadBytes(rows) + table.size());
}

void ClickHouseClientImpl::select(const std::string &query,
                                  ClickHouseResultCallback &&resultCallback,
                                  ClickHouseExceptionCallback &&exceptionCallback,
                                  size_t maxRows)
{
    launch(std::move(resultCallback),
           std::move(exceptionCallback),
           [this, query, maxRows]() mutable {
               return doSelect(std::move(query), maxRows);
           },
           query.size());
}

void ClickHouseClientImpl::selectStream(
    const std::string &query,
    ClickHouseRowCallback &&rowCallback,
    ClickHouseResultCallback &&resultCallback,
    ClickHouseExceptionCallback &&exceptionCallback,
    size_t maxRows)
{
    launch(std::move(resultCallback),
           std::move(exceptionCallback),
           [this, query, rowCallback = std::move(rowCallback),
            maxRows]() mutable {
               return doSelectStream(std::move(query),
                                     std::move(rowCallback),
                                     maxRows);
           },
           query.size());
}

void ClickHouseClientImpl::exec(const std::string &query,
                                ClickHouseResultCallback &&resultCallback,
                                ClickHouseExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback),
           std::move(exceptionCallback),
           [this, query]() mutable { return doExec(std::move(query)); }, query.size());
}

}
}
