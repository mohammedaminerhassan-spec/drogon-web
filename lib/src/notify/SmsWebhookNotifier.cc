#include <drogon/notify/SmsWebhookNotifier.h>

#include <drogon/utils/Utilities.h>

#include <cstdio>
#include <exception>
#include <string_view>
#include <utility>

namespace drogon
{
namespace notify
{
namespace
{

bool parseEndpoint(const std::string &endpoint,
                   std::string &clientHost,
                   std::string &path)
{
    std::string_view rest;
    std::string scheme;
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
    const size_t slash = rest.find('/');
    std::string_view authority = rest;
    path = "/";
    if (slash != std::string_view::npos)
    {
        authority = rest.substr(0, slash);
        path.assign(rest.substr(slash));
    }
    if (authority.empty() ||
        authority.find('@') != std::string_view::npos ||
        authority.find_first_of(" \t\r\n") != std::string_view::npos)
    {
        return false;
    }
    clientHost = scheme + "://" + std::string(authority);
    return true;
}

std::string stringField(const JsonValue &payload, const char *key)
{
    if (payload.isObject() && payload.isMember(key) &&
        payload[key].isString())
        return payload[key].asString();
    return {};
}

std::string attributeField(const NotificationMessage &message,
                           const char *key)
{
    const auto it = message.attributes.find(key);
    return it == message.attributes.end() ? std::string{} : it->second;
}

// Escapes a value for safe embedding inside a JSON string literal.
// Used when a configured body template renders JSON so that message
// content containing quotes, backslashes, or control characters
// cannot break out of (or inject into) the JSON structure.
std::string jsonEscapeForStringContext(std::string_view value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (const char c : value)
    {
        switch (c)
        {
        case '"':
            out.append("\\\"");
            break;
        case '\\':
            out.append("\\\\");
            break;
        case '\n':
            out.append("\\n");
            break;
        case '\r':
            out.append("\\r");
            break;
        case '\t':
            out.append("\\t");
            break;
        case '\b':
            out.append("\\b");
            break;
        case '\f':
            out.append("\\f");
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20)
            {
                char buf[7];
                std::snprintf(buf,
                              sizeof(buf),
                              "\\u%04x",
                              static_cast<unsigned char>(c));
                out.append(buf);
            }
            else
            {
                out.push_back(c);
            }
        }
    }
    return out;
}

bool templateWantsJsonContext(const SmsWebhookConfig &config)
{
    if (config.contentType.find("json") != std::string::npos)
        return true;
    // Also treat a template that starts like a JSON object/array as
    // JSON even when the content type was left at a non-JSON default.
    std::size_t i = 0;
    while (i < config.bodyTemplate.size() &&
           (config.bodyTemplate[i] == ' ' || config.bodyTemplate[i] == '\t' ||
            config.bodyTemplate[i] == '\n' || config.bodyTemplate[i] == '\r'))
        ++i;
    return i < config.bodyTemplate.size() &&
           (config.bodyTemplate[i] == '{' || config.bodyTemplate[i] == '[');
}

// Single-pass placeholder renderer. Substituting {{to}}/{{message}}/
// {{subject}} in one scan (instead of sequential replaceAll passes)
// also prevents a substituted value from being re-scanned and
// substituted again (e.g. a message literally containing "{{subject}}").
std::string renderBodyTemplate(const std::string &tmpl,
                               const std::string &to,
                               const std::string &text,
                               const std::string &subject,
                               bool jsonContext)
{
    std::string out;
    out.reserve(tmpl.size());
    std::size_t i = 0;
    while (i < tmpl.size())
    {
        if (tmpl.compare(i, 2, "{{") == 0)
        {
            const std::size_t end = tmpl.find("}}", i + 2);
            if (end != std::string::npos)
            {
                const std::string_view name(tmpl.data() + i + 2,
                                            end - i - 2);
                if (name == "to" || name == "message" || name == "subject")
                {
                    const std::string &value = name == "to"
                                                   ? to
                                                   : (name == "message"
                                                          ? text
                                                          : subject);
                    out.append(jsonContext
                                   ? jsonEscapeForStringContext(value)
                                   : value);
                    i = end + 2;
                    continue;
                }
            }
        }
        out.push_back(tmpl[i++]);
    }
    return out;
}

}

SmsWebhookNotifier::SmsWebhookNotifier(SmsWebhookConfig config,
                                       HttpClientPtr client)
    : config_(std::move(config)), client_(std::move(client))
{
    if (!client_)
    {
        std::string clientHost;
        std::string path;
        if (parseEndpoint(config_.endpoint, clientHost, path))
        {
            try
            {
                client_ = HttpClient::newHttpClient(clientHost);
            }
            catch (const std::exception &)
            {
                client_ = nullptr;
            }
        }
    }
}

bool SmsWebhookNotifier::resolveFields(const NotificationMessage &message,
                                       std::string &to,
                                       std::string &text)
{
    to = attributeField(message, "to");
    if (to.empty())
        to = stringField(message.payload, "to");
    if (to.empty())
        to = stringField(message.payload, "phone");
    if (to.empty())
        to = attributeField(message, "phone");

    text = stringField(message.payload, "message");
    if (text.empty())
        text = stringField(message.payload, "text");
    if (text.empty())
        text = attributeField(message, "message");
    return !to.empty() && !text.empty();
}

std::string SmsWebhookNotifier::renderBody(const SmsWebhookConfig &config,
                                           const NotificationMessage &message,
                                           const std::string &to,
                                           const std::string &text)
{
    if (!config.bodyTemplate.empty())
    {
        // JSON-context templates get escaped substitutions so message
        // content cannot inject into or corrupt the JSON body; plain
        // text templates keep the raw substitution behavior.
        return renderBodyTemplate(config.bodyTemplate,
                                  to,
                                  text,
                                  message.subject,
                                  templateWantsJsonContext(config));
    }
    JsonValue body(JsonValue::Type::Object);
    body["to"] = to;
    body["message"] = text;
    body["subject"] = message.subject;
    if (!message.idempotencyKey.empty())
        body["idempotencyKey"] = message.idempotencyKey;
    return body.toJsonString();
}

void SmsWebhookNotifier::send(const NotificationMessage &message,
                              NotificationCallback callback)
{
    auto finishWith = [&callback](NotificationResult result) {
        if (callback)
        {
            auto cb = std::move(callback);
            callback = {};
            cb(result);
        }
    };

    std::string to;
    std::string text;
    if (!resolveFields(message, to, text))
    {
        NotificationResult result;
        result.error = "SMS destination or text is missing";
        finishWith(result);
        return;
    }

    std::string clientHost;
    std::string path;
    if (!parseEndpoint(config_.endpoint, clientHost, path))
    {
        NotificationResult result;
        result.error = "invalid SMS webhook endpoint";
        finishWith(result);
        return;
    }
    HttpClientPtr client = client_;
    if (!client)
    {
        NotificationResult result;
        result.error = "no HTTP client available";
        finishWith(result);
        return;
    }

    auto request = HttpRequest::newHttpRequest();
    request->setMethod(Post);
    request->setPath(path);
    if (!config_.contentType.empty())
        request->setContentTypeString(config_.contentType);
    if (!config_.authHeaderName.empty())
        request->addHeader(config_.authHeaderName, config_.authHeaderValue);
    if (!message.idempotencyKey.empty())
        request->addHeader("x-idempotency-key", message.idempotencyKey);
    request->setBody(renderBody(config_, message, to, text));
    client->sendRequest(
        request,
        [callback = std::move(callback)](
            ReqResult reqResult, const HttpResponsePtr &resp) mutable {
            NotificationResult result;
            result.ok = reqResult == ReqResult::Ok && resp &&
                        static_cast<int>(resp->statusCode()) >= 200 &&
                        static_cast<int>(resp->statusCode()) < 300;
            if (resp)
                result.statusCode = static_cast<int>(resp->statusCode());
            if (!result.ok)
            {
                result.error = "SMS webhook failed with status " +
                               std::to_string(result.statusCode);
            }
            if (callback)
                callback(result);
        },
        config_.timeoutSeconds);
}

}
}
