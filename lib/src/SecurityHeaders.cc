#include <drogon/plugins/SecurityHeaders.h>

#include <drogon/HttpAppFramework.h>
#include <drogon/utils/Utilities.h>
#include <trantor/utils/Logger.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string_view>
#include <vector>

namespace
{
constexpr int64_t kDefaultHstsMaxAge = 31536000;
constexpr int64_t kMaxHstsMaxAge = 63072000;
constexpr std::size_t kMaxPolicyHeaderSize = 8192;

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

// Reads a case-insensitive enum string. "off" and empty values
// return an empty string (header omitted); unknown values are
// logged and yield @p fallback (already in emission form).
std::string readEnumString(const Json::Value &config,
                           const char *key,
                           const std::vector<std::string> &allowedLower,
                           const std::string &fallback,
                           bool emitUpper,
                           const char *pluginName)
{
    if (!config.isMember(key))
        return fallback;
    const auto &value = config[key];
    if (!value.isString())
    {
        LOG_ERROR << pluginName << ": config '" << key
                  << "' must be a string, using '" << fallback << "'";
        return fallback;
    }
    const auto lowered = toLowerString(drogon::utils::trim(
        std::string_view(value.asString())));
    if (lowered.empty() || lowered == "off")
        return std::string();
    for (const auto &token : allowedLower)
    {
        if (lowered == token)
            return emitUpper ? toUpperString(lowered) : lowered;
    }
    LOG_ERROR << pluginName << ": config '" << key << "' value '"
              << value.asString() << "' is not supported, using '"
              << fallback << "'";
    return fallback;
}

// Reads a verbatim policy header value. Control characters other
// than tab, DEL, and oversized values are rejected so config can
// never turn into response splitting.
std::string readPolicyString(const Json::Value &config,
                             const char *key,
                             const char *pluginName)
{
    if (!config.isMember(key))
        return std::string();
    const auto &value = config[key];
    if (!value.isString())
    {
        LOG_ERROR << pluginName << ": config '" << key
                  << "' must be a string, omitting the header";
        return std::string();
    }
    const auto trimmed =
        drogon::utils::trim(std::string_view(value.asString()));
    if (trimmed.empty())
        return std::string();
    if (trimmed.size() > kMaxPolicyHeaderSize)
    {
        LOG_ERROR << pluginName << ": config '" << key
                  << "' exceeds " << kMaxPolicyHeaderSize
                  << " bytes, omitting the header";
        return std::string();
    }
    for (const char ch : trimmed)
    {
        const auto c = static_cast<unsigned char>(ch);
        if ((c < 0x20 && c != '\t') || c == 0x7f)
        {
            LOG_ERROR << pluginName << ": config '" << key
                      << "' contains a control character, omitting "
                         "the header";
            return std::string();
        }
    }
    return std::string(trimmed);
}

std::string buildHstsValue(int64_t maxAge,
                           bool includeSubDomains,
                           bool preload)
{
    std::string out = "max-age=" + std::to_string(maxAge);
    if (includeSubDomains)
        out.append("; includeSubDomains");
    if (preload)
        out.append("; preload");
    return out;
}
}  // namespace

namespace drogon
{
namespace plugin
{

void SecurityHeaders::addIfAbsent(const HttpResponsePtr &resp,
                                  const char *field,
                                  const std::string &value)
{
    if (!resp || value.empty())
        return;
    if (!resp->getHeader(field).empty())
        return;  // the application set this header; it wins
    resp->addHeader(field, value);
}

void SecurityHeaders::onPreSending(const HttpRequestPtr &req,
                                   const HttpResponsePtr &resp)
{
    if (!resp)
        return;
    if (contentTypeOptions_)
        addIfAbsent(resp, "X-Content-Type-Options", "nosniff");
    addIfAbsent(resp, "X-Frame-Options", xFrameOptions_);
    addIfAbsent(resp, "Referrer-Policy", referrerPolicy_);
    if (hstsEnabled_ && !strictTransportSecurityValue_.empty() && req &&
        req->isOnSecureConnection())
    {
        addIfAbsent(resp,
                    "Strict-Transport-Security",
                    strictTransportSecurityValue_);
    }
    addIfAbsent(resp, "Content-Security-Policy", contentSecurityPolicy_);
    addIfAbsent(resp, "Permissions-Policy", permissionsPolicy_);
}

void SecurityHeaders::initAndStart(const Json::Value &config)
{
    const Json::Value emptyObject(Json::objectValue);
    const Json::Value &cfg = config.isObject() ? config : emptyObject;
    if (!config.isNull() && !config.isObject())
    {
        LOG_ERROR << "SecurityHeaders: plugin config must be an "
                     "object, using defaults";
    }
    enabled_ = readBool(cfg, "enabled", true, "SecurityHeaders");
    contentTypeOptions_ =
        readBool(cfg, "content_type_options", true, "SecurityHeaders");
    xFrameOptions_ = readEnumString(cfg,
                                     "x_frame_options",
                                     {"deny", "sameorigin"},
                                     "SAMEORIGIN",
                                     true,
                                     "SecurityHeaders");
    referrerPolicy_ =
        readEnumString(cfg,
                       "referrer_policy",
                       {"no-referrer",
                        "no-referrer-when-downgrade",
                        "origin",
                        "origin-when-cross-origin",
                        "same-origin",
                        "strict-origin",
                        "strict-origin-when-cross-origin",
                        "unsafe-url"},
                       "strict-origin-when-cross-origin",
                       false,
                       "SecurityHeaders");
    contentSecurityPolicy_ =
        readPolicyString(cfg, "content_security_policy", "SecurityHeaders");
    permissionsPolicy_ =
        readPolicyString(cfg, "permissions_policy", "SecurityHeaders");

    // Strict-Transport-Security: boolean or object form.
    hstsEnabled_ = true;
    strictTransportSecurityValue_.clear();
    if (!cfg.isMember("strict_transport_security"))
    {
        strictTransportSecurityValue_ =
            buildHstsValue(kDefaultHstsMaxAge, true, false);
    }
    else
    {
        const auto &hsts = cfg["strict_transport_security"];
        if (hsts.isBool())
        {
            hstsEnabled_ = hsts.asBool();
            if (hstsEnabled_)
            {
                strictTransportSecurityValue_ =
                    buildHstsValue(kDefaultHstsMaxAge, true, false);
            }
        }
        else if (hsts.isObject())
        {
            hstsEnabled_ = readBool(
                hsts, "enabled", true, "SecurityHeaders");
            int64_t maxAge = kDefaultHstsMaxAge;
            if (hsts.isMember("max_age"))
            {
                const auto &maxAgeValue = hsts["max_age"];
                if (!maxAgeValue.isNumeric())
                {
                    LOG_ERROR << "SecurityHeaders: config "
                                 "'strict_transport_security.max_age' "
                                 "must be a number, using "
                              << kDefaultHstsMaxAge;
                }
                else if (maxAgeValue.asInt64() < 0)
                {
                    LOG_WARN << "SecurityHeaders: config "
                                "'strict_transport_security.max_age' "
                                "must not be negative, using "
                             << kDefaultHstsMaxAge;
                }
                else if (maxAgeValue.asInt64() > kMaxHstsMaxAge)
                {
                    LOG_WARN << "SecurityHeaders: config "
                                "'strict_transport_security.max_age' ("
                             << maxAgeValue.asInt64()
                             << ") exceeds the maximum, clamping to "
                             << kMaxHstsMaxAge;
                    maxAge = kMaxHstsMaxAge;
                }
                else
                {
                    maxAge = maxAgeValue.asInt64();
                }
            }
            bool includeSubDomains = readBool(
                hsts, "include_sub_domains", true, "SecurityHeaders");
            const bool preload =
                readBool(hsts, "preload", false, "SecurityHeaders");
            if (preload && !includeSubDomains)
            {
                LOG_WARN << "SecurityHeaders: 'preload' requires "
                            "includeSubDomains; enabling it";
                includeSubDomains = true;
            }
            if (hstsEnabled_)
            {
                strictTransportSecurityValue_ =
                    buildHstsValue(maxAge, includeSubDomains, preload);
            }
        }
        else
        {
            LOG_ERROR << "SecurityHeaders: config "
                         "'strict_transport_security' must be a "
                         "boolean or an object, using the enabled "
                         "default";
            strictTransportSecurityValue_ =
                buildHstsValue(kDefaultHstsMaxAge, true, false);
        }
    }

    if (!enabled_)
    {
        LOG_WARN << "SecurityHeaders: disabled by config 'enabled': "
                    "false; no advice will be registered";
        return;
    }
    std::weak_ptr<SecurityHeaders> weakPtr = shared_from_this();
    drogon::app().registerPreSendingAdvice(
        [weakPtr](const HttpRequestPtr &req,
                  const HttpResponsePtr &resp) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
                return;
            thisPtr->onPreSending(req, resp);
        });
    LOG_TRACE << "SecurityHeaders: x-frame-options="
              << (xFrameOptions_.empty() ? "(off)" : xFrameOptions_)
              << " referrer-policy="
              << (referrerPolicy_.empty() ? "(off)" : referrerPolicy_)
              << " hsts="
              << (hstsEnabled_ ? strictTransportSecurityValue_
                               : std::string("(disabled)"))
              << " csp=" << (!contentSecurityPolicy_.empty())
              << " permissions-policy="
              << (!permissionsPolicy_.empty());
}

void SecurityHeaders::shutdown()
{
    LOG_TRACE << "SecurityHeaders plugin is shutdown!";
}

}  // namespace plugin
}  // namespace drogon
