#include <drogon/drogon.h>
#include <drogon/plugins/SecureSSLRedirector.h>
#include <drogon/plugins/Redirector.h>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>

using namespace drogon;
using namespace drogon::plugin;

namespace
{
// Characters that make a configured exempt pattern a real regex
// rather than a plain path. Patterns without any of these are
// matched as boundary-aware prefixes without std::regex.
bool hasRegexMetaChars(std::string_view pattern) noexcept
{
    for (const char c : pattern)
    {
        switch (c)
        {
            case '.':
            case '^':
            case '$':
            case '*':
            case '+':
            case '?':
            case '(':
            case ')':
            case '[':
            case ']':
            case '{':
            case '}':
            case '|':
            case '\\':
                return true;
            default:
                break;
        }
    }
    return false;
}

// Boundary-aware prefix match: exact match, or the path continues
// past the prefix at a '/' boundary (pattern ending in '/' also
// matches everything below it). "/health" matches "/health" and
// "/health/x" but not "/healthcare".
bool prefixExemptMatch(std::string_view path,
                       std::string_view pattern) noexcept
{
    if (path.size() < pattern.size() ||
        path.compare(0, pattern.size(), pattern) != 0)
        return false;
    return path.size() == pattern.size() || pattern.empty() ||
           pattern.back() == '/' || path[pattern.size()] == '/';
}

bool isTrustedRedirectHost(const std::string &host)
{
    if (host.empty())
        return false;
    for (const unsigned char c : host)
    {
        if (c <= 0x20 || c == 0x7f || c == '/' || c == '\\' || c == '?' ||
            c == '#' || c == '@')
            return false;
    }
    std::string name = host;
    const auto validPort = [](const std::string &port) {
        if (port.empty())
            return false;
        unsigned value = 0;
        for (const char c : port)
        {
            if (c < '0' || c > '9')
                return false;
            value = value * 10 + static_cast<unsigned>(c - '0');
            if (value > 65535)
                return false;
        }
        return value > 0;
    };
    if (name.front() == '[')
    {
        const auto end = name.find(']');
        if (end == std::string::npos)
            return false;
        const auto rest = name.substr(end + 1);
        if (!rest.empty() && (rest.front() != ':' || !validPort(rest.substr(1))))
            return false;
        name = name.substr(1, end - 1);
    }
    else
    {
        const auto colon = name.find(':');
        if (colon != std::string::npos &&
            name.find(':', colon + 1) == std::string::npos)
        {
            if (!validPort(name.substr(colon + 1)))
                return false;
            name = name.substr(0, colon);
        }
    }
    if (name.empty())
        return false;
    for (char &c : name)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const auto &listener : drogon::app().getListeners())
    {
        auto listenerIp = listener.toIp();
        for (char &c : listenerIp)
            c = static_cast<char>(
                std::tolower(static_cast<unsigned char>(c)));
        if (name == listenerIp)
            return true;
    }
    return false;
}
}

void SecureSSLRedirector::initAndStart(const JsonValue &config)
{
    if (config.isMember("ssl_redirect_exempt"))
    {
        // Plain patterns (no regex meta-characters) become
        // boundary-aware prefixes; real regex patterns keep the
        // compiled-regex full-match fallback individually.
        auto addExempt = [this](const std::string &pattern) {
            if (pattern.empty())
                return;
            if (hasRegexMetaChars(pattern))
                exemptRegexes_.emplace_back(pattern);
            else
                exemptPrefixes_.push_back(pattern);
        };
        if (config["ssl_redirect_exempt"].isArray())
        {
            const auto &exempts = config["ssl_redirect_exempt"];
            for (const auto &exempt : exempts)
            {
                assert(exempt.isString());
                if (!exempt.isString())
                {
                    LOG_ERROR << "ssl_redirect_exempt entries must be "
                                 "strings!";
                    continue;
                }
                addExempt(exempt.asString());
            }
        }
        else if (config["ssl_redirect_exempt"].isString())
        {
            addExempt(config["ssl_redirect_exempt"].asString());
        }
        else
        {
            LOG_ERROR
                << "ssl_redirect_exempt must be a string or string array!";
        }
        regexFlag_ = !exemptPrefixes_.empty() || !exemptRegexes_.empty();
    }
    secureHost_ = config.get("secure_ssl_host", "").asString();
    std::weak_ptr<SecureSSLRedirector> weakPtr = shared_from_this();
    auto redirector = drogon::app().getPlugin<Redirector>();
    if (!redirector)
    {
        LOG_ERROR << "Redirector plugin is not found!";
        return;
    }
    redirector->registerRedirectHandler(
        [weakPtr](const drogon::HttpRequestPtr &req,
                  std::string &protocol,
                  std::string &host,
                  bool &) -> bool {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                return false;
            }
            return thisPtr->redirectingAdvice(req, protocol, host);
        });
}

void SecureSSLRedirector::shutdown()
{
}

bool SecureSSLRedirector::redirectingAdvice(const HttpRequestPtr &req,
                                            std::string &protocol,
                                            std::string &host) const
{
    if (req->isOnSecureConnection() || protocol == "https://")
    {
        return true;
    }
    else if (regexFlag_)
    {
        const std::string &path = req->path();
        bool exempt = false;
        for (const auto &prefix : exemptPrefixes_)
        {
            if (prefixExemptMatch(path, prefix))
            {
                exempt = true;
                break;
            }
        }
        if (!exempt)
        {
            for (const auto &regex : exemptRegexes_)
            {
                if (std::regex_match(path, regex))
                {
                    exempt = true;
                    break;
                }
            }
        }
        if (exempt)
        {
            return true;
        }
        else
        {
            return redirectToSSL(req, protocol, host);
        }
    }
    else
    {
        return redirectToSSL(req, protocol, host);
    }
}

bool SecureSSLRedirector::redirectToSSL(const HttpRequestPtr &req,
                                        std::string &protocol,
                                        std::string &host) const
{
    if (!secureHost_.empty())
    {
        host = secureHost_;
        protocol = "https://";
        return true;
    }
    else if (!host.empty())
    {
        protocol = "https://";
        return true;
    }
    else
    {
        const auto &reqHost = req->getHeader("host");
        if (isTrustedRedirectHost(reqHost))
        {
            host = reqHost;
            protocol = "https://";
            return true;
        }
        LOG_WARN << "Refusing SSL redirect: secure_ssl_host is not "
                    "configured and the Host header does not match a "
                    "configured listener";
        return false;
    }
}
