#include <drogon/drogon.h>
#include <ultrantor/utils/Logger.h>
#include <drogon/plugins/RealIpResolver.h>
#include <cstdlib>
#include <cstring>
#include <optional>

using namespace drogon;
using namespace drogon::plugin;

struct XForwardedForParser : public ultrantor::NonCopyable
{
    explicit XForwardedForParser(std::string value)
        : value_(std::move(value)), start_(value_.c_str()), len_(value_.size())
    {
    }

    std::string getNext()
    {
        if (len_ == 0)
        {
            return {};
        }
        const char *cur;
        for (cur = start_ + len_ - 1; cur > start_; --cur, --len_)
        {
            if (*cur != ' ' && *cur != ',')
            {
                break;
            }
        }
        for (; cur > start_; --cur)
        {
            if (*cur == ' ' || *cur == ',')
            {
                ++cur;
                break;
            }
        }
        std::string ip{cur, len_ - (cur - start_)};
        len_ = cur == start_ ? 0 : cur - start_ - 1;
        return ip;
    }

  private:
    std::string value_;
    const char *start_;
    size_t len_;
};
// Strict port parsing: non-empty, digits only, 1..65535. The previous
// strtoul + uint16_t cast silently wrapped out-of-range ports and accepted
// garbage; a bad port now invalidates the whole address so callers fall
// back to the peer address.
static bool parsePortField(std::string_view text, uint16_t &port)
{
    if (text.empty() || text.size() > 5)
        return false;
    unsigned value = 0;
    for (const char ch : text)
    {
        if (ch < '0' || ch > '9')
            return false;
        value = value * 10 + static_cast<unsigned>(ch - '0');
        if (value > 65535)
            return false;
    }
    if (value < 1)
        return false;
    port = static_cast<uint16_t>(value);
    return true;
}

static std::optional<ultrantor::InetAddress>
parseAddress(const std::string &addr)
{
    std::string ip = addr;
    uint16_t port = 0;

    if (ip.size() >= 2 && ip.front() == '[')
    {
        auto close = ip.find(']');
        if (close == std::string::npos)
        {
            return ultrantor::InetAddress(ip, 0, true);
        }
        std::string host = ip.substr(1, close - 1);
        if (close + 1 < ip.size())
        {
            if (ip[close + 1] != ':')
                return std::nullopt;
            if (!parsePortField(std::string_view(ip).substr(close + 2),
                                port))
                return std::nullopt;
        }
        return ultrantor::InetAddress(host, port, true);
    }

    auto firstColon = ip.find(':');
    if (firstColon != std::string::npos && firstColon == ip.rfind(':'))
    {
        if (!parsePortField(std::string_view(ip).substr(firstColon + 1),
                            port))
            return std::nullopt;
        ip.resize(firstColon);
    }
    else if (firstColon != std::string::npos)
    {
        return ultrantor::InetAddress(ip, 0, true);
    }
    ultrantor::InetAddress v4(ip, port);
    if (!v4.isUnspecified())
    {
        return v4;
    }
    return ultrantor::InetAddress(ip, port, true);
}

void RealIpResolver::initAndStart(const JsonValue &config)
{
    fromHeader_ = config.get("from_header", "x-forwarded-for").asString();
    attributeKey_ = config.get("attribute_key", "real-ip").asString();

    std::transform(fromHeader_.begin(),
                   fromHeader_.end(),
                   fromHeader_.begin(),
                   [](unsigned char c) { return tolower(c); });
    if (fromHeader_ == "x-forwarded-for")
    {
        useXForwardedFor_ = true;
    }

    const JsonValue &trustIps = config["trust_ips"];
    if (!trustIps.isNull() && !trustIps.isArray())
    {
        throw std::runtime_error("Invalid trusted_ips. Should be array.");
    }
    for (const auto &ipOrCidr : trustIps)
    {
        trustCIDRs_.emplace_back(ipOrCidr.asString());
    }

    auto selfPtr = std::dynamic_pointer_cast<RealIpResolver>(
        drogon::app().getSharedPlugin(classTypeName()));
    if (!selfPtr)
    {
        LOG_ERROR << "RealIpResolver: own shared instance not found; "
                  << "real-IP resolution advice will not be registered";
        return;
    }
    std::weak_ptr<RealIpResolver> weakSelf = selfPtr;
    drogon::app().registerPreRoutingAdvice(
        [weakSelf](const HttpRequestPtr &req) {
            auto self = weakSelf.lock();
            if (!self)
                return;
            const auto &headers = req->headers();
            auto ipHeaderFind = headers.find(self->fromHeader_);
            const ultrantor::InetAddress &peerAddr = req->getPeerAddr();
            if (ipHeaderFind == headers.end() ||
                !matchCidr(peerAddr, self->trustCIDRs_))
            {
                req->attributes()->insert(self->attributeKey_, peerAddr);
                return;
            }
            const std::string &ipHeader = ipHeaderFind->second;
            if (!self->useXForwardedFor_)
            {
                const auto addr = parseAddress(ipHeader);
                if (!addr || addr->isUnspecified())
                {
                    req->attributes()->insert(self->attributeKey_, peerAddr);
                }
                else
                {
                    req->attributes()->insert(self->attributeKey_, *addr);
                }
                return;
            }
            XForwardedForParser parser(ipHeader);
            std::string ip;
            while (!(ip = parser.getNext()).empty())
            {
                const auto addr = parseAddress(ip);
                if (!addr || addr->isUnspecified() ||
                    matchCidr(*addr, self->trustCIDRs_))
                {
                    continue;
                }
                req->attributes()->insert(self->attributeKey_, *addr);
                return;
            }
            req->attributes()->insert(self->attributeKey_, peerAddr);
        });
}

void RealIpResolver::shutdown()
{
}

const ultrantor::InetAddress &RealIpResolver::GetRealAddr(
    const HttpRequestPtr &req)
{
    auto *plugin = app().getPlugin<drogon::plugin::RealIpResolver>();
    if (!plugin)
    {
        return req->getPeerAddr();
    }
    return plugin->getRealAddr(req);
}

const ultrantor::InetAddress &RealIpResolver::getRealAddr(
    const HttpRequestPtr &req) const
{
    const std::shared_ptr<Attributes> &attributesPtr = req->getAttributes();
    if (!attributesPtr->find(attributeKey_))
    {
        return req->getPeerAddr();
    }
    return attributesPtr->get<ultrantor::InetAddress>(attributeKey_);
}
namespace
{
bool comparePrefixBytes(const char *addr,
                        size_t addrLen,
                        const std::string &network,
                        uint16_t prefixLen)
{
    if (addrLen != network.size())
    {
        return false;
    }
    const auto fullBytes = static_cast<size_t>(prefixLen / 8);
    const auto remainingBits = static_cast<uint8_t>(prefixLen % 8);
    if (fullBytes > 0 &&
        std::memcmp(addr, network.data(), fullBytes) != 0)
    {
        return false;
    }
    if (remainingBits == 0)
    {
        return true;
    }
    const auto mask = static_cast<uint8_t>(0xff << (8 - remainingBits));
    return (static_cast<uint8_t>(addr[fullBytes]) & mask) ==
           (static_cast<uint8_t>(network[fullBytes]) & mask);
}
}

bool RealIpResolver::matchCidr(const ultrantor::InetAddress &addr,
                               const CIDRs &trustCIDRs)
{
    const char *addrBytes = nullptr;
    size_t addrLen = 0;
    const sa_family_t family = addr.family();
    if (family == AF_INET)
    {
        const uint32_t v4 = addr.ipNetEndian();
        addrBytes = reinterpret_cast<const char *>(&v4);
        addrLen = sizeof(v4);
    }
    else if (family == AF_INET6)
    {
        const auto *v6 = addr.ip6NetEndian();
        if (v6 == nullptr)
            return false;
        addrBytes = reinterpret_cast<const char *>(v6);
        addrLen = 4 * sizeof(uint32_t);
    }
    else
    {
        return false;
    }
    for (const auto &cidr : trustCIDRs)
    {
        if (comparePrefixBytes(addrBytes, addrLen, cidr.network_,
                               cidr.prefixLen_))
        {
            return true;
        }
    }
    return false;
}

RealIpResolver::CIDR::CIDR(const std::string &ipOrCidr)
{
    auto pos = ipOrCidr.find('/');
    std::string ip = ipOrCidr;
    if (pos != std::string::npos)
    {
        ip = ipOrCidr.substr(0, pos);
        prefixLen_ = static_cast<uint16_t>(std::stoi(ipOrCidr.substr(pos + 1)));
    }

    ultrantor::InetAddress addr(ip, 0);
    if (addr.isUnspecified())
    {
        addr = ultrantor::InetAddress(ip, 0, true);
        if (addr.isUnspecified())
        {
            throw std::runtime_error("Bad ip address: " + ip);
        }
    }

    if (pos == std::string::npos)
    {
        prefixLen_ = addr.isIpV6() ? 128 : 32;
    }
    else if (prefixLen_ > (addr.isIpV6() ? 128 : 32))
    {
        throw std::runtime_error("Bad CIDR block: " + ipOrCidr);
    }

    network_ = addr.toIpNetEndian();
}
