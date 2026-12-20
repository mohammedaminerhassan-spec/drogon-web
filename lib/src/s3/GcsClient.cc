#include <drogon/s3/GcsClient.h>

#include <drogon/s3/SigV4Signer.h>

#include <algorithm>
#include <cctype>
#include <utility>
namespace drogon
{
namespace s3
{
namespace
{

bool parseEndpoint(const std::string &endpoint,
                   std::string &scheme,
                   std::string &authority)
{
    std::string_view rest;
    if (endpoint.compare(0, 7, "http://") == 0)
    {
        scheme = "http";
        rest = std::string_view(endpoint).substr(7);
    }
    else if (endpoint.compare(0, 8, "https://") == 0)
    {
        scheme = "https";
        rest = std::string_view(endpoint).substr(8);
    }
    else
    {
        return false;
    }
    if (rest.empty())
        return false;
    if (rest.back() == '/')
        rest.remove_suffix(1);
    if (rest.empty() || rest.find('/') != std::string_view::npos ||
        rest.find('@') != std::string_view::npos ||
        rest.find_first_of(" \t\r\n") != std::string_view::npos)
    {
        return false;
    }
    authority.assign(rest);
    return true;
}

std::string encodeKey(const std::string &key)
{
    std::string out;
    size_t start = 0;
    while (start <= key.size())
    {
        const size_t slash = key.find('/', start);
        const std::string_view segment =
            slash == std::string::npos
                ? std::string_view(key).substr(start)
                : std::string_view(key).substr(start, slash - start);
        out.append(SigV4Signer::uriEncode(segment, true));
        if (slash == std::string::npos)
            break;
        out.push_back('/');
        start = slash + 1;
    }
    return out;
}

std::string buildCanonicalQuery(
    const std::vector<std::pair<std::string, std::string>> &query)
{
    std::vector<std::pair<std::string, std::string>> sorted = query;
    std::stable_sort(sorted.begin(),
                     sorted.end(),
                     [](const auto &a, const auto &b) {
                         if (a.first != b.first)
                             return a.first < b.first;
                         return a.second < b.second;
                     });
    std::string out;
    for (const auto &pair : sorted)
    {
        if (!out.empty())
            out.push_back('&');
        out.append(SigV4Signer::uriEncode(pair.first, true));
        out.push_back('=');
        out.append(SigV4Signer::uriEncode(pair.second, true));
    }
    return out;
}

bool hasControlChars(std::string_view value)
{
    for (const char ch : value)
    {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7F)
            return true;
    }
    return false;
}

void fillErrorFromResponse(S3Result &result)
{
    if (!result.response)
        return;
    result.statusCode = static_cast<int>(result.response->statusCode());
    const std::string requestId =
        result.response->getHeader("x-goog-request-id");
    if (!requestId.empty())
        result.requestId = requestId;
    if (result.statusCode < 300)
        return;
    const std::string_view body = result.response->getBody();
    result.errorCode = S3Client::extractXmlText(body, "Code");
    result.errorMessage = S3Client::extractXmlText(body, "Message");
}

S3Result makeValidationResult(std::string message)
{
    S3Result result;
    result.result = ReqResult::BadResponse;
    result.errorCode = "InvalidRequest";
    result.errorMessage = std::move(message);
    return result;
}

std::vector<std::string> extractListKeys(std::string_view xml)
{
    std::vector<std::string> keys;
    size_t pos = 0;
    while (true)
    {
        const size_t begin = xml.find("<Contents>", pos);
        if (begin == std::string_view::npos)
            break;
        const size_t end = xml.find("</Contents>", begin);
        if (end == std::string_view::npos)
            break;
        const std::string_view block =
            xml.substr(begin + 10, end - (begin + 10));
        // Object keys are XML-escaped (&amp; &lt; ... and numeric
        // character references); decode them so callers see the real
        // key names.
        std::string key =
            S3Client::xmlUnescape(S3Client::extractXmlText(block, "Key"));
        if (!key.empty())
            keys.push_back(std::move(key));
        pos = end + 11;
    }
    return keys;
}

// Safety valve for the pagination chain: at the service's default
// page size this allows up to ~1M keys before giving up.
constexpr size_t kMaxListPages = 1000;

}

GcsClient::GcsClient(GcsConfig config, HttpClientPtr defaultClient)
    : config_(std::move(config)), defaultClient_(std::move(defaultClient))
{
    std::string authority;
    endpointValid_ = parseEndpoint(config_.endpoint, scheme_, authority);
    if (endpointValid_)
    {
        const size_t colon = authority.rfind(':');
        const bool ipv6 = !authority.empty() && authority.front() == '[';
        if (!ipv6 && colon != std::string::npos)
        {
            host_ = authority.substr(0, colon);
            portSuffix_ = authority.substr(colon);
        }
        else
        {
            host_ = authority;
        }
    }
    if (!defaultClient_ && endpointValid_)
    {
        defaultClient_ = HttpClient::newHttpClient(config_.endpoint);
    }
    if (config_.ssrfGuardEnabled && defaultClient_)
    {
        defaultClient_->setSsrfPolicy(config_.ssrfPolicy);
    }
    signer_ = SigV4Signer(SigV4Credentials{config_.accessKeyId,
                                           config_.secretAccessKey,
                                           config_.sessionToken,
                                           config_.region,
                                           "storage"});
}

void GcsClient::setSsrfPolicy(const security::SsrfPolicy &policy)
{
    config_.ssrfPolicy = policy;
    config_.ssrfGuardEnabled = true;
    if (defaultClient_)
        defaultClient_->setSsrfPolicy(policy);
}

GcsClient::GcsClient(GcsConfig config)
    : GcsClient(std::move(config), HttpClientPtr{})
{
}

std::shared_ptr<GcsClient> GcsClient::create(GcsConfig config,
                                             HttpClientPtr defaultClient)
{
    return std::shared_ptr<GcsClient>(new GcsClient(std::move(config),
                                                    std::move(defaultClient)));
}

HttpRequestPtr GcsClient::buildSignedRequest(
    HttpMethod method,
    const std::string &bucket,
    const std::string &key,
    const std::vector<std::pair<std::string, std::string>> &query,
    std::string body,
    std::string_view contentType,
    std::string &errorOut)
{
    if (!endpointValid_)
    {
        errorOut = "invalid GCS endpoint";
        return nullptr;
    }
    if (bucket.empty())
    {
        errorOut = "bucket must not be empty";
        return nullptr;
    }
    if (!defaultClient_)
    {
        errorOut = "no HTTP client available for endpoint";
        return nullptr;
    }
    if (hasControlChars(contentType))
    {
        errorOut = "content type contains control characters";
        return nullptr;
    }
    if ((method == Put || method == Post) &&
        body.size() > config_.maxBufferedBytes)
    {
        errorOut = "body exceeds the buffered size cap";
        return nullptr;
    }

    const std::string canonicalUri =
        key.empty()
            ? "/" + SigV4Signer::uriEncode(bucket, true)
            : "/" + SigV4Signer::uriEncode(bucket, true) + "/" +
                  encodeKey(key);
    const std::string signedHost = host_ + portSuffix_;
    const std::string canonicalQuery = buildCanonicalQuery(query);
    const std::string payloadHash = SigV4Signer::sha256Hex(body);
    const auto now = SigV4Signer::nowAmzDate();

    SigV4Request signRequest;
    signRequest.method = std::string(to_string_view(method));
    signRequest.canonicalUri = canonicalUri;
    signRequest.canonicalQuery = canonicalQuery;
    signRequest.headers.emplace_back("host", signedHost);
    if (!contentType.empty())
        signRequest.headers.emplace_back("content-type",
                                         std::string(contentType));
    signRequest.headers.emplace_back("x-amz-content-sha256", payloadHash);
    signRequest.headers.emplace_back("x-amz-date", now.first);
    if (!config_.sessionToken.empty())
        signRequest.headers.emplace_back("x-amz-security-token",
                                         config_.sessionToken);
    signRequest.payloadHash = payloadHash;
    signRequest.amzDate = now.first;
    signRequest.dateStamp = now.second;

    if (!signer_.sign(signRequest))
    {
        errorOut = "SigV4 signing failed";
        return nullptr;
    }

    auto request = HttpRequest::newHttpRequest();
    request->setMethod(method);
    request->setPathEncode(false);
    std::string wirePath = canonicalUri;
    if (!canonicalQuery.empty())
    {
        wirePath.push_back('?');
        wirePath.append(canonicalQuery);
    }
    request->setPath(wirePath);
    request->addHeader("host", signedHost);
    if (!contentType.empty())
        request->setContentTypeString(contentType);
    request->addHeader("x-amz-content-sha256", payloadHash);
    request->addHeader("x-amz-date", now.first);
    if (!config_.sessionToken.empty())
        request->addHeader("x-amz-security-token", config_.sessionToken);
    request->addHeader("authorization", signRequest.authorization);
    if (!body.empty() || method == Put || method == Post)
        request->setBody(std::move(body));
    return request;
}

void GcsClient::finishWithValidationError(GcsCallback &callback,
                                          std::string message) const
{
    if (callback)
        callback(makeValidationResult(std::move(message)));
}

bool GcsClient::sendSigned(
    HttpMethod method,
    const std::string &bucket,
    const std::string &key,
    std::vector<std::pair<std::string, std::string>> query,
    std::string body,
    std::string_view contentType,
    GcsCallback callback)
{
    std::string error;
    auto request = buildSignedRequest(method,
                                      bucket,
                                      key,
                                      query,
                                      std::move(body),
                                      contentType,
                                      error);
    if (!request)
    {
        finishWithValidationError(callback, std::move(error));
        return false;
    }
    defaultClient_->sendRequest(
        request,
        [callback = std::move(callback)](
            ReqResult result, const HttpResponsePtr &response) {
            S3Result out;
            out.result = result;
            out.response = response;
            fillErrorFromResponse(out);
            if (callback)
                callback(out);
        },
        config_.timeoutSeconds);
    return true;
}

void GcsClient::getObject(const std::string &bucket,
                          const std::string &key,
                          GcsCallback callback)
{
    if (key.empty())
    {
        finishWithValidationError(callback, "key must not be empty");
        return;
    }
    sendSigned(Get, bucket, key, {}, {}, {}, std::move(callback));
}

void GcsClient::putObject(const std::string &bucket,
                          const std::string &key,
                          std::string body,
                          std::string_view contentType,
                          GcsCallback callback)
{
    if (key.empty())
    {
        finishWithValidationError(callback, "key must not be empty");
        return;
    }
    sendSigned(Put,
               bucket,
               key,
               {},
               std::move(body),
               contentType,
               std::move(callback));
}

void GcsClient::headObject(const std::string &bucket,
                           const std::string &key,
                           GcsCallback callback)
{
    if (key.empty())
    {
        finishWithValidationError(callback, "key must not be empty");
        return;
    }
    sendSigned(Head, bucket, key, {}, {}, {}, std::move(callback));
}

void GcsClient::deleteObject(const std::string &bucket,
                             const std::string &key,
                             GcsCallback callback)
{
    if (key.empty())
    {
        finishWithValidationError(callback, "key must not be empty");
        return;
    }
    sendSigned(Delete, bucket, key, {}, {}, {}, std::move(callback));
}

void GcsClient::listObjects(const std::string &bucket,
                            const std::string &prefix,
                            GcsListCallback callback)
{
    std::shared_ptr<GcsClient> self;
    try
    {
        self = shared_from_this();
    }
    catch (const std::bad_weak_ptr &)
    {
        // Not shared_ptr-managed: the pagination chain could not keep
        // the client alive across pages, so list a single page only.
        std::vector<std::pair<std::string, std::string>> query;
        if (!prefix.empty())
            query.emplace_back("prefix", prefix);
        sendSigned(
            Get,
            bucket,
            "",
            std::move(query),
            {},
            {},
            [callback = std::move(callback)](const S3Result &result) mutable {
                std::vector<std::string> keys;
                if (result.response)
                    keys = extractListKeys(result.response->getBody());
                if (callback)
                    callback(result, std::move(keys));
            });
        return;
    }
    auto state = std::make_shared<ListState>();
    state->bucket = bucket;
    state->prefix = prefix;
    state->callback = std::move(callback);
    listNextPage(self, state);
}

void GcsClient::listNextPage(const std::shared_ptr<GcsClient> &self,
                             const std::shared_ptr<ListState> &state)
{
    std::vector<std::pair<std::string, std::string>> query;
    if (!state->prefix.empty())
        query.emplace_back("prefix", state->prefix);
    if (!state->marker.empty())
        query.emplace_back("marker", state->marker);
    sendSigned(
        Get,
        state->bucket,
        "",
        std::move(query),
        {},
        {},
        [self, state](const S3Result &result) mutable {
            if (!result.ok() || !result.response)
            {
                if (state->callback)
                    state->callback(result, std::move(state->keys));
                return;
            }
            const std::string_view body = result.response->getBody();
            const std::vector<std::string> pageKeys =
                extractListKeys(body);
            for (const std::string &key : pageKeys)
                state->keys.push_back(key);
            const std::string nextMarker =
                S3Client::extractXmlText(body, "NextMarker");
            const bool truncated =
                S3Client::extractXmlText(body, "IsTruncated") == "true";
            if (truncated && !nextMarker.empty() &&
                nextMarker != state->marker && state->pages < kMaxListPages)
            {
                // Guard: a repeated marker means the service is not
                // advancing; stop instead of looping forever.
                state->marker = nextMarker;
                ++state->pages;
                self->listNextPage(self, state);
                return;
            }
            if (state->callback)
                state->callback(result, std::move(state->keys));
        });
}

#if defined(__cpp_impl_coroutine)
Task<S3Result> GcsClient::sendCoro(
    HttpMethod method,
    const std::string &bucket,
    const std::string &key,
    std::vector<std::pair<std::string, std::string>> query,
    std::string body,
    std::string_view contentType)
{
    std::string error;
    auto request = buildSignedRequest(method,
                                      bucket,
                                      key,
                                      query,
                                      std::move(body),
                                      contentType,
                                      error);
    if (!request)
        co_return makeValidationResult(error);
    S3Result out;
    try
    {
        auto response =
            co_await defaultClient_->sendRequestCoro(request,
                                                     config_.timeoutSeconds);
        out.result = ReqResult::Ok;
        out.response = response;
    }
    catch (const HttpException &e)
    {
        out.result = e.code();
        out.errorMessage = e.what();
        co_return out;
    }
    fillErrorFromResponse(out);
    co_return out;
}

Task<S3Result> GcsClient::getObjectCoro(const std::string &bucket,
                                        const std::string &key)
{
    co_return co_await sendCoro(Get, bucket, key, {}, {}, {});
}

Task<S3Result> GcsClient::putObjectCoro(const std::string &bucket,
                                        const std::string &key,
                                        std::string body,
                                        std::string_view contentType)
{
    co_return co_await sendCoro(Put,
                                bucket,
                                key,
                                {},
                                std::move(body),
                                contentType);
}

Task<S3Result> GcsClient::headObjectCoro(const std::string &bucket,
                                         const std::string &key)
{
    co_return co_await sendCoro(Head, bucket, key, {}, {}, {});
}

Task<S3Result> GcsClient::deleteObjectCoro(const std::string &bucket,
                                           const std::string &key)
{
    co_return co_await sendCoro(Delete, bucket, key, {}, {}, {});
}
#endif

}
}
