#include <drogon/plugins/GlobalFilters.h>
#include <stdexcept>
#include <drogon/DrClassMap.h>
#include <drogon/HttpAppFramework.h>
#include "MiddlewaresFunction.h"
#include "HttpRequestImpl.h"
#include "HttpAppFrameworkImpl.h"

using namespace drogon::plugin;

namespace
{
// Characters that make an exempt pattern a real regex rather than a
// plain path. Patterns without any of these match exactly their own
// literal text under regex_match(), so they can be answered with a
// plain string comparison instead of running std::regex per request
// (the SecureSSLRedirector fast-path pattern).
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
}

void GlobalFilters::initAndStart(const JsonValue &config)
{
    if (config.isMember("filters") && config["filters"].isArray())
    {
        auto &filters = config["filters"];

        for (auto const &filter : filters)
        {
            if (filter.isString())
            {
                auto filterPtr = std::dynamic_pointer_cast<HttpFilterBase>(
                    drogon::DrClassMap::getSingleInstance(filter.asString()));
                if (filterPtr)
                {
                    filters_.push_back(filterPtr);
                }
                else
                {
                    throw std::runtime_error(
                        "GlobalFilters: filter '" + filter.asString() +
                        "' not found; check the filter class name");
                }
            }
        }
    }
    // Plain (meta-char-free) exempt patterns are answered with exact
    // string comparisons captured by the advice closure below, so the
    // common configuration never runs std::regex per request. The
    // compiled alternation keeps every pattern, so semantics are
    // unchanged: the fast path can only answer earlier, never
    // differently.
    std::vector<std::string> plainExempts;
    if (config.isMember("exempt"))
    {
        auto exempt = config["exempt"];
        if (exempt.isArray())
        {
            std::string regexStr;
            for (auto const &ex : exempt)
            {
                if (ex.isString())
                {
                    const std::string pattern = ex.asString();
                    if (!hasRegexMetaChars(pattern))
                        plainExempts.push_back(pattern);
                    regexStr.append("(").append(pattern).append(")|");
                }
                else
                {
                    LOG_ERROR << "exempt must be a string array!";
                }
            }
            if (!regexStr.empty())
            {
                regexStr.pop_back();
                exemptPegex_ = std::regex(regexStr);
                regexFlag_ = true;
            }
        }
        else if (exempt.isString())
        {
            const std::string pattern = exempt.asString();
            if (!hasRegexMetaChars(pattern))
                plainExempts.push_back(pattern);
            exemptPegex_ = std::regex(pattern);
            regexFlag_ = true;
        }
        else
        {
            LOG_ERROR << "exempt must be a string or string array!";
        }
    }
    std::weak_ptr<GlobalFilters> weakPtr = shared_from_this();
    drogon::app().registerPreRoutingAdvice(
        [weakPtr, plainExempts](const drogon::HttpRequestPtr &req,
                                drogon::AdviceCallback &&acb,
                                drogon::AdviceChainCallback &&accb) {
            auto thisPtr = weakPtr.lock();
            if (!thisPtr)
            {
                accb();
                return;
            }
            const std::string &path = req->path();
            for (const auto &plain : plainExempts)
            {
                if (path == plain)
                {
                    accb();
                    return;
                }
            }
            if (thisPtr->regexFlag_)
            {
                if (std::regex_match(path, thisPtr->exemptPegex_))
                {
                    accb();
                    return;
                }
            }

            drogon::middlewares_function::doFilters(
                thisPtr->filters_,
                std::static_pointer_cast<HttpRequestImpl>(req),
                [acb = std::move(acb),
                 accb = std::move(accb)](const HttpResponsePtr &resp) {
                    if (resp)
                    {
                        acb(resp);
                    }
                    else
                    {
                        accb();
                    }
                });
        });
}

void GlobalFilters::shutdown()
{
    filters_.clear();
}
