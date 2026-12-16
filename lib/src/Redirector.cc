#include <drogon/drogon.h>
#include <drogon/plugins/Redirector.h>
#include <cctype>
#include <string>

using namespace drogon;
using namespace drogon::plugin;

namespace
{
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

void Redirector::initAndStart(const JsonValue &/*config: the Plugin
    hook signature; Redirector is wired through its legacy setXxx API
    and needs no config document*/)
{
    auto weakPtr = std::weak_ptr<Redirector>(shared_from_this());
    drogon::app().registerSyncAdvice(
        [weakPtr](const HttpRequestPtr &req) -> HttpResponsePtr {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                return HttpResponsePtr{};
            }
            std::string protocol, host;
            bool pathChanged{false};
            for (auto &handler : thisPtr->pathRewriteHandlers_)
            {
                pathChanged |= handler(req);
            }
            for (auto &handler : thisPtr->handlers_)
            {
                if (!handler(req, protocol, host, pathChanged))
                {
                    return HttpResponse::newNotFoundResponse(req);
                }
            }
            if (!protocol.empty() || !host.empty() || pathChanged)
            {
                std::string url;
                if (protocol.empty())
                {
                    if (!host.empty())
                    {
                        url = req->isOnSecureConnection() ? "https://"
                                                          : "http://";
                        url.append(host);
                    }
                }
                else
                {
                    url = std::move(protocol);
                    if (!host.empty())
                    {
                        url.append(host);
                    }
                    else if (isTrustedRedirectHost(req->getHeader("host")))
                    {
                        url.append(req->getHeader("host"));
                    }
                    else
                    {
                        LOG_WARN << "Refusing redirect to untrusted "
                                    "Host header";
                        return HttpResponse::newNotFoundResponse(req);
                    }
                }
                url.append(req->path());
                auto &query = req->query();
                if (!query.empty())
                {
                    url.append("?").append(query);
                }
                return HttpResponse::newRedirectionResponse(url);
            }
            for (auto &handler : thisPtr->forwardHandlers_)
            {
                handler(req);
            }
            return HttpResponsePtr{};
        });
}

void Redirector::shutdown()
{
    LOG_TRACE << "Redirector plugin is shutdown!";
}
