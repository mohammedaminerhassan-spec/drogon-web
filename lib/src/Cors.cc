#include <drogon/plugins/Cors.h>

#include <drogon/HttpAppFramework.h>
#include <drogon/utils/Utilities.h>
#include <trantor/utils/Logger.h>
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>
#include <utility>

namespace
{
// RFC 9110 token characters, used for method names, header names,
// and option values that must never carry separators past parsing.
bool isTokenChar(unsigned char c)
{
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9'))
    {
        return true;
    }
    switch (c)
    {
        case '!':
        case '#':
        case '$':
        case '%':
        case '&':
            return true;
        case '\'':
        case '*':
        case '+':
        case '-':
        case '.':
        case '^':
        case '_':
        case '`':
        case '|':
        case '~':
            return true;
        default:
            return false;
    }
}

bool isToken(std::string_view value)
{
    if (value.empty())
        return false;
    for (const char ch : value)
    {
        if (!isTokenChar(static_cast<unsigned char>(ch)))
            return false;
    }
    return true;
}

std::string toLowerString(std::string_view value)
{
    std::string out(value);
    std::transform(out.begin(),
                   out.end(),
                   out.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return out;
}

std::string toUpperString(std::string_view value)
{
    std::string out(value);
    std::transform(out.begin(),
                   out.end(),
                   out.begin(),
                   [](unsigned char c) { return std::toupper(c); });
    return out;
}

bool containsForbiddenOriginChar(std::string_view value)
{
    for (const char ch : value)
    {
        const auto c = static_cast<unsigned char>(ch);
        if (c <= 0x20 || c == 0x7f || c == ',')
            return true;
    }
    return false;
}

// DNS label rules for the non-bracketed host form. The input host
// must already be lowercased. Dotted-quad addresses are accepted
// as four numeric labels of at most three digits each.
bool isValidHostName(const std::string &host)
{
    if (host.empty() || host.size() > 253)
        return false;
    bool allNumericDots = true;
    std::size_t labelCount = 0;
    std::size_t start = 0;
    while (start <= host.size())
    {
        const std::size_t dot = host.find('.', start);
        const std::size_t end =
            dot == std::string::npos ? host.size() : dot;
        const auto label = std::string_view(host).substr(start, end - start);
        if (label.empty() || label.size() > 63)
            return false;
        if (label.front() == '-' || label.back() == '-')
            return false;
        bool labelNumeric = true;
        for (const char ch : label)
        {
            const auto c = static_cast<unsigned char>(ch);
            if (c < '0' || c > '9')
                labelNumeric = false;
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
                return false;
        }
        if (labelNumeric)
        {
            if (label.size() > 3)
                return false;
            int value = 0;
            for (const char ch : label)
                value = value * 10 + (ch - '0');
            if (value > 255)
                return false;
        }
        else
        {
            allNumericDots = false;
        }
        ++labelCount;
        if (dot == std::string::npos)
            break;
        start = dot + 1;
        if (start >= host.size())
            return false;  // trailing dot: empty final label
    }
    if (allNumericDots && labelCount != 4)
        return false;
    return true;
}

// Splits an already-lowercased host into labels for suffix checks.
std::vector<std::string_view> hostLabels(std::string_view host)
{
    return drogon::utils::splitStringView(host, ".");
}

bool parsePortValue(std::string_view text, int &port)
{
    if (text.empty() || text.size() > 5)
        return false;
    int value = 0;
    for (const char ch : text)
    {
        if (ch < '0' || ch > '9')
            return false;
        value = value * 10 + (ch - '0');
    }
    if (value < 1 || value > 65535)
        return false;
    port = value;
    return true;
}

struct ParsedOrigin
{
    std::string scheme;  // lowercased
    std::string host;    // lowercased; bracketed form without brackets
    int port{-1};        // -1 when absent
    bool bracketed{false};
};

// Parses "host[:port]" or "[v6][:port]" (the part after "://").
// The host is lowercased into @p out. Userinfo, path, query,
// fragment, and percent signs are rejected by the caller-visible
// character rules here: none of them can appear in a valid host
// or port, so any occurrence fails validation.
bool parseAuthority(std::string_view authority, ParsedOrigin &out)
{
    if (authority.empty())
        return false;
    if (authority.find_first_of("/?#@\\_%") != std::string_view::npos)
        return false;
    std::string_view hostPart = authority;
    std::string_view portPart;
    bool hasPort = false;
    out.bracketed = false;
    if (authority.front() == '[')
    {
        const std::size_t close = authority.find(']');
        if (close == std::string_view::npos || close == 1)
            return false;
        const auto inside = authority.substr(1, close - 1);
        // IPv6 literal: hex digits, colons, and dots only, and it
        // must contain a colon so plain bracketed names fail.
        if (inside.find(':') == std::string_view::npos)
            return false;
        for (const char ch : inside)
        {
            const auto c = static_cast<unsigned char>(ch);
            const bool hex = (c >= '0' && c <= '9') ||
                             (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex && c != ':' && c != '.')
                return false;
        }
        out.host = toLowerString(inside);
        out.bracketed = true;
        const auto rest = authority.substr(close + 1);
        if (!rest.empty())
        {
            if (rest.front() != ':')
                return false;
            portPart = rest.substr(1);
            hasPort = true;
        }
    }
    else
    {
        const std::size_t colon = authority.find(':');
        if (colon != std::string_view::npos)
        {
            if (authority.find(':', colon + 1) != std::string_view::npos)
                return false;  // unbracketed IPv6 is not an origin
            hostPart = authority.substr(0, colon);
            portPart = authority.substr(colon + 1);
            hasPort = true;
        }
        out.host = toLowerString(hostPart);
        if (!isValidHostName(out.host))
            return false;
    }
    if (hasPort && !parsePortValue(portPart, out.port))
        return false;
    return true;
}

// Scheme token: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ).
bool isValidScheme(std::string_view scheme)
{
    if (scheme.empty())
        return false;
    const auto first = static_cast<unsigned char>(scheme.front());
    if (!std::isalpha(first))
        return false;
    for (const char ch : scheme)
    {
        const auto c = static_cast<unsigned char>(ch);
        if (!(std::isalnum(c) || c == '+' || c == '-' || c == '.'))
            return false;
    }
    return true;
}

// Parses a full serialized origin "scheme://authority".
bool parseSerializedOrigin(std::string_view origin, ParsedOrigin &out)
{
    if (origin.empty() || containsForbiddenOriginChar(origin))
        return false;
    const std::size_t schemeEnd = origin.find("://");
    if (schemeEnd == std::string_view::npos || schemeEnd == 0)
        return false;
    const auto scheme = origin.substr(0, schemeEnd);
    if (!isValidScheme(scheme))
        return false;
    out.scheme = toLowerString(scheme);
    return parseAuthority(origin.substr(schemeEnd + 3), out);
}

bool readBool(const Json::Value &config,
              const char *key,
              bool fallback,
              const char *pluginName)
{
    if (!config.isMember(key))
        return fallback;
    const auto &value = config[key];
    if (!value.isBool())
    {
        LOG_ERROR << pluginName << ": config '" << key
                  << "' must be a boolean, using "
                  << (fallback ? "true" : "false");
        return fallback;
    }
    return value.asBool();
}

// Accepts a single string (split on commas, entries trimmed) or
// an array of strings (entries trimmed). Anything else, and
// non-string array entries, are logged and skipped.
std::vector<std::string> readStringList(const Json::Value &config,
                                        const char *key,
                                        const char *pluginName)
{
    std::vector<std::string> out;
    if (!config.isMember(key))
        return out;
    const auto &value = config[key];
    if (value.isString())
    {
        const auto text = value.asString();
        for (const auto token : drogon::utils::splitStringView(text, ","))
        {
            if (!token.empty())
                out.push_back(std::string(token));
        }
        return out;
    }
    if (!value.isArray())
    {
        LOG_ERROR << pluginName << ": config '" << key
                  << "' must be a string or an array of strings";
        return out;
    }
    for (const auto &element : value)
    {
        if (!element.isString())
        {
            LOG_ERROR << pluginName << ": config '" << key
                      << "' entries must be strings, skipping entry";
            continue;
        }
        const auto trimmed =
            drogon::utils::trim(std::string_view(element.asString()));
        if (!trimmed.empty())
            out.push_back(std::string(trimmed));
    }
    return out;
}

int readMaxAge(const Json::Value &config, const char *pluginName)
{
    constexpr int kDefaultMaxAge = 3600;
    constexpr int64_t kMaxMaxAge = 86400;
    if (!config.isMember("max_age"))
        return kDefaultMaxAge;
    const auto &value = config["max_age"];
    if (!value.isNumeric())
    {
        LOG_ERROR << pluginName
                  << ": config 'max_age' must be a number, using "
                  << kDefaultMaxAge;
        return kDefaultMaxAge;
    }
    const int64_t seconds = value.asInt64();
    if (seconds < 0)
        return -1;  // negative means: omit the header
    if (seconds > kMaxMaxAge)
    {
        LOG_WARN << pluginName << ": config 'max_age' (" << seconds
                 << ") exceeds the maximum, clamping to " << kMaxMaxAge;
        return static_cast<int>(kMaxMaxAge);
    }
    return static_cast<int>(seconds);
}

// Case-insensitive de-duplication preserving first spelling/order.
std::vector<std::string> dedupCaseInsensitive(std::vector<std::string> items)
{
    std::vector<std::string> out;
    for (auto &item : items)
    {
        bool seen = false;
        for (const auto &kept : out)
        {
            if (drogon::utils::ci_equals(kept, item))
            {
                seen = true;
                break;
            }
        }
        if (!seen)
            out.push_back(std::move(item));
    }
    return out;
}

std::string joinComma(const std::vector<std::string> &items)
{
    std::string out;
    for (const auto &item : items)
    {
        if (!out.empty())
            out.append(", ");
        out.append(item);
    }
    return out;
}

// Merges tokens into Vary without dropping handler-set tokens.
// addHeader replaces the stored value, so the merged result is
// always written back as one value.
void addVaryTokens(const drogon::HttpResponsePtr &resp,
                   std::initializer_list<const char *> tokens)
{
    if (!resp)
        return;
    const std::string existingValue = resp->getHeader("Vary");
    const auto existingTrimmed =
        drogon::utils::trim(std::string_view(existingValue));
    if (drogon::utils::ci_equals(existingTrimmed, "*"))
        return;
    std::vector<std::string> merged;
    for (const auto token :
         drogon::utils::splitStringView(existingValue, ","))
    {
        if (!token.empty())
            merged.push_back(std::string(token));
    }
    const std::size_t before = merged.size();
    for (const char *token : tokens)
    {
        bool present = false;
        for (const auto &kept : merged)
        {
            if (drogon::utils::ci_equals(kept, token))
            {
                present = true;
                break;
            }
        }
        if (!present)
            merged.emplace_back(token);
    }
    if (merged.size() != before)
        resp->addHeader("Vary", joinComma(merged));
}

}  // namespace

namespace drogon
{
namespace plugin
{

std::size_t Cors::allowOriginCount() const
{
    return allowOrigins_.size();
}

Cors::OriginMatch Cors::matchOrigin(const std::string &origin) const
{
    if (drogon::utils::ci_equals(origin, "null"))
    {
        for (const auto &pattern : allowOrigins_)
        {
            if (pattern.kind == OriginPatternKind::NullOrigin ||
                pattern.kind == OriginPatternKind::AnyOrigin)
            {
                return OriginMatch::SpecificOrigin;
            }
        }
        return OriginMatch::NoMatch;
    }
    ParsedOrigin parsed;
    if (!parseSerializedOrigin(origin, parsed))
        return OriginMatch::NoMatch;
    bool anyMatched = false;
    for (const auto &pattern : allowOrigins_)
    {
        switch (pattern.kind)
        {
            case OriginPatternKind::AnyOrigin:
                anyMatched = true;
                break;
            case OriginPatternKind::Exact:
                // Exact comparison is on the normalized scheme,
                // host, and port triple. Bracketed IPv6 hosts are
                // stored without brackets on both sides.
                if (parsed.host == pattern.host &&
                    parsed.scheme == pattern.scheme &&
                    parsed.port == pattern.port)
                {
                    return OriginMatch::SpecificOrigin;
                }
                break;
            case OriginPatternKind::WildcardSubdomain:
            {
                if (parsed.bracketed)
                    break;
                if (parsed.scheme != pattern.scheme ||
                    parsed.port != pattern.port)
                {
                    break;
                }
                const std::string &suffix = pattern.host;
                // Dot-boundary suffix match: the origin host must
                // be "<something>.<suffix>" with a non-empty
                // prefix, which excludes the bare suffix itself
                // and look-alikes such as "evilexample.com".
                if (parsed.host.size() <= suffix.size() + 1)
                    break;
                const std::size_t suffixStart =
                    parsed.host.size() - suffix.size();
                if (parsed.host[suffixStart - 1] != '.')
                    break;
                if (parsed.host.compare(suffixStart,
                                        suffix.size(),
                                        suffix) != 0)
                {
                    break;
                }
                return OriginMatch::SpecificOrigin;
            }
            case OriginPatternKind::NullOrigin:
                break;
        }
    }
    return anyMatched ? OriginMatch::AnyOrigin : OriginMatch::NoMatch;
}

bool Cors::methodAllowed(const std::string &requestedMethod) const
{
    if (!isToken(requestedMethod))
        return false;
    if (allowMethodsWildcard_)
        return true;
    for (const auto &method : allowMethods_)
    {
        if (drogon::utils::ci_equals(method, requestedMethod))
            return true;
    }
    return false;
}

bool Cors::headersAllowed(const std::vector<std::string> &requested,
                          std::string &rejectedHeader) const
{
    for (const auto &header : requested)
    {
        if (!isToken(header))
        {
            rejectedHeader = header;
            return false;
        }
        if (!allowHeadersConfigured_ || allowHeadersWildcard_)
            continue;
        bool listed = false;
        for (const auto &allowed : allowHeaders_)
        {
            if (drogon::utils::ci_equals(allowed, header))
            {
                listed = true;
                break;
            }
        }
        if (!listed)
        {
            rejectedHeader = header;
            return false;
        }
    }
    return true;
}

std::string Cors::allowMethodsHeaderValue(
    const std::string &requestedMethod) const
{
    if (allowMethodsWildcard_ && !allowCredentials_)
        return "*";
    if (allowMethodsWildcard_)
        return requestedMethod;
    return joinComma(allowMethods_);
}

std::string Cors::allowHeadersHeaderValue(
    const std::vector<std::string> &requested) const
{
    if (allowHeadersConfigured_)
    {
        if (allowHeadersWildcard_)
        {
            if (allowCredentials_)
                return joinComma(requested);
            return "*";
        }
        return joinComma(allowHeaders_);
    }
    return joinComma(requested);
}

HttpResponsePtr Cors::makePreflightRejection(
    HttpStatusCode code,
    const std::string &diagnostic) const
{
    auto resp = HttpResponse::newHttpResponse(code, CT_NONE);
    resp->addHeader("Cache-Control", "no-store");
    // X-Cors-Error mirrors HttpResponse::newOptionsResponse and
    // exists for curl-level debugging only; browsers ignore it.
    resp->addHeader("X-Cors-Error", diagnostic);
    addVaryTokens(resp,
                  {"Origin",
                   "Access-Control-Request-Method",
                   "Access-Control-Request-Headers"});
    return resp;
}

void Cors::onPreRouting(const HttpRequestPtr &req,
                        AdviceCallback &&callback,
                        AdviceChainCallback &&chain)
{
    if (!req || !req->isCorsPreflightRequest())
    {
        chain();
        return;
    }
    const std::string origin(
        drogon::utils::trim(std::string_view(req->getHeader("Origin"))));
    if (origin.empty())
    {
        callback(makePreflightRejection(k400BadRequest,
                                        "invalid empty Origin"));
        return;
    }
    const bool nullOrigin = drogon::utils::ci_equals(origin, "null");
    const auto matched = matchOrigin(origin);
    if (matched == OriginMatch::NoMatch ||
        (nullOrigin && allowCredentials_))
    {
        callback(makePreflightRejection(k403Forbidden,
                                        "origin not allowed"));
        return;
    }
    const std::string requestedMethod(
        drogon::utils::trim(std::string_view(
            req->getHeader("Access-Control-Request-Method"))));
    if (!isToken(requestedMethod))
    {
        callback(makePreflightRejection(
            k400BadRequest,
            "invalid empty Access-Control-Request-Method"));
        return;
    }
    if (!methodAllowed(requestedMethod))
    {
        auto resp = makePreflightRejection(
            k405MethodNotAllowed,
            "method not allowed: " + requestedMethod);
        if (!allowMethodsWildcard_)
            resp->addHeader("Allow", joinComma(allowMethods_));
        callback(resp);
        return;
    }
    std::vector<std::string> requestedHeaders;
    for (const auto token : drogon::utils::splitStringView(
             req->getHeader("Access-Control-Request-Headers"), ","))
    {
        if (!token.empty())
            requestedHeaders.push_back(std::string(token));
    }
    std::string rejectedHeader;
    if (!headersAllowed(requestedHeaders, rejectedHeader))
    {
        callback(makePreflightRejection(
            k403Forbidden, "disallowed header: " + rejectedHeader));
        return;
    }

    auto resp =
        HttpResponse::newHttpResponse(k204NoContent, CT_NONE);
    resp->addHeader("Cache-Control", "no-store");
    const bool emitStar =
        matched == OriginMatch::AnyOrigin && !allowCredentials_;
    resp->addHeader("Access-Control-Allow-Origin",
                    emitStar ? std::string("*") : origin);
    resp->addHeader("Access-Control-Allow-Methods",
                    allowMethodsHeaderValue(requestedMethod));
    const auto allowHeaders = allowHeadersHeaderValue(requestedHeaders);
    if (!allowHeaders.empty())
        resp->addHeader("Access-Control-Allow-Headers", allowHeaders);
    if (allowCredentials_)
        resp->addHeader("Access-Control-Allow-Credentials", "true");
    if (allowPrivateNetwork_ &&
        drogon::utils::ci_equals(
            drogon::utils::trim(std::string_view(req->getHeader(
                "Access-Control-Request-Private-Network"))),
            "true"))
    {
        resp->addHeader("Access-Control-Allow-Private-Network", "true");
    }
    if (maxAgeSeconds_ >= 0)
    {
        resp->addHeader("Access-Control-Max-Age",
                        std::to_string(maxAgeSeconds_));
    }
    addVaryTokens(resp,
                  {"Origin",
                   "Access-Control-Request-Method",
                   "Access-Control-Request-Headers"});
    if (allowPrivateNetwork_)
    {
        addVaryTokens(resp, {"Access-Control-Request-Private-Network"});
    }
    callback(resp);
}

void Cors::onPreSending(const HttpRequestPtr &req,
                        const HttpResponsePtr &resp)
{
    if (!resp || !req || !req->isCorsRequest())
        return;
    if (req->isCorsPreflightRequest())
        return;  // answered by the pre-routing advice
    if (resp->headers().find("access-control-allow-origin") !=
        resp->headers().end())
    {
        return;  // handler or built-in OPTIONS path already decided
    }
    const std::string origin(
        drogon::utils::trim(std::string_view(req->getHeader("Origin"))));
    if (origin.empty())
    {
        addVaryTokens(resp, {"Origin"});
        return;
    }
    const bool nullOrigin = drogon::utils::ci_equals(origin, "null");
    const auto matched = matchOrigin(origin);
    if (matched == OriginMatch::NoMatch ||
        (nullOrigin && allowCredentials_))
    {
        // Disallowed origins (including the null origin under a
        // credentialed policy, which must never be reflected)
        // receive no CORS headers; the browser enforces the block.
        addVaryTokens(resp, {"Origin"});
        return;
    }
    const bool emitStar =
        matched == OriginMatch::AnyOrigin && !allowCredentials_;
    resp->addHeader("Access-Control-Allow-Origin",
                    emitStar ? std::string("*") : origin);
    if (allowCredentials_)
        resp->addHeader("Access-Control-Allow-Credentials", "true");
    if (!exposeHeaders_.empty())
    {
        resp->addHeader("Access-Control-Expose-Headers",
                        joinComma(exposeHeaders_));
    }
    addVaryTokens(resp, {"Origin"});
}

void Cors::initAndStart(const Json::Value &config)
{
    const Json::Value emptyObject(Json::objectValue);
    const Json::Value &cfg = config.isObject() ? config : emptyObject;
    if (!config.isNull() && !config.isObject())
    {
        LOG_ERROR << "Cors: plugin config must be an object, using "
                     "defaults (no origin allowed)";
    }
    enabled_ = readBool(cfg, "enabled", true, "Cors");
    allowCredentials_ = readBool(cfg, "allow_credentials", false, "Cors");
    allowPrivateNetwork_ =
        readBool(cfg, "allow_private_network", false, "Cors");
    maxAgeSeconds_ = readMaxAge(cfg, "Cors");

    // allow_origins patterns.
    allowOrigins_.clear();
    const auto originEntries = readStringList(cfg, "allow_origins", "Cors");
    for (const auto &entry : originEntries)
    {
        if (entry == "*")
        {
            allowOrigins_.push_back(
                OriginPattern{OriginPatternKind::AnyOrigin, {}, {}, -1});
            continue;
        }
        if (drogon::utils::ci_equals(entry, "null"))
        {
            allowOrigins_.push_back(
                OriginPattern{OriginPatternKind::NullOrigin, {}, {}, -1});
            continue;
        }
        const std::size_t schemeEnd = entry.find("://");
        if (schemeEnd == std::string::npos)
        {
            LOG_ERROR << "Cors: allow_origins entry '" << entry
                      << "' has no scheme; expected '*', 'null', or "
                         "'scheme://host[:port]' (optionally with a "
                         "'*.' host prefix), skipping it";
            continue;
        }
        const auto scheme =
            toLowerString(std::string_view(entry).substr(0, schemeEnd));
        if (!isValidScheme(scheme))
        {
            LOG_ERROR << "Cors: allow_origins entry '" << entry
                      << "' has an invalid scheme, skipping it";
            continue;
        }
        const auto authority =
            std::string_view(entry).substr(schemeEnd + 3);
        if (authority.size() >= 2 && authority[0] == '*' &&
            authority[1] == '.')
        {
            const auto suffixAndPort = authority.substr(2);
            ParsedOrigin suffixParsed;
            suffixParsed.scheme = scheme;
            if (suffixAndPort.empty() ||
                suffixAndPort.front() == '[' ||
                !parseAuthority(suffixAndPort, suffixParsed))
            {
                LOG_ERROR << "Cors: allow_origins entry '" << entry
                          << "' has an invalid wildcard suffix, "
                             "skipping it";
                continue;
            }
            const auto labels = hostLabels(suffixParsed.host);
            const bool singleLocalhost =
                labels.size() == 1 && labels[0] == "localhost";
            bool lastLabelHasLetter = false;
            if (!labels.empty())
            {
                for (const char ch : labels.back())
                {
                    if ((ch >= 'a' && ch <= 'z'))
                        lastLabelHasLetter = true;
                }
            }
            if ((!singleLocalhost && labels.size() < 2) ||
                !lastLabelHasLetter)
            {
                LOG_ERROR << "Cors: wildcard allow_origins entry '"
                          << entry
                          << "' must name a registrable suffix "
                             "such as '*.example.com', skipping it";
                continue;
            }
            allowOrigins_.push_back(OriginPattern{
                OriginPatternKind::WildcardSubdomain,
                scheme,
                suffixParsed.host,
                suffixParsed.port});
            continue;
        }
        ParsedOrigin parsed;
        if (!parseSerializedOrigin(entry, parsed))
        {
            LOG_ERROR << "Cors: allow_origins entry '" << entry
                      << "' is not a valid exact origin, skipping it";
            continue;
        }
        allowOrigins_.push_back(OriginPattern{OriginPatternKind::Exact,
                                              parsed.scheme,
                                              parsed.host,
                                              parsed.port});
    }
    if (allowOrigins_.empty())
    {
        LOG_WARN << "Cors: no valid allow_origins configured; no "
                    "origin will be allowed";
    }

    // allow_methods.
    static const std::vector<std::string> kDefaultMethods = {
        "GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};
    auto methods = readStringList(cfg, "allow_methods", "Cors");
    std::vector<std::string> validMethods;
    for (auto &method : methods)
    {
        if (method == "*")
        {
            validMethods.push_back("*");
            continue;
        }
        if (!isToken(method))
        {
            LOG_ERROR << "Cors: allow_methods entry '" << method
                      << "' is not an HTTP token, skipping it";
            continue;
        }
        validMethods.push_back(toUpperString(method));
    }
    validMethods = dedupCaseInsensitive(validMethods);
    if (validMethods.empty())
    {
        if (cfg.isMember("allow_methods"))
        {
            LOG_ERROR << "Cors: allow_methods yielded no valid "
                         "method, using the default method list";
        }
        validMethods = kDefaultMethods;
    }
    allowMethods_ = validMethods;
    allowMethodsWildcard_ =
        std::find(allowMethods_.begin(), allowMethods_.end(), "*") !=
        allowMethods_.end();

    // allow_headers (unset means: reflect requested headers).
    auto headers = readStringList(cfg, "allow_headers", "Cors");
    std::vector<std::string> validHeaders;
    for (auto &header : headers)
    {
        if (header == "*")
        {
            validHeaders.push_back("*");
            continue;
        }
        if (!isToken(header))
        {
            LOG_ERROR << "Cors: allow_headers entry '" << header
                      << "' is not an HTTP token, skipping it";
            continue;
        }
        validHeaders.push_back(header);
    }
    validHeaders = dedupCaseInsensitive(validHeaders);
    allowHeaders_ = validHeaders;
    allowHeadersConfigured_ = !allowHeaders_.empty();
    allowHeadersWildcard_ =
        std::find(allowHeaders_.begin(), allowHeaders_.end(), "*") !=
        allowHeaders_.end();

    // expose_headers.
    auto expose = readStringList(cfg, "expose_headers", "Cors");
    std::vector<std::string> validExpose;
    for (auto &header : expose)
    {
        if (header == "*")
        {
            validExpose.push_back("*");
            continue;
        }
        if (!isToken(header))
        {
            LOG_ERROR << "Cors: expose_headers entry '" << header
                      << "' is not an HTTP token, skipping it";
            continue;
        }
        validExpose.push_back(header);
    }
    exposeHeaders_ = dedupCaseInsensitive(validExpose);

    if (!enabled_)
    {
        LOG_WARN << "Cors: disabled by config 'enabled': false; no "
                    "advice will be registered";
        return;
    }
    if (allowCredentials_ && allowOrigins_.empty())
    {
        LOG_WARN << "Cors: allow_credentials is true but no origin "
                    "is allowed; credentialed CORS will never match";
    }

    std::weak_ptr<Cors> weakPtr = shared_from_this();
    drogon::app().registerPreRoutingAdvice(
        [weakPtr](const HttpRequestPtr &req, AdviceCallback &&callback,
                  AdviceChainCallback &&chain) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                chain();
                return;
            }
            thisPtr->onPreRouting(req,
                                  std::move(callback),
                                  std::move(chain));
        });
    drogon::app().registerPreSendingAdvice(
        [weakPtr](const HttpRequestPtr &req,
                  const HttpResponsePtr &resp) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
                return;
            thisPtr->onPreSending(req, resp);
        });
    LOG_TRACE << "Cors: origins=" << allowOrigins_.size()
              << " methods=" << allowMethods_.size()
              << " credentials=" << allowCredentials_
              << " max_age=" << maxAgeSeconds_;
}

void Cors::shutdown()
{
    LOG_TRACE << "Cors plugin is shutdown!";
}

}  // namespace plugin
}  // namespace drogon
