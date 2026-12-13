#pragma once

#include <drogon/exports.h>
#include <drogon/utils/Utilities.h>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <ctime>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace drogon
{
namespace s3
{

struct SigV4Credentials
{
    std::string accessKeyId;
    std::string secretAccessKey;
    std::string sessionToken;
    std::string region;
    std::string service{"s3"};
};

// Request data handed to the signer. canonicalUri must already be
// URI encoded (see uriEncode) and canonicalQuery must be the joined,
// sorted "name=value&..." string; S3 does not normalize the URI
// further. headers must contain at least host and x-amz-date; header
// names are lowercased and values trimmed by the signer. payloadHash
// is the lowercase hex SHA-256 of the request body (use
// sha256Hex("") for an empty body, see also kUnsignedPayload).
struct SigV4Request
{
    std::string method;
    std::string canonicalUri;
    std::string canonicalQuery;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string payloadHash;
    std::string amzDate;
    std::string dateStamp;
    std::string authorization;
};

// Header only AWS Signature Version 4 signer. SHA-256 and HMAC-SHA256
// reuse the helpers in drogon::utils (trantor SHA-256 and the OpenSSL
// EVP_MAC HMAC implementation behind utils::hmacSha256), so no new
// cryptographic dependency is introduced. HMAC failures in the utils
// layer throw std::runtime_error; sign() catches that and reports
// failure through its return value.
class DROGON_EXPORT SigV4Signer
{
  public:
    static constexpr std::string_view kUnsignedPayload = "UNSIGNED-PAYLOAD";
    static constexpr std::string_view kAlgorithm = "AWS4-HMAC-SHA256";

    explicit SigV4Signer(SigV4Credentials credentials)
        : credentials_(std::move(credentials))
    {
    }

    const SigV4Credentials &credentials() const
    {
        return credentials_;
    }

    // Lowercase hex SHA-256 of the input. (utils::getSha256 returns
    // uppercase hex; SigV4 requires lowercase.)
    static std::string sha256Hex(std::string_view data)
    {
        std::string hex = data.empty()
                              ? utils::getSha256("", 0)
                              : utils::getSha256(data.data(), data.size());
        for (char &ch : hex)
        {
            if (ch >= 'A' && ch <= 'F')
                ch = static_cast<char>(ch - 'A' + 'a');
        }
        return hex;
    }

    // RFC 3986 percent encoding. Unreserved characters and, unless
    // encodeSlash is set, '/' pass through unchanged.
    static std::string uriEncode(std::string_view value, bool encodeSlash)
    {
        static constexpr char kHexDigits[] = "0123456789ABCDEF";
        std::string out;
        out.reserve(value.size());
        for (const char ch : value)
        {
            const unsigned char c = static_cast<unsigned char>(ch);
            const bool unreserved = (c >= 'A' && c <= 'Z') ||
                                    (c >= 'a' && c <= 'z') ||
                                    (c >= '0' && c <= '9') || c == '-' ||
                                    c == '_' || c == '.' || c == '~';
            if (unreserved || (c == '/' && !encodeSlash))
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('%');
                out.push_back(kHexDigits[(c >> 4) & 0xF]);
                out.push_back(kHexDigits[c & 0xF]);
            }
        }
        return out;
    }

    // Current UTC time as {amzDate, dateStamp} for SigV4 headers.
    static std::pair<std::string, std::string> nowAmzDate()
    {
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
#if defined(_WIN32)
        _gmtime64_s(&tm, &now);
#else
        gmtime_r(&now, &tm);
#endif
        // to_chars instead of snprintf: no truncation warnings, and the
        // zero padding to the fixed SigV4 widths is explicit.
        const auto appendField = [](std::string &out, int value, int width) {
            char buf[16];
            const auto result =
                std::to_chars(buf, buf + sizeof(buf), value);
            const auto digits =
                static_cast<std::size_t>(result.ptr - buf);
            for (std::size_t pad = static_cast<std::size_t>(width);
                 pad > digits;
                 --pad)
                out.push_back('0');
            out.append(buf, digits);
        };
        std::string amzDate;
        std::string dateStamp;
        amzDate.reserve(16);
        dateStamp.reserve(8);
        appendField(amzDate, tm.tm_year + 1900, 4);
        appendField(amzDate, tm.tm_mon + 1, 2);
        appendField(amzDate, tm.tm_mday, 2);
        amzDate.push_back('T');
        appendField(amzDate, tm.tm_hour, 2);
        appendField(amzDate, tm.tm_min, 2);
        appendField(amzDate, tm.tm_sec, 2);
        amzDate.push_back('Z');
        appendField(dateStamp, tm.tm_year + 1900, 4);
        appendField(dateStamp, tm.tm_mon + 1, 2);
        appendField(dateStamp, tm.tm_mday, 2);
        return {amzDate, dateStamp};
    }

    // Canonical headers string (each "name:value" line LF terminated)
    // paired with the semicolon joined signed header list.
    static std::pair<std::string, std::string> canonicalHeaders(
        const std::vector<std::pair<std::string, std::string>> &headers)
    {
        std::vector<std::pair<std::string, std::string>> normalized;
        normalized.reserve(headers.size());
        for (const auto &header : headers)
        {
            std::string name;
            name.reserve(header.first.size());
            for (const char ch : header.first)
            {
                name.push_back(static_cast<char>(
                    std::tolower(static_cast<unsigned char>(ch))));
            }
            normalized.emplace_back(std::move(name),
                                    normalizeHeaderValue(header.second));
        }
        std::stable_sort(normalized.begin(),
                         normalized.end(),
                         [](const auto &a, const auto &b) {
                             return a.first < b.first;
                         });
        std::string canonical;
        std::string signedHeaders;
        size_t i = 0;
        while (i < normalized.size())
        {
            size_t j = i + 1;
            std::string value = normalized[i].second;
            while (j < normalized.size() &&
                   normalized[j].first == normalized[i].first)
            {
                value.push_back(',');
                value.append(normalized[j].second);
                ++j;
            }
            canonical.append(normalized[i].first);
            canonical.push_back(':');
            canonical.append(value);
            canonical.push_back('\n');
            if (!signedHeaders.empty())
                signedHeaders.push_back(';');
            signedHeaders.append(normalized[i].first);
            i = j;
        }
        return {std::move(canonical), std::move(signedHeaders)};
    }

    static std::string buildCanonicalRequest(const SigV4Request &request)
    {
        const auto headers = canonicalHeaders(request.headers);
        std::string canonical;
        canonical.reserve(256);
        canonical.append(request.method);
        canonical.push_back('\n');
        canonical.append(request.canonicalUri);
        canonical.push_back('\n');
        canonical.append(request.canonicalQuery);
        canonical.push_back('\n');
        canonical.append(headers.first);
        canonical.push_back('\n');
        canonical.append(headers.second);
        canonical.push_back('\n');
        canonical.append(request.payloadHash);
        return canonical;
    }

    // Fills request.authorization. Returns false, leaving it empty,
    // when credentials are incomplete or the HMAC computation fails.
    bool sign(SigV4Request &request) const
    {
        request.authorization.clear();
        if (credentials_.accessKeyId.empty() ||
            credentials_.secretAccessKey.empty() ||
            credentials_.region.empty() || request.method.empty() ||
            request.canonicalUri.empty() || request.amzDate.empty() ||
            request.dateStamp.empty() || request.payloadHash.empty())
        {
            return false;
        }
        try
        {
            const auto headers = canonicalHeaders(request.headers);
            const std::string canonicalRequest =
                buildCanonicalRequest(request);
            const std::string scope = request.dateStamp + "/" +
                                      credentials_.region + "/" +
                                      credentials_.service +
                                      "/aws4_request";
            std::string stringToSign;
            stringToSign.append(kAlgorithm);
            stringToSign.push_back('\n');
            stringToSign.append(request.amzDate);
            stringToSign.push_back('\n');
            stringToSign.append(scope);
            stringToSign.push_back('\n');
            stringToSign.append(sha256Hex(canonicalRequest));

            const std::string signingKey = deriveSigningKey(
                credentials_.secretAccessKey,
                request.dateStamp,
                credentials_.region,
                credentials_.service);
            const std::string signature =
                utils::hmacSha256Hex(signingKey, stringToSign);

            std::string authorization(kAlgorithm);
            authorization.append(" Credential=");
            authorization.append(credentials_.accessKeyId);
            authorization.push_back('/');
            authorization.append(scope);
            authorization.append(", SignedHeaders=");
            authorization.append(headers.second);
            authorization.append(", Signature=");
            authorization.append(signature);
            request.authorization = std::move(authorization);
            return true;
        }
        catch (const std::exception &)
        {
            request.authorization.clear();
            return false;
        }
    }

  private:
    static std::string normalizeHeaderValue(std::string_view value)
    {
        while (!value.empty() &&
               (value.front() == ' ' || value.front() == '\t'))
            value.remove_prefix(1);
        while (!value.empty() &&
               (value.back() == ' ' || value.back() == '\t'))
            value.remove_suffix(1);
        std::string out;
        out.reserve(value.size());
        bool inSpaceRun = false;
        for (const char ch : value)
        {
            if (ch == ' ' || ch == '\t')
            {
                if (!inSpaceRun)
                    out.push_back(' ');
                inSpaceRun = true;
            }
            else
            {
                out.push_back(ch);
                inSpaceRun = false;
            }
        }
        return out;
    }

    static std::string deriveSigningKey(std::string_view secretAccessKey,
                                        const std::string &dateStamp,
                                        const std::string &region,
                                        const std::string &service)
    {
        const std::string keyDate = utils::hmacSha256(
            "AWS4" + std::string(secretAccessKey), dateStamp);
        const std::string keyRegion =
            utils::hmacSha256(keyDate, region);
        const std::string keyService =
            utils::hmacSha256(keyRegion, service);
        return utils::hmacSha256(keyService, "aws4_request");
    }

    SigV4Credentials credentials_;
};

}  // namespace s3
}  // namespace drogon
