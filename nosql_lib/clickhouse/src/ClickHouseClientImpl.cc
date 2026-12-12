#include "ClickHouseClientImpl.h"

#include <drogon/utils/Utilities.h>
#include <trantor/utils/Logger.h>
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

int64_t summaryCount(const Json::Value &summary, const char *key)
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
        const std::string s = v.asString();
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
    Json::Value summary;
    Json::CharReaderBuilder builder;
    builder["collectComments"] = false;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    std::string errs;
    if (!reader->parse(header.data(),
                       header.data() + header.size(),
                       &summary,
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
    Json::Value row;
    Json::CharReaderBuilder builder;
    builder["collectComments"] = false;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    std::string errs;
    if (!reader->parse(line.data(), line.data() + line.size(), &row, &errs))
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

void ClickHouseClientImpl::applyCommonParams(
    std::map<std::string, std::string> &params) const
{
    if (!options_.database.empty())
    {
        params["database"] = options_.database;
    }
    for (const auto &[key, value] : options_.settings)
    {
        params.emplace(key, value);
    }
}

HttpRequestPtr ClickHouseClientImpl::makeRequest(
    HttpMethod method,
    const std::map<std::string, std::string> &extraParams) const
{
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(method);
    req->setPath("/");
    std::map<std::string, std::string> params;
    applyCommonParams(params);
    for (const auto &[key, value] : extraParams)
    {
        params[key] = value;
    }
    for (const auto &[key, value] : params)
    {
        req->setQueryParameter(key, value);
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
    Operation operation)
{
    auto self = shared_from_this();
    try
    {
        std::thread([self, resultCallback, exceptionCallback, operation]() mutable {
            self->runOp(std::move(resultCallback),
                        std::move(exceptionCallback),
                        operation);
        }).detach();
    }
    catch (const std::exception &e)
    {
        if (exceptionCallback)
        {
            exceptionCallback(
                ClickHouseException(ClickHouseErrorCode::kInternalError,
                                    std::string("failed to start ClickHouse "
                                                "worker thread: ") +
                                        e.what()));
        }
    }
    catch (...)
    {
        if (exceptionCallback)
        {
            exceptionCallback(ClickHouseException(
                ClickHouseErrorCode::kInternalError,
                "failed to start ClickHouse worker thread"));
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
    const std::string &table, const std::vector<Json::Value> &rows)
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
    Json::FastWriter writer;
    std::string body;
    for (const auto &row : rows)
    {
        body += writer.write(row);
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

ClickHouseResult ClickHouseClientImpl::doSelect(const std::string &query,
                                                size_t maxRows)
{
    if (query.empty())
    {
        throw ClickHouseException(ClickHouseErrorCode::kInvalidArgument,
                                  "empty ClickHouse query");
    }
    const size_t cap = maxRows == 0 ? options_.maxRows : maxRows;
    auto req = makeRequest(Post, {{"format", "JSON"}});
    req->setBody(query);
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
    std::vector<Json::Value> rows;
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

ClickHouseResult ClickHouseClientImpl::doSelectStream(
    const std::string &query,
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
            size_t pos;
            while (!state->error &&
                   (pos = state->pending.find('\n')) != std::string::npos)
            {
                std::string line = state->pending.substr(0, pos);
                state->pending.erase(0, pos + 1);
                deliverStreamLine(*state, line);
            }
        });

    auto req = makeRequest(Post, {{"format", "JSONEachRow"}});
    req->setBody(query);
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

ClickHouseResult ClickHouseClientImpl::doExec(const std::string &query)
{
    if (query.empty())
    {
        throw ClickHouseException(ClickHouseErrorCode::kInvalidArgument,
                                  "empty ClickHouse query");
    }
    auto req = makeRequest(Post, {});
    req->setBody(query);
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
    const std::vector<Json::Value> &rows,
    ClickHouseResultCallback &&resultCallback,
    ClickHouseExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback),
           std::move(exceptionCallback),
           [this, table, rows]() { return doInsertRows(table, rows); });
}

void ClickHouseClientImpl::select(const std::string &query,
                                  ClickHouseResultCallback &&resultCallback,
                                  ClickHouseExceptionCallback &&exceptionCallback,
                                  size_t maxRows)
{
    launch(std::move(resultCallback),
           std::move(exceptionCallback),
           [this, query, maxRows]() { return doSelect(query, maxRows); });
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
               return doSelectStream(query, std::move(rowCallback), maxRows);
           });
}

void ClickHouseClientImpl::exec(const std::string &query,
                                ClickHouseResultCallback &&resultCallback,
                                ClickHouseExceptionCallback &&exceptionCallback)
{
    launch(std::move(resultCallback),
           std::move(exceptionCallback),
           [this, query]() { return doExec(query); });
}

}
}
