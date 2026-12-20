#include <drogon/s3/AzureBlobClient.h>

#include <drogon/s3/SigV4Signer.h>
#include <drogon/utils/Utilities.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <ctime>
#include <utility>
namespace drogon
{
namespace s3
{
namespace
{

bool parseEndpoint(const std::string &endpoint,
                   std::string &host,
                   std::string &portSuffix,
                   std::string &pathPrefix)
{
    std::string_view rest;
    if (endpoint.compare(0, 7, "http://") == 0)
    {
        rest = std::string_view(endpoint).substr(7);
    }
    else if (endpoint.compare(0, 8, "https://") == 0)
    {
        rest = std::string_view(endpoint).substr(8);
    }
    else
    {
        return false;
    }
    if (rest.empty())
        return false;
    const size_t slash = rest.find('/');
    std::string_view authority = rest;
    pathPrefix.clear();
    if (slash != std::string_view::npos)
    {
        authority = rest.substr(0, slash);
        pathPrefix.assign(rest.substr(slash));
        while (!pathPrefix.empty() && pathPrefix.back() == '/')
            pathPrefix.pop_back();
    }
    if (authority.empty() ||
        authority.find('@') != std::string_view::npos ||
        authority.find_first_of(" \t\r\n") != std::string_view::npos)
    {
        return false;
    }
    const size_t colon = authority.rfind(':');
    const bool ipv6 = authority.front() == '[';
    if (!ipv6 && colon != std::string_view::npos)
    {
        host.assign(authority.substr(0, colon));
        portSuffix.assign(authority.substr(colon));
    }
    else
    {
        host.assign(authority);
        portSuffix.clear();
    }
    return !host.empty();
}

std::string encodeBlobName(const std::string &blob)
{
    std::string out;
    size_t start = 0;
    while (start <= blob.size())
    {
        const size_t slash = blob.find('/', start);
        const std::string_view segment =
            slash == std::string::npos
                ? std::string_view(blob).substr(start)
                : std::string_view(blob).substr(start, slash - start);
        out.append(SigV4Signer::uriEncode(segment, true));
        if (slash == std::string::npos)
            break;
        out.push_back('/');
        start = slash + 1;
    }
    return out;
}

std::string buildWireQuery(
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

std::string formatHttpDate(std::time_t when)
{
    static constexpr std::array<const char *, 7> kWeekdays = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static constexpr std::array<const char *, 12> kMonths = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    std::tm tm{};
#if defined(_WIN32)
    _gmtime64_s(&tm, &when);
#else
    gmtime_r(&when, &tm);
#endif
    char buffer[48];
    const auto appendField = [](char *&cursor, int value, int width) {
        char digits[16];
        const auto result =
            std::to_chars(digits, digits + sizeof(digits), value);
        const auto count = static_cast<size_t>(result.ptr - digits);
        for (size_t pad = static_cast<size_t>(width); pad > count; --pad)
            *cursor++ = '0';
        for (size_t i = 0; i < count; ++i)
            *cursor++ = digits[i];
    };
    char *cursor = buffer;
    const auto appendText = [&cursor](const char *text) {
        while (*text)
            *cursor++ = *text++;
    };
    const int wday = tm.tm_wday >= 0 && tm.tm_wday < 7 ? tm.tm_wday : 0;
    const int mon = tm.tm_mon >= 0 && tm.tm_mon < 12 ? tm.tm_mon : 0;
    appendText(kWeekdays[static_cast<size_t>(wday)]);
    *cursor++ = ',';
    *cursor++ = ' ';
    appendField(cursor, tm.tm_mday, 2);
    *cursor++ = ' ';
    appendText(kMonths[static_cast<size_t>(mon)]);
    *cursor++ = ' ';
    appendField(cursor, tm.tm_year + 1900, 4);
    *cursor++ = ' ';
    appendField(cursor, tm.tm_hour, 2);
    *cursor++ = ':';
    appendField(cursor, tm.tm_min, 2);
    *cursor++ = ':';
    appendField(cursor, tm.tm_sec, 2);
    *cursor++ = ' ';
    appendText("GMT");
    *cursor = '\0';
    return std::string(buffer, static_cast<size_t>(cursor - buffer));
}

std::string formatIso8601Utc(std::time_t when)
{
    std::tm tm{};
#if defined(_WIN32)
    _gmtime64_s(&tm, &when);
#else
    gmtime_r(&when, &tm);
#endif
    char buffer[32];
    char *cursor = buffer;
    const auto appendField = [&cursor](int value, int width) {
        char digits[16];
        const auto result =
            std::to_chars(digits, digits + sizeof(digits), value);
        const auto count = static_cast<size_t>(result.ptr - digits);
        for (size_t pad = static_cast<size_t>(width); pad > count; --pad)
            *cursor++ = '0';
        for (size_t i = 0; i < count; ++i)
            *cursor++ = digits[i];
    };
    appendField(tm.tm_year + 1900, 4);
    *cursor++ = '-';
    appendField(tm.tm_mon + 1, 2);
    *cursor++ = '-';
    appendField(tm.tm_mday, 2);
    *cursor++ = 'T';
    appendField(tm.tm_hour, 2);
    *cursor++ = ':';
    appendField(tm.tm_min, 2);
    *cursor++ = ':';
    appendField(tm.tm_sec, 2);
    *cursor++ = 'Z';
    *cursor = '\0';
    return std::string(buffer, static_cast<size_t>(cursor - buffer));
}

std::string decodeAccountKey(const std::string &accountKeyBase64)
{
    return utils::base64Decode(std::string_view(accountKeyBase64));
}

std::string signStringToSign(const std::string &keyBytes,
                             const std::string &stringToSign)
{
    const std::string mac = utils::hmacSha256(keyBytes, stringToSign);
    return utils::base64Encode(std::string_view(mac));
}

std::string canonicalResource(
    const std::string &accountName,
    const std::string &container,
    const std::string &blob,
    const std::vector<std::pair<std::string, std::string>> &query)
{
    std::string out = "/" + accountName + "/" + container;
    if (!blob.empty())
    {
        out.push_back('/');
        out.append(blob);
    }
    std::vector<std::pair<std::string, std::string>> sorted = query;
    std::stable_sort(sorted.begin(),
                     sorted.end(),
                     [](const auto &a, const auto &b) {
                         if (a.first != b.first)
                             return a.first < b.first;
                         return a.second < b.second;
                     });
    for (const auto &pair : sorted)
    {
        out.push_back('\n');
        std::string name = pair.first;
        for (char &ch : name)
        {
            ch = static_cast<char>(
                std::tolower(static_cast<unsigned char>(ch)));
        }
        out.append(name);
        out.push_back(':');
        out.append(pair.second);
    }
    return out;
}

std::string canonicalizedHeaders(
    const std::vector<std::pair<std::string, std::string>> &headers)
{
    std::vector<std::pair<std::string, std::string>> sorted = headers;
    std::stable_sort(sorted.begin(),
                     sorted.end(),
                     [](const auto &a, const auto &b) {
                         return a.first < b.first;
                     });
    std::string out;
    for (const auto &pair : sorted)
    {
        out.append(pair.first);
        out.push_back(':');
        out.append(pair.second);
        out.push_back('\n');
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
    const std::string requestId = result.response->getHeader("x-ms-request-id");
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

std::vector<std::string> extractListNames(std::string_view xml)
{
    std::vector<std::string> names;
    size_t pos = 0;
    while (true)
    {
        const size_t begin = xml.find("<Blob>", pos);
        if (begin == std::string_view::npos)
            break;
        const size_t end = xml.find("</Blob>", begin);
        if (end == std::string_view::npos)
            break;
        const std::string_view block =
            xml.substr(begin + 6, end - (begin + 6));
        // Blob names are XML-escaped (&amp; &lt; ... and numeric
        // character references); decode them so callers see the real
        // names.
        std::string name =
            S3Client::xmlUnescape(S3Client::extractXmlText(block, "Name"));
        if (!name.empty())
            names.push_back(std::move(name));
        pos = end + 7;
    }
    return names;
}

// Safety valve for the pagination chain: at the service's default
// page size (5000 blobs) this allows up to 5M names before giving
// up.
constexpr size_t kMaxListPages = 1000;

}

AzureBlobClient::AzureBlobClient(AzureBlobConfig config,
                                 HttpClientPtr defaultClient)
    : config_(std::move(config)), defaultClient_(std::move(defaultClient))
{
    endpoint_ = config_.endpoint;
    if (endpoint_.empty() && !config_.accountName.empty())
    {
        endpoint_ = "https://" + config_.accountName +
                    ".blob.core.windows.net";
    }
    endpointValid_ = parseEndpoint(endpoint_, host_, portSuffix_, pathPrefix_);
    if (!defaultClient_ && endpointValid_)
    {
        defaultClient_ = HttpClient::newHttpClient(endpoint_);
    }
    if (config_.ssrfGuardEnabled && defaultClient_)
    {
        defaultClient_->setSsrfPolicy(config_.ssrfPolicy);
    }
    if (!config_.accountKeyBase64.empty())
        accountKeyBytes_ = decodeAccountKey(config_.accountKeyBase64);
}

void AzureBlobClient::setSsrfPolicy(const security::SsrfPolicy &policy)
{
    config_.ssrfPolicy = policy;
    config_.ssrfGuardEnabled = true;
    if (defaultClient_)
        defaultClient_->setSsrfPolicy(policy);
}

AzureBlobClient::AzureBlobClient(AzureBlobConfig config)
    : AzureBlobClient(std::move(config), HttpClientPtr{})
{
}

std::shared_ptr<AzureBlobClient> AzureBlobClient::create(
    AzureBlobConfig config,
    HttpClientPtr defaultClient)
{
    return std::shared_ptr<AzureBlobClient>(
        new AzureBlobClient(std::move(config), std::move(defaultClient)));
}

HttpRequestPtr AzureBlobClient::buildSignedRequest(
    HttpMethod method,
    const std::string &container,
    const std::string &blob,
    const std::vector<std::pair<std::string, std::string>> &query,
    std::string body,
    std::string_view contentType,
    std::string &errorOut)
{
    if (!endpointValid_)
    {
        errorOut = "invalid Azure endpoint";
        return nullptr;
    }
    if (container.empty())
    {
        errorOut = "container must not be empty";
        return nullptr;
    }
    if (config_.accountName.empty() || config_.accountKeyBase64.empty())
    {
        errorOut = "account name and key are required";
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
    const bool hasBody = method == Put || method == Post;
    if (hasBody && body.size() > config_.maxBufferedBytes)
    {
        errorOut = "body exceeds the buffered size cap";
        return nullptr;
    }

    const std::string verb(to_string_view(method));
    const std::string contentLength =
        hasBody ? std::to_string(body.size()) : std::string{};
    const std::string date = formatHttpDate(std::time(nullptr));
    std::vector<std::pair<std::string, std::string>> msHeaders = {
        {"x-ms-date", date}, {"x-ms-version", config_.apiVersion}};
    if (method == Put && !blob.empty())
        msHeaders.emplace_back("x-ms-blob-type", "BlockBlob");

    // Azure SharedKey string-to-sign (service version 2018-11-09+):
    //   Verb \n Content-Encoding \n Content-Language \n
    //   Content-Length \n Content-MD5 \n Content-Type \n Date \n
    //   If-Modified-Since \n If-Match \n If-None-Match \n
    //   If-Unmodified-Since \n Range \n CanonicalizedHeaders \n
    //   CanonicalizedResource
    // All eleven header fields must be present even when empty; the
    // previously missing Range line made every signature mismatch.
    // Per the SharedKey spec ("If you set x-ms-date, construct the
    // signature with an empty value for the Date header"), the Date
    // field stays empty because this client authenticates with
    // x-ms-date instead of a Date header.
    std::string stringToSign;
    stringToSign.append(verb);
    stringToSign.push_back('\n');
    stringToSign.push_back('\n');  // Content-Encoding
    stringToSign.push_back('\n');  // Content-Language
    stringToSign.append(contentLength);
    stringToSign.push_back('\n');
    stringToSign.push_back('\n');  // Content-MD5
    stringToSign.append(contentType);
    stringToSign.push_back('\n');
    stringToSign.push_back('\n');  // Date (empty: x-ms-date is used)
    stringToSign.push_back('\n');  // If-Modified-Since
    stringToSign.push_back('\n');  // If-Match
    stringToSign.push_back('\n');  // If-None-Match
    stringToSign.push_back('\n');  // If-Unmodified-Since
    stringToSign.push_back('\n');  // Range
    stringToSign.append(canonicalizedHeaders(msHeaders));
    stringToSign.append(
        canonicalResource(config_.accountName, container, blob, query));

    if (accountKeyBytes_.empty())
    {
        errorOut = "account key is not valid base64";
        return nullptr;
    }
    const std::string signature =
        signStringToSign(accountKeyBytes_, stringToSign);

    const std::string encodedBlob = encodeBlobName(blob);
    std::string wirePath = pathPrefix_ + "/" +
                           SigV4Signer::uriEncode(container, true);
    if (!blob.empty())
    {
        wirePath.push_back('/');
        wirePath.append(encodedBlob);
    }
    const std::string wireQuery = buildWireQuery(query);
    if (!wireQuery.empty())
    {
        wirePath.push_back('?');
        wirePath.append(wireQuery);
    }

    auto request = HttpRequest::newHttpRequest();
    request->setMethod(method);
    request->setPathEncode(false);
    request->setPath(wirePath);
    request->addHeader("host", host_ + portSuffix_);
    request->addHeader("x-ms-date", date);
    request->addHeader("x-ms-version", config_.apiVersion);
    if (method == Put && !blob.empty())
        request->addHeader("x-ms-blob-type", "BlockBlob");
    if (!contentType.empty())
        request->setContentTypeString(contentType);
    request->addHeader("authorization", "SharedKey " +
                                            config_.accountName + ":" +
                                            signature);
    if (hasBody)
        request->setBody(std::move(body));
    return request;
}

void AzureBlobClient::finishWithValidationError(AzureCallback &callback,
                                                std::string message) const
{
    if (callback)
        callback(makeValidationResult(std::move(message)));
}

bool AzureBlobClient::sendSigned(
    HttpMethod method,
    const std::string &container,
    const std::string &blob,
    std::vector<std::pair<std::string, std::string>> query,
    std::string body,
    std::string_view contentType,
    AzureCallback callback)
{
    std::string error;
    auto request = buildSignedRequest(method,
                                      container,
                                      blob,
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

void AzureBlobClient::getObject(const std::string &container,
                                const std::string &blob,
                                AzureCallback callback)
{
    if (blob.empty())
    {
        finishWithValidationError(callback, "blob must not be empty");
        return;
    }
    sendSigned(Get, container, blob, {}, {}, {}, std::move(callback));
}

void AzureBlobClient::putObject(const std::string &container,
                                const std::string &blob,
                                std::string body,
                                std::string_view contentType,
                                AzureCallback callback)
{
    if (blob.empty())
    {
        finishWithValidationError(callback, "blob must not be empty");
        return;
    }
    sendSigned(Put,
               container,
               blob,
               {},
               std::move(body),
               contentType,
               std::move(callback));
}

void AzureBlobClient::headObject(const std::string &container,
                                 const std::string &blob,
                                 AzureCallback callback)
{
    if (blob.empty())
    {
        finishWithValidationError(callback, "blob must not be empty");
        return;
    }
    sendSigned(Head, container, blob, {}, {}, {}, std::move(callback));
}

void AzureBlobClient::deleteObject(const std::string &container,
                                   const std::string &blob,
                                   AzureCallback callback)
{
    if (blob.empty())
    {
        finishWithValidationError(callback, "blob must not be empty");
        return;
    }
    sendSigned(Delete, container, blob, {}, {}, {}, std::move(callback));
}

void AzureBlobClient::listObjects(const std::string &container,
                                  const std::string &prefix,
                                  AzureListCallback callback)
{
    std::shared_ptr<AzureBlobClient> self;
    try
    {
        self = shared_from_this();
    }
    catch (const std::bad_weak_ptr &)
    {
        // Not shared_ptr-managed: the pagination chain could not keep
        // the client alive across pages, so list a single page only.
        std::vector<std::pair<std::string, std::string>> query = {
            {"resttype", "container"}, {"comp", "list"}};
        if (!prefix.empty())
            query.emplace_back("prefix", prefix);
        sendSigned(
            Get,
            container,
            "",
            std::move(query),
            {},
            {},
            [callback = std::move(callback)](const S3Result &result) mutable {
                std::vector<std::string> names;
                if (result.response)
                    names = extractListNames(result.response->getBody());
                if (callback)
                    callback(result, std::move(names));
            });
        return;
    }
    auto state = std::make_shared<ListState>();
    state->container = container;
    state->prefix = prefix;
    state->callback = std::move(callback);
    listNextPage(self, state);
}

void AzureBlobClient::listNextPage(
    const std::shared_ptr<AzureBlobClient> &self,
    const std::shared_ptr<ListState> &state)
{
    std::vector<std::pair<std::string, std::string>> query = {
        {"resttype", "container"}, {"comp", "list"}};
    if (!state->prefix.empty())
        query.emplace_back("prefix", state->prefix);
    if (!state->marker.empty())
        query.emplace_back("marker", state->marker);
    sendSigned(
        Get,
        state->container,
        "",
        std::move(query),
        {},
        {},
        [self, state](const S3Result &result) mutable {
            if (!result.ok() || !result.response)
            {
                if (state->callback)
                    state->callback(result, std::move(state->names));
                return;
            }
            const std::string_view body = result.response->getBody();
            const std::vector<std::string> pageNames =
                extractListNames(body);
            for (const std::string &name : pageNames)
                state->names.push_back(name);
            const std::string nextMarker =
                S3Client::extractXmlText(body, "NextMarker");
            if (!nextMarker.empty() && nextMarker != state->marker &&
                state->pages < kMaxListPages)
            {
                // Guard: a repeated marker means the service is not
                // advancing; stop instead of looping forever. Azure
                // only includes <NextMarker> when more pages exist.
                state->marker = nextMarker;
                ++state->pages;
                self->listNextPage(self, state);
                return;
            }
            if (state->callback)
                state->callback(result, std::move(state->names));
        });
}

std::string AzureBlobClient::generateSasUrl(
    const std::string &container,
    const std::string &blob,
    const AzureSasOptions &options) const
{
    if (container.empty() || blob.empty() || options.permissions.empty() ||
        options.expiresUnixSeconds <= 0 || config_.accountName.empty() ||
        config_.accountKeyBase64.empty() || !endpointValid_)
    {
        return {};
    }
    const std::string signedVersion = "2018-11-09";
    const std::string startText =
        options.startsUnixSeconds > 0
            ? formatIso8601Utc(
                  static_cast<std::time_t>(options.startsUnixSeconds))
            : std::string{};
    const std::string expiryText = formatIso8601Utc(
        static_cast<std::time_t>(options.expiresUnixSeconds));
    const std::string resource = "/blob/" + config_.accountName + "/" +
                                 container + "/" + blob;

    // Service SAS string-to-sign for sv=2018-11-09 (Blob), per the
    // "Create a service SAS" specification:
    //   sp \n st \n se \n canonicalizedResource \n signedIdentifier \n
    //   signedIP \n spr \n sv \n sr \n signedSnapshotTime \n
    //   rscc \n rscd \n rsce \n rscl \n rsct
    // Optional fields that are not set are empty strings, but their
    // newline separators are still required; the final field (rsct)
    // has no trailing newline.
    std::string stringToSign;
    stringToSign.append(options.permissions);  // sp
    stringToSign.push_back('\n');
    stringToSign.append(startText);  // st
    stringToSign.push_back('\n');
    stringToSign.append(expiryText);  // se
    stringToSign.push_back('\n');
    stringToSign.append(resource);  // canonicalizedResource
    stringToSign.push_back('\n');
    stringToSign.push_back('\n');  // signedIdentifier (empty)
    stringToSign.push_back('\n');  // signedIP (empty)
    stringToSign.append(options.protocol);  // spr
    stringToSign.push_back('\n');
    stringToSign.append(signedVersion);  // sv
    stringToSign.push_back('\n');
    stringToSign.push_back('b');  // sr (blob)
    stringToSign.push_back('\n');
    stringToSign.push_back('\n');  // signedSnapshotTime (empty)
    stringToSign.push_back('\n');  // rscc (empty)
    stringToSign.push_back('\n');  // rscd (empty)
    stringToSign.push_back('\n');  // rsce (empty)
    stringToSign.push_back('\n');  // rscl (empty)
    // rsct (empty) is the final field: no trailing newline.

    if (accountKeyBytes_.empty())
        return {};
    const std::string signature =
        signStringToSign(accountKeyBytes_, stringToSign);

    std::string url = endpoint_;
    while (!url.empty() && url.back() == '/')
        url.pop_back();
    url.push_back('/');
    url.append(SigV4Signer::uriEncode(container, true));
    url.push_back('/');
    url.append(encodeBlobName(blob));
    url.append("?sv=");
    url.append(signedVersion);
    url.append("&sr=b&sp=");
    url.append(SigV4Signer::uriEncode(options.permissions, true));
    if (!startText.empty())
    {
        url.append("&st=");
        url.append(SigV4Signer::uriEncode(startText, true));
    }
    url.append("&se=");
    url.append(SigV4Signer::uriEncode(expiryText, true));
    if (!options.protocol.empty())
    {
        url.append("&spr=");
        url.append(SigV4Signer::uriEncode(options.protocol, true));
    }
    url.append("&sig=");
    url.append(SigV4Signer::uriEncode(signature, true));
    return url;
}

#if defined(__cpp_impl_coroutine)
Task<S3Result> AzureBlobClient::sendCoro(
    HttpMethod method,
    const std::string &container,
    const std::string &blob,
    std::vector<std::pair<std::string, std::string>> query,
    std::string body,
    std::string_view contentType)
{
    std::string error;
    auto request = buildSignedRequest(method,
                                      container,
                                      blob,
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

Task<S3Result> AzureBlobClient::getObjectCoro(const std::string &container,
                                              const std::string &blob)
{
    co_return co_await sendCoro(Get, container, blob, {}, {}, {});
}

Task<S3Result> AzureBlobClient::putObjectCoro(const std::string &container,
                                              const std::string &blob,
                                              std::string body,
                                              std::string_view contentType)
{
    co_return co_await sendCoro(Put,
                                container,
                                blob,
                                {},
                                std::move(body),
                                contentType);
}

Task<S3Result> AzureBlobClient::headObjectCoro(const std::string &container,
                                               const std::string &blob)
{
    co_return co_await sendCoro(Head, container, blob, {}, {}, {});
}

Task<S3Result> AzureBlobClient::deleteObjectCoro(const std::string &container,
                                                 const std::string &blob)
{
    co_return co_await sendCoro(Delete, container, blob, {}, {}, {});
}
#endif

}
}
