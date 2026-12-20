#include <drogon/s3/S3Client.h>

#include <algorithm>
#include <cctype>
#include <utility>

namespace drogon
{
namespace s3
{
namespace
{
constexpr size_t kDefaultPartSize = 8 * 1024 * 1024;
constexpr size_t kMinPartSize = 5 * 1024 * 1024;
constexpr size_t kMaxParts = 10000;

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

bool isDnsCompatibleBucket(const std::string &bucket)
{
    if (bucket.empty() || bucket.size() > 63)
        return false;
    for (const char ch : bucket)
    {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (!(std::islower(c) || std::isdigit(c) || c == '-' || c == '.'))
            return false;
    }
    const unsigned char first = static_cast<unsigned char>(bucket.front());
    const unsigned char last = static_cast<unsigned char>(bucket.back());
    if (!std::islower(first) && !std::isdigit(first))
        return false;
    if (!std::islower(last) && !std::isdigit(last))
        return false;
    if (bucket.find("..") != std::string::npos)
        return false;
    bool allDigitsAndDots = true;
    for (const char ch : bucket)
    {
        if (!std::isdigit(static_cast<unsigned char>(ch)) && ch != '.')
            allDigitsAndDots = false;
    }
    return !allDigitsAndDots;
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

void appendXmlEscaped(std::string &out, std::string_view value)
{
    for (const char ch : value)
    {
        switch (ch)
        {
            case '&':
                out.append("&amp;");
                break;
            case '<':
                out.append("&lt;");
                break;
            case '>':
                out.append("&gt;");
                break;
            case '"':
                out.append("&quot;");
                break;
            case '\'':
                out.append("&apos;");
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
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
        result.response->getHeader("x-amz-request-id");
    if (!requestId.empty())
        result.requestId = requestId;
    if (result.statusCode < 300)
        return;
    const std::string_view body = result.response->getBody();
    result.errorCode = S3Client::extractXmlText(body, "Code");
    result.errorMessage = S3Client::extractXmlText(body, "Message");
    if (result.requestId.empty())
        result.requestId = S3Client::extractXmlText(body, "RequestId");
    if (result.requestId.empty())
        result.requestId = S3Client::extractXmlText(body, "RequestID");
}

S3Result makeValidationResult(std::string message)
{
    S3Result result;
    result.result = ReqResult::BadResponse;
    result.errorCode = "InvalidRequest";
    result.errorMessage = std::move(message);
    return result;
}
}

S3Client::S3Client(S3Config config, HttpClientPtr defaultClient)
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
                                           "s3"});
}

void S3Client::setSsrfPolicy(const security::SsrfPolicy &policy)
{
    config_.ssrfPolicy = policy;
    config_.ssrfGuardEnabled = true;
    if (defaultClient_)
        defaultClient_->setSsrfPolicy(policy);
    std::lock_guard<std::mutex> lock(clientsMutex_);
    for (auto &[bucket, entry] : bucketClients_)
    {
        (void)bucket;
        if (entry.client)
            entry.client->setSsrfPolicy(policy);
    }
}

S3Client::S3Client(S3Config config)
    : S3Client(std::move(config), HttpClientPtr{})
{
}

std::shared_ptr<S3Client> S3Client::create(S3Config config,
                                           HttpClientPtr defaultClient)
{
    return std::shared_ptr<S3Client>(
        new S3Client(std::move(config), std::move(defaultClient)));
}

std::string S3Client::extractXmlText(std::string_view xml,
                                     std::string_view tag)
{
    std::string open = "<";
    open.append(tag);
    open.push_back('>');
    const size_t begin = xml.find(open);
    if (begin == std::string_view::npos)
        return {};
    std::string close = "</";
    close.append(tag);
    close.push_back('>');
    const size_t valueBegin = begin + open.size();
    const size_t end = xml.find(close, valueBegin);
    if (end == std::string_view::npos)
        return {};
    return std::string(xml.substr(valueBegin, end - valueBegin));
}

namespace
{
void appendCodepointAsUtf8(std::string &out, uint32_t cp)
{
    // Invalid code points become U+FFFD REPLACEMENT CHARACTER.
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        cp = 0xFFFD;
    if (cp < 0x80)
    {
        out.push_back(static_cast<char>(cp));
    }
    else if (cp < 0x800)
    {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    else if (cp < 0x10000)
    {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool parseNumericEntity(std::string_view entity, uint32_t &cpOut)
{
    // entity is the text between '&' and ';', e.g. "#65" or "#x41".
    if (entity.size() < 2 || entity[0] != '#')
        return false;
    const bool hex = entity.size() > 2 && (entity[1] == 'x' || entity[1] == 'X');
    const size_t digitsBegin = hex ? 2 : 1;
    if (entity.size() <= digitsBegin || entity.size() - digitsBegin > 8)
        return false;
    const unsigned base = hex ? 16u : 10u;
    uint32_t value = 0;
    for (size_t i = digitsBegin; i < entity.size(); ++i)
    {
        const char c = entity[i];
        unsigned digit = 0;
        if (c >= '0' && c <= '9')
            digit = static_cast<unsigned>(c - '0');
        else if (hex && c >= 'a' && c <= 'f')
            digit = static_cast<unsigned>(c - 'a' + 10);
        else if (hex && c >= 'A' && c <= 'F')
            digit = static_cast<unsigned>(c - 'A' + 10);
        else
            return false;
        value = value * base + digit;
        if (value > 0x10FFFF)
            return false;
    }
    cpOut = value;
    return true;
}
}  // namespace

std::string S3Client::xmlUnescape(std::string_view text)
{
    if (text.find('&') == std::string_view::npos)
        return std::string(text);
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size())
    {
        if (text[i] != '&')
        {
            out.push_back(text[i++]);
            continue;
        }
        const size_t semi = text.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 12)
        {
            // Not a well-formed entity within a plausible length;
            // emit the '&' literally and keep scanning.
            out.push_back(text[i++]);
            continue;
        }
        const std::string_view entity = text.substr(i + 1, semi - i - 1);
        if (entity == "amp")
            out.push_back('&');
        else if (entity == "lt")
            out.push_back('<');
        else if (entity == "gt")
            out.push_back('>');
        else if (entity == "quot")
            out.push_back('"');
        else if (entity == "apos")
            out.push_back('\'');
        else
        {
            uint32_t cp = 0;
            if (!parseNumericEntity(entity, cp))
            {
                out.push_back(text[i++]);
                continue;
            }
            appendCodepointAsUtf8(out, cp);
        }
        i = semi + 1;
    }
    return out;
}

bool S3Client::useVirtualHosted(const std::string &bucket) const
{
    if (config_.addressingStyle != AddressingStyle::kVirtualHosted)
        return false;
    if (!endpointValid_ || host_.empty() ||
        host_.front() == '[' ||
        host_.find(':') != std::string::npos)
    {
        return false;
    }
    return isDnsCompatibleBucket(bucket);
}

HttpClientPtr S3Client::clientForBucket(const std::string &bucket)
{
    if (!useVirtualHosted(bucket))
        return defaultClient_;
    std::lock_guard<std::mutex> lock(clientsMutex_);
    const auto it = bucketClients_.find(bucket);
    if (it != bucketClients_.end())
    {
        it->second.lastUsed = ++bucketClientClock_;
        return it->second.client;
    }
    const size_t cap =
        config_.maxBucketClients > 0 ? config_.maxBucketClients : 64;
    while (bucketClients_.size() >= cap)
    {
        auto lru = bucketClients_.begin();
        for (auto cur = bucketClients_.begin();
             cur != bucketClients_.end(); ++cur)
        {
            if (cur->second.lastUsed < lru->second.lastUsed)
                lru = cur;
        }
        bucketClients_.erase(lru);
    }
    const std::string hostString = scheme_ + "://" + bucket + "." + host_ +
                                   portSuffix_;
    auto client = HttpClient::newHttpClient(hostString);
    if (config_.ssrfGuardEnabled)
        client->setSsrfPolicy(config_.ssrfPolicy);
    bucketClients_.emplace(bucket,
                           BucketClientEntry{client, ++bucketClientClock_});
    return client;
}

HttpRequestPtr S3Client::buildSignedRequest(
    HttpMethod method,
    const std::string &bucket,
    const std::string &key,
    const std::vector<std::pair<std::string, std::string>> &query,
    std::string body,
    std::string_view contentType,
    HttpClientPtr &clientOut,
    std::string &errorOut)
{
    clientOut.reset();
    if (!endpointValid_)
    {
        errorOut = "invalid S3 endpoint";
        return nullptr;
    }
    if (bucket.empty())
    {
        errorOut = "bucket must not be empty";
        return nullptr;
    }
    if (key.empty())
    {
        errorOut = "key must not be empty";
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
    clientOut = clientForBucket(bucket);
    if (!clientOut)
    {
        errorOut = "no HTTP client available for endpoint";
        return nullptr;
    }

    const bool virtualHosted = useVirtualHosted(bucket);
    const std::string encodedKey = encodeKey(key);
    std::string canonicalUri;
    std::string signedHost;
    if (virtualHosted)
    {
        canonicalUri = "/" + encodedKey;
        signedHost = bucket + "." + host_ + portSuffix_;
    }
    else
    {
        canonicalUri = "/" + SigV4Signer::uriEncode(bucket, true) + "/" +
                       encodedKey;
        signedHost = host_ + portSuffix_;
    }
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
    {
        signRequest.headers.emplace_back("x-amz-security-token",
                                         config_.sessionToken);
    }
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

void S3Client::finishWithValidationError(S3Callback &callback,
                                         std::string message) const
{
    if (callback)
        callback(makeValidationResult(std::move(message)));
}

bool S3Client::sendSigned(
    HttpMethod method,
    const std::string &bucket,
    const std::string &key,
    std::vector<std::pair<std::string, std::string>> query,
    std::string body,
    std::string_view contentType,
    S3Callback callback)
{
    HttpClientPtr client;
    std::string error;
    auto request = buildSignedRequest(method,
                                      bucket,
                                      key,
                                      query,
                                      std::move(body),
                                      contentType,
                                      client,
                                      error);
    if (!request)
    {
        finishWithValidationError(callback, std::move(error));
        return false;
    }
    client->sendRequest(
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

void S3Client::getObject(const std::string &bucket,
                         const std::string &key,
                         S3Callback callback)
{
    sendSigned(Get, bucket, key, {}, {}, {}, std::move(callback));
}

void S3Client::putObject(const std::string &bucket,
                         const std::string &key,
                         std::string body,
                         std::string_view contentType,
                         S3Callback callback)
{
    sendSigned(Put,
               bucket,
               key,
               {},
               std::move(body),
               contentType,
               std::move(callback));
}

void S3Client::headObject(const std::string &bucket,
                          const std::string &key,
                          S3Callback callback)
{
    sendSigned(Head, bucket, key, {}, {}, {}, std::move(callback));
}

void S3Client::deleteObject(const std::string &bucket,
                            const std::string &key,
                            S3Callback callback)
{
    sendSigned(Delete, bucket, key, {}, {}, {}, std::move(callback));
}

void S3Client::createMultipartUpload(const std::string &bucket,
                                     const std::string &key,
                                     S3Callback callback)
{
    sendSigned(Post,
               bucket,
               key,
               {{"uploads", ""}},
               {},
               {},
               std::move(callback));
}

void S3Client::uploadPart(const std::string &bucket,
                          const std::string &key,
                          const std::string &uploadId,
                          int partNumber,
                          std::string_view data,
                          S3Callback callback)
{
    if (uploadId.empty() || partNumber < 1 || partNumber > 10000)
    {
        finishWithValidationError(callback, "invalid part upload");
        return;
    }
    sendSigned(Put,
               bucket,
               key,
               {{"partNumber", std::to_string(partNumber)},
                {"uploadId", uploadId}},
               std::string(data),
               {},
               std::move(callback));
}

void S3Client::completeMultipartUpload(
    const std::string &bucket,
    const std::string &key,
    const std::string &uploadId,
    const std::vector<S3PartInfo> &parts,
    S3Callback callback)
{
    if (uploadId.empty() || parts.empty())
    {
        finishWithValidationError(callback, "invalid complete upload");
        return;
    }
    std::vector<S3PartInfo> sorted = parts;
    std::sort(sorted.begin(),
              sorted.end(),
              [](const S3PartInfo &a, const S3PartInfo &b) {
                  return a.partNumber < b.partNumber;
              });
    std::string body =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<CompleteMultipartUpload>";
    for (const auto &part : sorted)
    {
        std::string eTag = part.eTag;
        if (eTag.size() < 2 || eTag.front() != '"' || eTag.back() != '"')
            eTag = "\"" + eTag + "\"";
        body.append("<Part><PartNumber>");
        body.append(std::to_string(part.partNumber));
        body.append("</PartNumber><ETag>");
        appendXmlEscaped(body, eTag);
        body.append("</ETag></Part>");
    }
    body.append("</CompleteMultipartUpload>");
    sendSigned(Post,
               bucket,
               key,
               {{"uploadId", uploadId}},
               std::move(body),
               "application/xml",
               [callback = std::move(callback)](const S3Result &result) {
                   S3Result out = result;
                   if (out.ok() && out.response &&
                       out.response->getBody().find("<Error>") !=
                           std::string_view::npos)
                   {
                       const std::string_view bodyView =
                           out.response->getBody();
                       out.errorCode = extractXmlText(bodyView, "Code");
                       out.errorMessage = extractXmlText(bodyView, "Message");
                       out.result = ReqResult::BadResponse;
                   }
                   if (callback)
                       callback(out);
               });
}

void S3Client::abortMultipartUpload(const std::string &bucket,
                                    const std::string &key,
                                    const std::string &uploadId,
                                    S3Callback callback)
{
    if (uploadId.empty())
    {
        finishWithValidationError(callback, "invalid abort upload");
        return;
    }
    sendSigned(Delete,
               bucket,
               key,
               {{"uploadId", uploadId}},
               {},
               {},
               std::move(callback));
}

void S3Client::uploadObjectMultipart(const std::string &bucket,
                                     const std::string &key,
                                     std::string data,
                                     size_t partSize,
                                     S3Callback callback)
{
    size_t effectivePartSize = partSize == 0 ? kDefaultPartSize : partSize;
    if (data.size() <= effectivePartSize)
    {
        putObject(bucket, key, std::move(data), {}, std::move(callback));
        return;
    }
    if (effectivePartSize < kMinPartSize)
        effectivePartSize = kMinPartSize;
    const size_t partCount = (data.size() + effectivePartSize - 1) /
                             effectivePartSize;
    if (partCount > kMaxParts)
    {
        finishWithValidationError(callback, "object requires too many parts");
        return;
    }

    struct State
    {
        std::string bucket;
        std::string key;
        std::string data;
        std::string uploadId;
        size_t partSize{0};
        size_t partCount{0};
        size_t nextPart{0};
        std::vector<S3PartInfo> parts;
        S3Callback callback;
    };
    // The multipart chain is asynchronous and calls member functions
    // from HTTP callbacks. Capture a strong self-reference so the
    // client cannot be destroyed mid-chain (use-after-free); the chain
    // then completes or aborts cleanly. A client not managed by
    // shared_ptr cannot provide one, so report that instead of
    // risking dangling `this` captures.
    std::shared_ptr<S3Client> self;
    try
    {
        self = shared_from_this();
    }
    catch (const std::bad_weak_ptr &)
    {
        finishWithValidationError(
            callback,
            "uploadObjectMultipart requires an S3Client managed by "
            "std::shared_ptr (use S3Client::create)");
        return;
    }

    auto state = std::make_shared<State>();
    state->bucket = bucket;
    state->key = key;
    state->data = std::move(data);
    state->partSize = effectivePartSize;
    state->partCount = partCount;
    state->callback = std::move(callback);

    createMultipartUpload(
        bucket,
        key,
        [self, state](const S3Result &result) {
            if (!result.ok())
            {
                if (state->callback)
                    state->callback(result);
                return;
            }
            std::string_view body;
            if (result.response)
                body = result.response->getBody();
            state->uploadId = extractXmlText(body, "UploadId");
            if (state->uploadId.empty())
            {
                S3Result failure = result;
                failure.result = ReqResult::BadResponse;
                failure.errorCode = "InvalidResponse";
                failure.errorMessage =
                    "InitiateMultipartUpload response has no UploadId";
                if (state->callback)
                    state->callback(failure);
                return;
            }

            auto step = std::make_shared<std::function<void()>>();
            std::weak_ptr<std::function<void()>> weakStep = step;
            *step = [self, state, weakStep]() {
                auto step = weakStep.lock();
                if (!step)
                    return;
                if (state->nextPart >= state->partCount)
                {
                    self->completeMultipartUpload(
                        state->bucket,
                        state->key,
                        state->uploadId,
                        state->parts,
                        [self, state](const S3Result &completeResult) {
                            if (completeResult.ok())
                            {
                                if (state->callback)
                                    state->callback(completeResult);
                                return;
                            }
                            self->abortMultipartUpload(
                                state->bucket,
                                state->key,
                                state->uploadId,
                                [state, completeResult](const S3Result &) {
                                    if (state->callback)
                                        state->callback(completeResult);
                                });
                        });
                    return;
                }
                const size_t index = state->nextPart;
                const size_t offset = index * state->partSize;
                const size_t length =
                    (std::min)(state->partSize, state->data.size() - offset);
                const int partNumber = static_cast<int>(index + 1);
                self->uploadPart(
                    state->bucket,
                    state->key,
                    state->uploadId,
                    partNumber,
                    std::string_view(state->data).substr(offset, length),
                    [self, state, step, partNumber](const S3Result &result) {
                        if (!result.ok())
                        {
                            self->abortMultipartUpload(
                                state->bucket,
                                state->key,
                                state->uploadId,
                                [state, result](const S3Result &) {
                                    if (state->callback)
                                        state->callback(result);
                                });
                            return;
                        }
                        S3PartInfo info;
                        info.partNumber = partNumber;
                        if (result.response)
                            info.eTag = result.response->getHeader("etag");
                        state->parts.push_back(std::move(info));
                        ++state->nextPart;
                        (*step)();
                    });
            };
            (*step)();
        });
}

#ifdef __cpp_impl_coroutine
Task<S3Result> S3Client::sendCoro(HttpMethod method,
                            const std::string &bucket,
                            const std::string &key,
                            std::string body,
                            std::string_view contentType)
{
    HttpClientPtr client;
    std::string error;
    auto request = buildSignedRequest(method,
                                      bucket,
                                      key,
                                      {},
                                      std::move(body),
                                      contentType,
                                      client,
                                      error);
    if (!request)
        co_return makeValidationResult(error);
    S3Result out;
    try
    {
        auto response =
            co_await client->sendRequestCoro(request, config_.timeoutSeconds);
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

Task<S3Result> S3Client::getObjectCoro(const std::string &bucket,
                                 const std::string &key)
{
    co_return co_await sendCoro(Get, bucket, key, {}, {});
}

Task<S3Result> S3Client::putObjectCoro(const std::string &bucket,
                                 const std::string &key,
                                 std::string body,
                                 std::string_view contentType)
{
    co_return co_await sendCoro(Put,
                                bucket,
                                key,
                                std::move(body),
                                contentType);
}

Task<S3Result> S3Client::headObjectCoro(const std::string &bucket,
                                  const std::string &key)
{
    co_return co_await sendCoro(Head, bucket, key, {}, {});
}

Task<S3Result> S3Client::deleteObjectCoro(const std::string &bucket,
                                    const std::string &key)
{
    co_return co_await sendCoro(Delete, bucket, key, {}, {});
}
#endif

}
}
