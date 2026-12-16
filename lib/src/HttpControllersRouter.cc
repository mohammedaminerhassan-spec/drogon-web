#include "HttpControllersRouter.h"
#include "HttpControllerBinder.h"
#include "HttpRequestImpl.h"
#include "HttpAppFrameworkImpl.h"
#include "MiddlewaresFunction.h"
#include <drogon/HttpSimpleController.h>
#include <drogon/WebSocketController.h>
#include <algorithm>
#include <cstring>
#include <functional>
#include <optional>
#include <utility>

using namespace drogon;

namespace
{
inline char asciiLowerByte(char c)
{
    return static_cast<char>(tolower(static_cast<unsigned char>(c)));
}
bool radixLiteralMatches(std::string_view edge,
                         std::string_view path,
                         size_t pos)
{
    if (edge.size() > path.size() - pos)
        return false;
    for (size_t i = 0; i < edge.size(); ++i)
    {
        if (asciiLowerByte(edge[i]) != asciiLowerByte(path[pos + i]))
            return false;
    }
    return true;
}
size_t radixCommonPrefix(std::string_view a, std::string_view b)
{
    const size_t limit = (std::min)(a.size(), b.size());
    size_t i = 0;
    while (i < limit && asciiLowerByte(a[i]) == asciiLowerByte(b[i]))
        ++i;
    return i;
}
std::string regexLiteralPrefix(std::string_view pattern)
{
    std::string prefix;
    size_t i = 0;
    if (i < pattern.size() && pattern[i] == '^')
        ++i;
    for (; i < pattern.size(); ++i)
    {
        const char c = pattern[i];
        switch (c)
        {
            case '|':
                return std::string{};
            case '.':
            case '[':
            case '(':
            case '$':
            case '^':
                return prefix;
            case '*':
            case '?':
                if (!prefix.empty())
                    prefix.pop_back();
                return prefix;
            case '+':
                return prefix;
            case '{':
            {
                size_t j = i + 1;
                unsigned long minimum = 0;
                bool anyDigit = false;
                while (j < pattern.size() && pattern[j] >= '0' &&
                       pattern[j] <= '9')
                {
                    anyDigit = true;
                    if (minimum <= 1)
                        minimum = minimum * 10 +
                                  static_cast<unsigned long>(pattern[j] - '0');
                    ++j;
                }
                if (anyDigit && j < pattern.size() &&
                    (pattern[j] == ',' || pattern[j] == '}') && minimum == 0 &&
                    !prefix.empty())
                {
                    prefix.pop_back();
                }
                return prefix;
            }
            case '\\':
            {
                if (i + 1 >= pattern.size())
                    return prefix;
                const char next = pattern[i + 1];
                if (next == '.' || next == '/' || next == '\\' ||
                    next == '-' || next == '_')
                {
                    prefix.push_back(next);
                    ++i;
                }
                else
                {
                    return prefix;
                }
                break;
            }
            default:
                prefix.push_back(c);
                break;
        }
    }
    return prefix;
}

bool literalPrefixMatches(const std::string &prefix,
                          std::string_view path,
                          bool ignoreCase)
{
    if (prefix.size() > path.size())
        return false;
    if (!ignoreCase)
        return path.substr(0, prefix.size()) == prefix;
    for (size_t i = 0; i < prefix.size(); ++i)
    {
        if (asciiLowerByte(prefix[i]) != asciiLowerByte(path[i]))
            return false;
    }
    return true;
}

bool radixIsRegexMeta(char c)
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
            return false;
    }
}
uint64_t staticCtrlHash(std::string_view key)
{
    uint64_t h = 1469598103934665603ULL;
    for (const char ch : key)
    {
        h ^= static_cast<unsigned char>(ch);
        h *= 1099511628211ULL;
    }
    return h;
}

struct RadixVisitedSet
{
    uint64_t codes[1024];
    uint32_t stamps[1024];
    uint32_t epoch{0};
};

// Per-IO-thread, generation-stamped visited set for radixLookup(): the
// old bool[1024] array cost a 1 KB memset on every parameterized-route
// lookup. A slot counts as used only when its stamp equals the current
// epoch, so no clearing is needed between lookups (the epoch wraparound
// clears the stamps once per 2^32 lookups). POD storage => no
// thread-exit destructor; route() is never re-entrant, so a single set
// per thread is safe.
RadixVisitedSet &radixVisitedSet()
{
    thread_local RadixVisitedSet set{};
    return set;
}
}

void HttpControllersRouter::init(
    const std::vector<ultrantor::EventLoop *> & )
{
    auto initMiddlewaresAndCorsMethods = [](const auto &item) {
        auto corsMethods = std::make_shared<std::string>("OPTIONS,");
        for (size_t i = 0; i < Invalid; ++i)
        {
            auto &binder = item.binders_[i];
            if (binder)
            {
                binder->middlewares_ = middlewares_function::createMiddlewares(
                    binder->middlewareNames_);
                binder->corsMethods_ = corsMethods;
                if (binder->isCORS_)
                {
                    if (i == Get)
                    {
                        corsMethods->append("GET,HEAD,");
                    }
                    else if (i != Options)
                    {
                        corsMethods->append(to_string_view((HttpMethod)i));
                        corsMethods->append(",");
                    }
                }
            }
        }
        corsMethods->pop_back();
    };

    for (auto &iter : simpleCtrlMap_)
    {
        initMiddlewaresAndCorsMethods(iter.second);
    }

    for (auto &iter : wsCtrlMap_)
    {
        initMiddlewaresAndCorsMethods(iter.second);
    }

    for (auto &router : wsCtrlVector_)
    {
        initMiddlewaresAndCorsMethods(router);
    }

    for (auto &router : ctrlVector_)
    {
        router.regex_ = std::regex(router.pathParameterPattern_,
                                   std::regex_constants::icase);
        router.literalPrefix_ =
            regexLiteralPrefix(router.pathParameterPattern_);
        router.literalPrefixReady_ = true;
        initMiddlewaresAndCorsMethods(router);
    }

    for (auto &slot : staticCtrlSlots_)
    {
        if (!slot.occupied_)
            continue;
        auto &router = slot.item_;
        router.regex_ = std::regex(router.pathParameterPattern_,
                                   std::regex_constants::icase);
        initMiddlewaresAndCorsMethods(router);
    }
}

void HttpControllersRouter::reset()
{
    simpleCtrlMap_.clear();
    staticCtrlSlots_.clear();
    staticCtrlCount_ = 0;
    radixNodes_.clear();
    radixRoutes_.clear();
    ctrlVector_.clear();
    wsCtrlMap_.clear();
    wsCtrlVector_.clear();
}

auto HttpControllersRouter::findStaticCtrl(std::string_view key)
    -> HttpControllerRouterItem *
{
    if (staticCtrlSlots_.empty())
        return nullptr;
    const size_t mask = staticCtrlSlots_.size() - 1;
    size_t idx = static_cast<size_t>(staticCtrlHash(key)) & mask;
    while (staticCtrlSlots_[idx].occupied_)
    {
        if (staticCtrlSlots_[idx].key_ == key)
            return &staticCtrlSlots_[idx].item_;
        idx = (idx + 1) & mask;
    }
    return nullptr;
}

auto HttpControllersRouter::insertStaticCtrl(const std::string &key,
                                             HttpControllerRouterItem &&item)
    -> HttpControllerRouterItem &
{
    if (staticCtrlSlots_.empty() ||
        (staticCtrlCount_ + 1) * 10 > staticCtrlSlots_.size() * 7)
    {
        size_t newSize = staticCtrlSlots_.empty()
                             ? 64
                             : staticCtrlSlots_.size() * 2;
        std::vector<StaticCtrlSlot> grown(newSize);
        const size_t mask = newSize - 1;
        for (auto &slot : staticCtrlSlots_)
        {
            if (!slot.occupied_)
                continue;
            size_t idx = static_cast<size_t>(staticCtrlHash(slot.key_)) & mask;
            while (grown[idx].occupied_)
                idx = (idx + 1) & mask;
            grown[idx].key_ = std::move(slot.key_);
            grown[idx].item_ = std::move(slot.item_);
            grown[idx].occupied_ = true;
        }
        staticCtrlSlots_ = std::move(grown);
    }
    const size_t mask = staticCtrlSlots_.size() - 1;
    size_t idx = static_cast<size_t>(staticCtrlHash(key)) & mask;
    while (staticCtrlSlots_[idx].occupied_)
    {
        if (staticCtrlSlots_[idx].key_ == key)
            return staticCtrlSlots_[idx].item_;
        idx = (idx + 1) & mask;
    }
    staticCtrlSlots_[idx].key_ = key;
    staticCtrlSlots_[idx].item_ = std::move(item);
    staticCtrlSlots_[idx].occupied_ = true;
    ++staticCtrlCount_;
    return staticCtrlSlots_[idx].item_;
}

std::vector<HttpHandlerInfo> HttpControllersRouter::getHandlersInfo() const
{
    std::vector<HttpHandlerInfo> ret;
    auto gatherInfo = [&ret](const std::string &path, const auto &item) {
        for (size_t i = 0; i < Invalid; ++i)
        {
            if (item.binders_[i])
            {
                std::string description;
                if constexpr (std::is_same_v<std::decay_t<decltype(item)>,
                                             SimpleControllerRouterItem>)

                {
                    description = std::string("HttpSimpleController: ") +
                                  item.binders_[i]->handlerName_;
                }
                else if constexpr (std::is_same_v<
                                       std::decay_t<decltype(item)>,
                                       WebSocketControllerRouterItem> ||
                                   std::is_same_v<
                                       std::decay_t<decltype(item)>,
                                       RegExWebSocketControllerRouterItem>)
                {
                    description = std::string("WebsocketController: ") +
                                  item.binders_[i]->handlerName_;
                }
                else
                {
                    description =
                        item.binders_[i]->handlerName_.empty()
                            ? std::string("Handler: ") +
                                  item.binders_[i]->binderPtr_->handlerName()
                            : std::string("HttpController: ") +
                                  item.binders_[i]->handlerName_;
                }
                ret.emplace_back(path, (HttpMethod)i, std::move(description));
            }
        }
    };

    for (auto &[path, item] : simpleCtrlMap_)
    {
        gatherInfo(path, item);
    }
    for (auto &item : ctrlVector_)
    {
        gatherInfo(item.pathPattern_, item);
    }
    for (auto &slot : staticCtrlSlots_)
    {
        if (slot.occupied_)
            gatherInfo(slot.item_.pathPattern_, slot.item_);
    }
    for (auto &[path, item] : wsCtrlMap_)
    {
        gatherInfo(path, item);
    }
    for (auto &item : wsCtrlVector_)
    {
        gatherInfo(item.pathPattern_, item);
    }
    return ret;
}

template <typename Binder, typename RouterItem>
static void addCtrlBinderToRouterItem(const std::shared_ptr<Binder> &binderPtr,
                                      RouterItem &router,
                                      const std::vector<HttpMethod> &methods)
{
    if (!methods.empty())
    {
        for (const auto &method : methods)
        {
            router.binders_[method] = binderPtr;
            if (method == Options)
            {
                binderPtr->isCORS_ = true;
            }
        }
    }
    else
    {
        binderPtr->isCORS_ = true;
        for (int i = 0; i < Invalid; ++i)
        {
            router.binders_[i] = binderPtr;
        }
    }
}

struct SimpleControllerProcessResult
{
    std::string lowerPath;
    std::vector<HttpMethod> validMethods;
    std::vector<std::string> middlewares;
};

static SimpleControllerProcessResult processSimpleControllerParams(
    const std::string &pathName,
    const std::vector<internal::HttpConstraint> &constraints)
{
    std::string path(pathName);
    std::transform(pathName.begin(),
                   pathName.end(),
                   path.begin(),
                   [](unsigned char c) { return tolower(c); });
    std::vector<HttpMethod> validMethods;
    std::vector<std::string> middlewareNames;
    for (const auto &constraint : constraints)
    {
        if (constraint.type() == internal::ConstraintType::HttpMiddleware)
        {
            middlewareNames.push_back(constraint.getMiddlewareName());
        }
        else if (constraint.type() == internal::ConstraintType::HttpMethod)
        {
            validMethods.push_back(constraint.getHttpMethod());
        }
        else
        {
            LOG_ERROR << "Invalid controller constraint type";
        }
    }
    return {
        std::move(path),
        std::move(validMethods),
        std::move(middlewareNames),
    };
}

void HttpControllersRouter::registerHttpSimpleController(
    const std::string &pathName,
    const std::string &ctrlName,
    const std::vector<internal::HttpConstraint> &constraints)
{
    assert(!pathName.empty());
    assert(!ctrlName.empty());
    auto result = processSimpleControllerParams(pathName, constraints);
    std::string path = std::move(result.lowerPath);

    auto &item = simpleCtrlMap_[path];
    auto binder = std::make_shared<HttpSimpleControllerBinder>();
    binder->handlerName_ = ctrlName;
    binder->middlewareNames_ = result.middlewares;
    // On failure the entry is NOT erased: the IO loops read
    // simpleCtrlMap_ lock-free in route(), so erasing from the main
    // loop here is a data race (and matchedPathPattern_ views could
    // dangle into the erased key). The binder stays not-ready instead,
    // and routing treats a not-ready entry as absent.
    drogon::app().getLoop()->queueInLoop([binder, ctrlName]() {
        auto &object_ = DrClassMap::getSingleInstance(ctrlName);
        auto controller =
            std::dynamic_pointer_cast<HttpSimpleControllerBase>(object_);
        if (!controller)
        {
            LOG_ERROR << "Controller class not found: " << ctrlName;
            return;
        }
        binder->controller_ = controller;
        binder->responseCache_ = IOThreadStorage<HttpResponsePtr>();
        binder->handlerReady_.store(true, std::memory_order_release);
    });

    addCtrlBinderToRouterItem(binder, item, result.validMethods);
}

void HttpControllersRouter::registerWebSocketController(
    const std::string &pathName,
    const std::string &ctrlName,
    const std::vector<internal::HttpConstraint> &constraints)
{
    assert(!pathName.empty());
    assert(!ctrlName.empty());
    auto result = processSimpleControllerParams(pathName, constraints);
    std::string path = std::move(result.lowerPath);

    auto &item = wsCtrlMap_[path];
    auto binder = std::make_shared<WebsocketControllerBinder>();
    binder->handlerName_ = ctrlName;
    binder->middlewareNames_ = result.middlewares;
    // Not-ready marking instead of erase: see registerHttpSimpleController.
    drogon::app().getLoop()->queueInLoop([binder, ctrlName]() {
        auto &object_ = DrClassMap::getSingleInstance(ctrlName);
        auto controller =
            std::dynamic_pointer_cast<WebSocketControllerBase>(object_);
        if (!controller)
        {
            LOG_ERROR << "Websocket controller class not found: " << ctrlName;
            return;
        }

        binder->controller_ = controller;
        binder->handlerReady_.store(true, std::memory_order_release);
    });

    addCtrlBinderToRouterItem(binder, item, result.validMethods);
}

void HttpControllersRouter::registerWebSocketControllerRegex(
    const std::string &regExp,
    const std::string &ctrlName,
    const std::vector<internal::HttpConstraint> &constraints)
{
    assert(!regExp.empty());
    assert(!ctrlName.empty());
    auto result = processSimpleControllerParams(regExp, constraints);
    auto binder = std::make_shared<WebsocketControllerBinder>();
    binder->handlerName_ = ctrlName;
    binder->middlewareNames_ = result.middlewares;
    drogon::app().getLoop()->queueInLoop([binder, ctrlName]() {
        auto &object_ = DrClassMap::getSingleInstance(ctrlName);
        auto controller =
            std::dynamic_pointer_cast<WebSocketControllerBase>(object_);
        if (!controller)
        {
            LOG_ERROR << "Websocket controller class not found: " << ctrlName;
            return;
        }
        binder->controller_ = controller;
        binder->handlerReady_.store(true, std::memory_order_release);
    });
    struct RegExWebSocketControllerRouterItem router;
    router.pathPattern_ = regExp;
    // Case-insensitive, matching the HTTP regex routes (compiled with
    // icase in init()) and the case-insensitive wsCtrlMap_ lookups:
    // uppercase in a WS regex pattern must still match lowercase
    // request paths.
    router.regex_ = std::regex(regExp, std::regex_constants::icase);
    router.literalPrefix_ = regexLiteralPrefix(regExp);
    router.literalPrefixReady_ = true;
    addCtrlBinderToRouterItem(binder, router, result.validMethods);
    wsCtrlVector_.push_back(std::move(router));
}

void HttpControllersRouter::addHttpRegex(
    const std::string &regExp,
    const internal::HttpBinderBasePtr &binder,
    const std::vector<HttpMethod> &validMethods,
    const std::vector<std::string> &middlewareNames,
    const std::string &handlerName)
{
    auto binderInfo = std::make_shared<HttpControllerBinder>();
    binderInfo->middlewareNames_ = middlewareNames;
    binderInfo->handlerName_ = handlerName;
    binderInfo->binderPtr_ = binder;
    drogon::app().getLoop()->queueInLoop([binderInfo]() {
        binderInfo->responseCache_ = IOThreadStorage<HttpResponsePtr>();
    });

    addRegexCtrlBinder(binderInfo, regExp, regExp, validMethods);
}

void HttpControllersRouter::addHttpPath(
    const std::string &path,
    const internal::HttpBinderBasePtr &binder,
    const std::vector<HttpMethod> &validMethods,
    const std::vector<std::string> &middlewareNames,
    const std::string &handlerName)
{
    std::vector<size_t> places;
    std::string tmpPath = path;
    std::string paras;
    static const std::regex regex("\\{([^/]*)\\}");
    std::smatch results;
    auto pos = tmpPath.find('?');
    if (pos != std::string::npos)
    {
        paras = tmpPath.substr(pos + 1);
        tmpPath = tmpPath.substr(0, pos);
    }
    std::string originPath = tmpPath;
    size_t placeIndex = 1;
    while (std::regex_search(tmpPath, results, regex))
    {
        if (results.size() > 1)
        {
            auto result = results[1].str();
            if (!result.empty() &&
                std::all_of(result.begin(), result.end(), [](const char c) {
                    return std::isdigit(c);
                }))
            {
                auto place = (size_t)std::stoi(result);
                if (place > binder->paramCount() || place == 0)
                {
                    LOG_ERROR << "Parameter placeholder(value=" << place
                              << ") out of range (1 to " << binder->paramCount()
                              << ")";
                    LOG_ERROR << "Path pattern: " << path;
                    exit(1);
                }
                if (!std::all_of(places.begin(),
                                 places.end(),
                                 [place](size_t i) { return i != place; }))
                {
                    LOG_ERROR << "Parameter placeholders are duplicated: index="
                              << place;
                    LOG_ERROR << "Path pattern: " << path;
                    exit(1);
                }
                places.push_back(place);
            }
            else
            {
                static const std::regex regNumberAndName("([0-9]+):.*");
                std::smatch regexResult;
                if (std::regex_match(result, regexResult, regNumberAndName))
                {
                    assert(regexResult.size() == 2 && regexResult[1].matched);
                    auto num = regexResult[1].str();
                    auto place = (size_t)std::stoi(num);
                    if (place > binder->paramCount() || place == 0)
                    {
                        LOG_ERROR << "Parameter placeholder(value=" << place
                                  << ") out of range (1 to "
                                  << binder->paramCount() << ")";
                        LOG_ERROR << "Path pattern: " << path;
                        exit(1);
                    }
                    if (!std::all_of(places.begin(),
                                     places.end(),
                                     [place](size_t i) { return i != place; }))
                    {
                        LOG_ERROR
                            << "Parameter placeholders are duplicated: index="
                            << place;
                        LOG_ERROR << "Path pattern: " << path;
                        exit(1);
                    }
                    places.push_back(place);
                }
                else
                {
                    if (!std::all_of(places.begin(),
                                     places.end(),
                                     [placeIndex](size_t i) {
                                         return i != placeIndex;
                                     }))
                    {
                        LOG_ERROR
                            << "Parameter placeholders are duplicated: index="
                            << placeIndex;
                        LOG_ERROR << "Path pattern: " << path;
                        exit(1);
                    }
                    places.push_back(placeIndex);
                }
            }
            ++placeIndex;
        }
        tmpPath = results.suffix();
    }
    std::vector<std::pair<std::string, size_t>> parametersPlaces;
    if (!paras.empty())
    {
        static const std::regex pregex("([^&]*)=\\{([^&]*)\\}&*");
        while (std::regex_search(paras, results, pregex))
        {
            if (results.size() > 2)
            {
                auto result = results[2].str();
                if (!result.empty() &&
                    std::all_of(result.begin(), result.end(), [](const char c) {
                        return std::isdigit(c);
                    }))
                {
                    auto place = (size_t)std::stoi(result);
                    if (place > binder->paramCount() || place == 0)
                    {
                        LOG_ERROR << "Parameter placeholder(value=" << place
                                  << ") out of range (1 to "
                                  << binder->paramCount() << ")";
                        LOG_ERROR << "Path pattern: " << path;
                        exit(1);
                    }
                    if (!std::all_of(places.begin(),
                                     places.end(),
                                     [place](size_t i) {
                                         return i != place;
                                     }) ||
                        !all_of(parametersPlaces.begin(),
                                parametersPlaces.end(),
                                [place](const std::pair<std::string, size_t>
                                            &item) {
                                    return item.second != place;
                                }))
                    {
                        LOG_ERROR << "Parameter placeholders are "
                                     "duplicated: index="
                                  << place;
                        LOG_ERROR << "Path pattern: " << path;
                        exit(1);
                    }
                    parametersPlaces.emplace_back(results[1].str(), place);
                }
                else
                {
                    std::regex regNumberAndName("([0-9]+):.*");
                    std::smatch regexResult;
                    if (std::regex_match(result, regexResult, regNumberAndName))
                    {
                        assert(regexResult.size() == 2 &&
                               regexResult[1].matched);
                        auto num = regexResult[1].str();
                        auto place = (size_t)std::stoi(num);
                        if (place > binder->paramCount() || place == 0)
                        {
                            LOG_ERROR << "Parameter placeholder(value=" << place
                                      << ") out of range (1 to "
                                      << binder->paramCount() << ")";
                            LOG_ERROR << "Path pattern: " << path;
                            exit(1);
                        }
                        if (!std::all_of(places.begin(),
                                         places.end(),
                                         [place](size_t i) {
                                             return i != place;
                                         }) ||
                            !all_of(parametersPlaces.begin(),
                                    parametersPlaces.end(),
                                    [place](const std::pair<std::string, size_t>
                                                &item) {
                                        return item.second != place;
                                    }))
                        {
                            LOG_ERROR << "Parameter placeholders are "
                                         "duplicated: index="
                                      << place;
                            LOG_ERROR << "Path pattern: " << path;
                            exit(1);
                        }
                        parametersPlaces.emplace_back(results[1].str(), place);
                    }
                    else
                    {
                        if (!std::all_of(places.begin(),
                                         places.end(),
                                         [placeIndex](size_t i) {
                                             return i != placeIndex;
                                         }) ||
                            !all_of(parametersPlaces.begin(),
                                    parametersPlaces.end(),
                                    [placeIndex](
                                        const std::pair<std::string, size_t>
                                            &item) {
                                        return item.second != placeIndex;
                                    }))
                        {
                            LOG_ERROR << "Parameter placeholders are "
                                         "duplicated: index="
                                      << placeIndex;
                            LOG_ERROR << "Path pattern: " << path;
                            exit(1);
                        }
                        parametersPlaces.emplace_back(results[1].str(),
                                                      placeIndex);
                    }
                }
                ++placeIndex;
            }
            paras = results.suffix();
        }
    }
    auto binderInfo = std::make_shared<HttpControllerBinder>();
    binderInfo->middlewareNames_ = middlewareNames;
    binderInfo->handlerName_ = handlerName;
    binderInfo->binderPtr_ = binder;
    binderInfo->parameterPlaces_ = std::move(places);
    binderInfo->queryParametersPlaces_ = std::move(parametersPlaces);
    drogon::app().getLoop()->queueInLoop([binderInfo]() {
        binderInfo->responseCache_ = IOThreadStorage<HttpResponsePtr>();
    });
    auto pathParameterPattern =
        std::regex_replace(originPath, regex, "([^/]*)");
    if (originPath != pathParameterPattern)
    {
        const size_t ctrlIndex = addRegexCtrlBinder(binderInfo,
                                                    path,
                                                    pathParameterPattern,
                                                    validMethods);
        if (radixRegisterRoute(ctrlIndex, originPath))
            ctrlVector_[ctrlIndex].inRadix_ = true;
        return;
    }

    std::string loweredPath;
    std::transform(originPath.begin(),
                   originPath.end(),
                   std::back_inserter(loweredPath),
                   [](unsigned char c) { return tolower(c); });

    HttpControllerRouterItem router;
    router.pathParameterPattern_ = pathParameterPattern;
    router.pathPattern_ = path;
    auto &routerItem = insertStaticCtrl(loweredPath, std::move(router));

    addCtrlBinderToRouterItem(binderInfo, routerItem, validMethods);
}

bool HttpControllersRouter::radixRegisterRoute(size_t ctrlIndex,
                                               const std::string &originPath)
{
    for (const auto &existing : radixRoutes_)
    {
        if (existing->ctrlIndex_ == ctrlIndex)
            return true;
    }
    auto record = std::make_unique<RadixRoute>();
    record->templateText_ = originPath;
    record->ctrlIndex_ = ctrlIndex;
    {
        const std::string &tpl = record->templateText_;
        std::vector<RadixToken> tokens;
        size_t litStart = 0;
        size_t i = 0;
        bool eligible = true;
        auto flushLiteral = [&](size_t upto) {
            if (!eligible || upto <= litStart)
                return;
            for (size_t k = litStart; k < upto; ++k)
            {
                if (radixIsRegexMeta(tpl[k]))
                {
                    eligible = false;
                    return;
                }
            }
            tokens.push_back(RadixToken{
                false,
                std::string_view(tpl.data() + litStart, upto - litStart)});
        };
        while (i < tpl.size() && eligible)
        {
            if (tpl[i] != '{')
            {
                ++i;
                continue;
            }
            size_t j = i + 1;
            while (j < tpl.size() && tpl[j] != '}' && tpl[j] != '/' &&
                   tpl[j] != '{')
                ++j;
            if (j >= tpl.size() || tpl[j] != '}')
            {
                eligible = false;
                break;
            }
            flushLiteral(i);
            if (!eligible)
                break;
            tokens.push_back(RadixToken{
                true,
                std::string_view(tpl.data() + i + 1, j - i - 1)});
            i = j + 1;
            litStart = i;
        }
        if (eligible)
            flushLiteral(tpl.size());
        if (!eligible)
            return false;
        record->tokens_ = std::move(tokens);
    }
    const int32_t routeIndex = static_cast<int32_t>(radixRoutes_.size());
    radixRoutes_.push_back(std::move(record));
    if (radixNodes_.empty())
        radixNodes_.push_back(RadixNode{});
    const RadixRoute &route = *radixRoutes_.back();
    std::function<void(int32_t, std::string_view, size_t)> insertLiteral =
        [&](int32_t nodeIdx, std::string_view text, size_t nextTok) {
            int32_t bestChild = -1;
            size_t bestCommon = 0;
            for (const int32_t childIdx :
                 radixNodes_[nodeIdx].literalChildren_)
            {
                const size_t common = radixCommonPrefix(
                    radixNodes_[childIdx].edge_, text);
                if (common > bestCommon)
                {
                    bestCommon = common;
                    bestChild = childIdx;
                }
            }
            if (bestChild < 0)
            {
                const int32_t childIdx =
                    static_cast<int32_t>(radixNodes_.size());
                RadixNode fresh;
                fresh.edge_ = std::string(text);
                radixNodes_.push_back(std::move(fresh));
                radixNodes_[nodeIdx].literalChildren_.push_back(childIdx);
                std::function<void(int32_t, size_t)> insertTokens =
                    [&](int32_t atNode, size_t tokIdx) {
                        if (tokIdx >= route.tokens_.size())
                        {
                            if (radixNodes_[atNode].terminalRoute_ < 0)
                                radixNodes_[atNode].terminalRoute_ = routeIndex;
                            return;
                        }
                        const RadixToken &tok = route.tokens_[tokIdx];
                        if (tok.isParam)
                        {
                            if (radixNodes_[atNode].paramChild_ < 0)
                            {
                                const int32_t paramIdx = static_cast<int32_t>(
                                    radixNodes_.size());
                                radixNodes_.push_back(RadixNode{});
                                radixNodes_[atNode].paramChild_ = paramIdx;
                            }
                            insertTokens(radixNodes_[atNode].paramChild_,
                                         tokIdx + 1);
                        }
                        else
                        {
                            insertLiteral(atNode, tok.text, tokIdx + 1);
                        }
                    };
                insertTokens(childIdx, nextTok);
                return;
            }
            RadixNode &child = radixNodes_[bestChild];
            if (bestCommon == child.edge_.size())
            {
                if (bestCommon == text.size())
                {
                    if (nextTok >= route.tokens_.size())
                    {
                        if (child.terminalRoute_ < 0)
                            child.terminalRoute_ = routeIndex;
                        return;
                    }
                    const RadixToken &tok = route.tokens_[nextTok];
                    if (tok.isParam)
                    {
                        if (radixNodes_[bestChild].paramChild_ < 0)
                        {
                            const int32_t paramIdx = static_cast<int32_t>(
                                radixNodes_.size());
                            radixNodes_.push_back(RadixNode{});
                            radixNodes_[bestChild].paramChild_ = paramIdx;
                        }
                        std::function<void(int32_t, size_t)> walkTokens =
                            [&](int32_t atNode, size_t tokIdx) {
                                if (tokIdx >= route.tokens_.size())
                                {
                                    if (radixNodes_[atNode].terminalRoute_ < 0)
                                        radixNodes_[atNode].terminalRoute_ =
                                            routeIndex;
                                    return;
                                }
                                const RadixToken &next =
                                    route.tokens_[tokIdx];
                                if (next.isParam)
                                {
                                    if (radixNodes_[atNode].paramChild_ < 0)
                                    {
                                        const int32_t paramIdx =
                                            static_cast<int32_t>(
                                                radixNodes_.size());
                                        radixNodes_.push_back(RadixNode{});
                                        radixNodes_[atNode].paramChild_ =
                                            paramIdx;
                                    }
                                    walkTokens(
                                        radixNodes_[atNode].paramChild_,
                                        tokIdx + 1);
                                }
                                else
                                {
                                    insertLiteral(atNode,
                                                  next.text,
                                                  tokIdx + 1);
                                }
                            };
                        walkTokens(radixNodes_[bestChild].paramChild_,
                                   nextTok + 1);
                    }
                    else
                    {
                        insertLiteral(bestChild, tok.text, nextTok + 1);
                    }
                    return;
                }
                insertLiteral(bestChild,
                              text.substr(bestCommon),
                              nextTok);
                return;
            }
            RadixNode suffix;
            suffix.edge_ = child.edge_.substr(bestCommon);
            suffix.paramChild_ = child.paramChild_;
            suffix.literalChildren_ = child.literalChildren_;
            suffix.terminalRoute_ = child.terminalRoute_;
            const int32_t suffixIdx =
                static_cast<int32_t>(radixNodes_.size());
            radixNodes_.push_back(std::move(suffix));
            RadixNode &splitNode = radixNodes_[bestChild];
            splitNode.edge_ = splitNode.edge_.substr(0, bestCommon);
            splitNode.paramChild_ = -1;
            splitNode.terminalRoute_ = -1;
            splitNode.literalChildren_ = {suffixIdx};
            if (bestCommon == text.size())
            {
                if (nextTok >= route.tokens_.size())
                {
                    radixNodes_[bestChild].terminalRoute_ = routeIndex;
                    return;
                }
                const RadixToken &tok = route.tokens_[nextTok];
                if (tok.isParam)
                {
                    const int32_t paramIdx =
                        static_cast<int32_t>(radixNodes_.size());
                    radixNodes_.push_back(RadixNode{});
                    radixNodes_[bestChild].paramChild_ = paramIdx;
                    std::function<void(int32_t, size_t)> walkTokens =
                        [&](int32_t atNode, size_t tokIdx) {
                            if (tokIdx >= route.tokens_.size())
                            {
                                if (radixNodes_[atNode].terminalRoute_ < 0)
                                    radixNodes_[atNode].terminalRoute_ =
                                        routeIndex;
                                return;
                            }
                            const RadixToken &next = route.tokens_[tokIdx];
                            if (next.isParam)
                            {
                                if (radixNodes_[atNode].paramChild_ < 0)
                                {
                                    const int32_t pIdx =
                                        static_cast<int32_t>(radixNodes_.size());
                                    radixNodes_.push_back(RadixNode{});
                                    radixNodes_[atNode].paramChild_ = pIdx;
                                }
                                walkTokens(radixNodes_[atNode].paramChild_,
                                           tokIdx + 1);
                            }
                            else
                            {
                                insertLiteral(atNode,
                                              next.text,
                                              tokIdx + 1);
                            }
                        };
                    walkTokens(paramIdx, nextTok + 1);
                }
                else
                {
                    insertLiteral(bestChild, tok.text, nextTok + 1);
                }
                return;
            }
            const int32_t freshIdx =
                static_cast<int32_t>(radixNodes_.size());
            RadixNode fresh;
            fresh.edge_ = std::string(text.substr(bestCommon));
            radixNodes_.push_back(std::move(fresh));
            radixNodes_[bestChild].literalChildren_.push_back(freshIdx);
            if (nextTok >= route.tokens_.size())
            {
                radixNodes_[freshIdx].terminalRoute_ = routeIndex;
                return;
            }
            const RadixToken &tok = route.tokens_[nextTok];
            if (tok.isParam)
            {
                const int32_t paramIdx =
                    static_cast<int32_t>(radixNodes_.size());
                radixNodes_.push_back(RadixNode{});
                radixNodes_[freshIdx].paramChild_ = paramIdx;
                std::function<void(int32_t, size_t)> walkTokens =
                    [&](int32_t atNode, size_t tokIdx) {
                        if (tokIdx >= route.tokens_.size())
                        {
                            if (radixNodes_[atNode].terminalRoute_ < 0)
                                radixNodes_[atNode].terminalRoute_ = routeIndex;
                            return;
                        }
                        const RadixToken &next = route.tokens_[tokIdx];
                        if (next.isParam)
                        {
                            if (radixNodes_[atNode].paramChild_ < 0)
                            {
                                const int32_t pIdx = static_cast<int32_t>(
                                    radixNodes_.size());
                                radixNodes_.push_back(RadixNode{});
                                radixNodes_[atNode].paramChild_ = pIdx;
                            }
                            walkTokens(radixNodes_[atNode].paramChild_,
                                       tokIdx + 1);
                        }
                        else
                        {
                            insertLiteral(atNode, next.text, tokIdx + 1);
                        }
                    };
                walkTokens(paramIdx, nextTok + 1);
            }
            else
            {
                insertLiteral(freshIdx, tok.text, nextTok + 1);
            }
        };
    if (route.tokens_.empty())
    {
        radixNodes_.front().terminalRoute_ = routeIndex;
    }
    else if (route.tokens_.front().isParam)
    {
        const int32_t paramIdx = static_cast<int32_t>(radixNodes_.size());
        radixNodes_.push_back(RadixNode{});
        radixNodes_.front().paramChild_ = paramIdx;
        std::function<void(int32_t, size_t)> walkTokens =
            [&](int32_t atNode, size_t tokIdx) {
                if (tokIdx >= route.tokens_.size())
                {
                    if (radixNodes_[atNode].terminalRoute_ < 0)
                        radixNodes_[atNode].terminalRoute_ = routeIndex;
                    return;
                }
                const RadixToken &tok = route.tokens_[tokIdx];
                if (tok.isParam)
                {
                    if (radixNodes_[atNode].paramChild_ < 0)
                    {
                        const int32_t pIdx =
                            static_cast<int32_t>(radixNodes_.size());
                        radixNodes_.push_back(RadixNode{});
                        radixNodes_[atNode].paramChild_ = pIdx;
                    }
                    walkTokens(radixNodes_[atNode].paramChild_, tokIdx + 1);
                }
                else
                {
                    insertLiteral(atNode, tok.text, tokIdx + 1);
                }
            };
        walkTokens(paramIdx, 1);
    }
    else
    {
        insertLiteral(0, route.tokens_.front().text, 1);
    }
    return true;
}

bool HttpControllersRouter::radixLookup(std::string_view path,
                                        HttpMethod method,
                                        size_t &winnerCtrlIndex,
                                        int32_t &winnerRouteIndex)
{
    winnerCtrlIndex = ctrlVector_.size();
    winnerRouteIndex = -1;
    if (radixNodes_.empty() || path.size() > 0xffffffffULL)
        return false;
    struct Frame
    {
        int32_t node;
        uint32_t pos;
    };
    Frame stack[256];
    size_t stackSize = 0;
    // Open-address visited set (1024 slots): duplicate detection is
    // O(1) amortized instead of a linear scan, with the same capacity
    // and overflow (fall back to the regex scan) behavior as before.
    // Generation-stamped: no per-lookup memset (see radixVisitedSet).
    auto &visited = radixVisitedSet();
    uint32_t epoch = ++visited.epoch;
    if (epoch == 0)
    {
        // Wrapped around: clear the stale stamps and restart counting.
        std::memset(visited.stamps, 0, sizeof(visited.stamps));
        epoch = visited.epoch = 1;
    }
    int32_t candidates[64];
    size_t candidateCount = 0;
    bool overflow = false;
    auto pushFrame = [&](int32_t node, size_t pos) {
        const uint64_t code =
            (static_cast<uint64_t>(static_cast<uint32_t>(node)) << 32) |
            static_cast<uint32_t>(pos);
        size_t slot =
            static_cast<size_t>((code * 0x9E3779B97F4A7C15ULL) >> 54);
        for (size_t probe = 0; probe < 1024; ++probe)
        {
            if (visited.stamps[slot] != epoch)
            {
                if (stackSize >= 256)
                    return false;
                visited.stamps[slot] = epoch;
                visited.codes[slot] = code;
                stack[stackSize++] = Frame{node, static_cast<uint32_t>(pos)};
                return true;
            }
            if (visited.codes[slot] == code)
                return true;
            slot = (slot + 1) & 1023;
        }
        return false;
    };
    if (!pushFrame(0, 0))
        return true;
    while (stackSize > 0 && !overflow)
    {
        const Frame frame = stack[--stackSize];
        const RadixNode &node = radixNodes_[frame.node];
        const size_t pos = frame.pos;
        if (pos == path.size() && node.terminalRoute_ >= 0)
        {
            bool seen = false;
            for (size_t i = 0; i < candidateCount; ++i)
            {
                if (candidates[i] == node.terminalRoute_)
                {
                    seen = true;
                    break;
                }
            }
            if (!seen)
            {
                if (candidateCount >= 64)
                {
                    overflow = true;
                    break;
                }
                candidates[candidateCount++] = node.terminalRoute_;
            }
        }
        if (node.paramChild_ >= 0)
        {
            size_t maxRun = 0;
            while (pos + maxRun < path.size() && path[pos + maxRun] != '/')
                ++maxRun;
            for (size_t split = 0; split <= maxRun; ++split)
            {
                if (!pushFrame(node.paramChild_, pos + split))
                {
                    overflow = true;
                    break;
                }
            }
            if (overflow)
                break;
        }
        for (const int32_t childIdx : node.literalChildren_)
        {
            const RadixNode &child = radixNodes_[childIdx];
            if (radixLiteralMatches(child.edge_, path, pos))
            {
                if (!pushFrame(childIdx, pos + child.edge_.size()))
                {
                    overflow = true;
                    break;
                }
            }
        }
    }
    if (overflow)
        return true;
    for (size_t i = 0; i < candidateCount; ++i)
    {
        const int32_t routeIdx = candidates[i];
        const RadixRoute &rec =
            *radixRoutes_[static_cast<size_t>(routeIdx)];
        const auto &item = ctrlVector_[rec.ctrlIndex_];
        if (item.binders_[method] && rec.ctrlIndex_ < winnerCtrlIndex)
        {
            winnerCtrlIndex = rec.ctrlIndex_;
            winnerRouteIndex = routeIdx;
        }
    }
    return false;
}

RouteResult HttpControllersRouter::route(const HttpRequestImplPtr &req)
{
    const std::string &path = req->path();
    RouteResult routeResult{RouteResult::NotFound, nullptr};
    const auto checkSimpleMap = [&](const std::string &key) {
        auto it = simpleCtrlMap_.find(key);
        if (it == simpleCtrlMap_.end())
            return false;
        auto &ctrlInfo = it->second;
        auto &binder = ctrlInfo.binders_[req->method()];
        if (binder && !binder->isHandlerReady()) [[unlikely]]
        {
            // Controller class not found (or not resolved yet): treat
            // the entry as absent instead of dispatching a null
            // controller or racing an erase from the main loop.
            return false;
        }
        req->setMatchedPathPattern(it->first);
        if (!binder) [[unlikely]]
        {
            routeResult = {RouteResult::MethodNotAllowed, nullptr};
        }
        else
        {
            routeResult = {RouteResult::Success, binder};
        }
        return true;
    };
    if (!simpleCtrlMap_.empty() && checkSimpleMap(path))
        return routeResult;
    HttpControllerRouterItem *routerItemPtr = nullptr;
    std::smatch result;
    bool radixSelected = false;
    int32_t radixWinnerRoute = -1;
    if (auto *staticItem = findStaticCtrl(path))
        routerItemPtr = staticItem;
    if (!routerItemPtr)
    {
        std::string loweredPath;
        if (std::any_of(path.begin(), path.end(), [](unsigned char c) {
                return c != tolower(c);
            }))
        {
            loweredPath.resize(path.size());
            std::transform(path.begin(),
                           path.end(),
                           loweredPath.begin(),
                           [](unsigned char c) { return tolower(c); });
            if (!simpleCtrlMap_.empty() && checkSimpleMap(loweredPath))
                return routeResult;
            if (auto *staticItem = findStaticCtrl(loweredPath))
                routerItemPtr = staticItem;
        }
    }
    if (!routerItemPtr)
    {
        size_t radixWinnerIndex = ctrlVector_.size();
        const bool radixOverflow = radixLookup(path,
                                                req->method(),
                                                radixWinnerIndex,
                                                radixWinnerRoute);
        const size_t scanLimit =
            radixOverflow ? ctrlVector_.size() : radixWinnerIndex;
        for (size_t i = 0; i < scanLimit; ++i)
        {
            auto &item = ctrlVector_[i];
            if (!radixOverflow && item.inRadix_)
                continue;
            if (item.literalPrefixReady_ && !item.literalPrefix_.empty() &&
                !literalPrefixMatches(item.literalPrefix_, path, true))
                continue;
            const auto &ctrlRegex = item.regex_;
            if (item.binders_[req->method()] &&
                std::regex_match(path, result, ctrlRegex))
            {
                routerItemPtr = &item;
                break;
            }
        }
        if (!routerItemPtr && !radixOverflow &&
            radixWinnerIndex < ctrlVector_.size())
        {
            routerItemPtr = &ctrlVector_[radixWinnerIndex];
            radixSelected = true;
        }
    }
    if (!routerItemPtr) [[unlikely]]
    {
        return {RouteResult::NotFound, nullptr};
    }
    HttpControllerRouterItem &routerItem = *routerItemPtr;
    assert(Invalid > req->method());
    req->setMatchedPathPattern(routerItem.pathPattern_);
    auto &binder = routerItem.binders_[req->method()];
    if (!binder) [[unlikely]]
    {
        return {RouteResult::MethodNotAllowed, nullptr};
    }
    std::vector<std::string_view> paramViews;
    bool radixParamsDone = false;
    if (radixSelected && radixWinnerRoute >= 0)
    {
        const RadixRoute &routeRec =
            *radixRoutes_[static_cast<size_t>(radixWinnerRoute)];
        size_t paramCount = 0;
        for (const auto &tok : routeRec.tokens_)
        {
            if (tok.isParam)
                ++paramCount;
        }
        std::vector<std::string_view> captures(paramCount);
        struct RadixCaptureMatcher
        {
            const RadixRoute *route{nullptr};
            std::string_view path;
            std::vector<std::string_view> *captures{nullptr};
            uint64_t steps{0};
            enum : uint64_t
            {
                stepBudget = 100000
            };

            bool matchFrom(size_t tokIdx, size_t pos, size_t paramOrd)
            {
                if (++steps > stepBudget)
                    return false;
                if (tokIdx >= route->tokens_.size())
                    return pos == path.size();
                const RadixToken &tok = route->tokens_[tokIdx];
                if (!tok.isParam)
                {
                    return radixLiteralMatches(tok.text, path, pos) &&
                           matchFrom(tokIdx + 1,
                                     pos + tok.text.size(),
                                     paramOrd);
                }
                size_t maxRun = 0;
                while (pos + maxRun < path.size() && path[pos + maxRun] != '/')
                    ++maxRun;
                const RadixToken *nextLiteral = nullptr;
                if (tokIdx + 1 < route->tokens_.size() &&
                    !route->tokens_[tokIdx + 1].isParam)
                    nextLiteral = &route->tokens_[tokIdx + 1];
                for (size_t split = maxRun + 1; split-- > 0;)
                {
                    if (nextLiteral &&
                        !radixLiteralMatches(nextLiteral->text,
                                             path,
                                             pos + split))
                        continue;
                    (*captures)[paramOrd] =
                        std::string_view(path.data() + pos, split);
                    if (matchFrom(tokIdx + 1, pos + split, paramOrd + 1))
                        return true;
                    if (steps > stepBudget)
                        return false;
                }
                return false;
            }
        };
        RadixCaptureMatcher matcher;
        matcher.route = &routeRec;
        matcher.path = path;
        matcher.captures = &captures;
        if (matcher.matchFrom(0, 0, 0))
        {
            for (size_t c = 0; c < captures.size(); ++c)
            {
                size_t place = c + 1;
                if (c < binder->parameterPlaces_.size())
                    place = binder->parameterPlaces_[c];
                if (place > paramViews.size())
                    paramViews.resize(place);
                paramViews[place - 1] = captures[c];
            }
            radixParamsDone = true;
        }
        else
        {
            std::regex_match(path, result, routerItem.regex_);
        }
    }
    if (!radixParamsDone)
        for (size_t j = 1; j < result.size(); ++j)
    {
        if (!result[j].matched)
            continue;
        size_t place = j;
        if (j <= binder->parameterPlaces_.size())
        {
            place = binder->parameterPlaces_[j - 1];
        }
        if (place > paramViews.size())
            paramViews.resize(place);
        paramViews[place - 1] =
            std::string_view(&*result[j].first,
                             static_cast<size_t>(result[j].length()));
        LOG_TRACE << "place=" << place << " para:" << paramViews[place - 1];
    }

    if (!binder->queryParametersPlaces_.empty())
    {
        auto &queryPara = req->getParameters();
        for (const auto &paraPlace : binder->queryParametersPlaces_)
        {
            auto place = paraPlace.second;
            if (place > paramViews.size())
                paramViews.resize(place);
            auto iter = queryPara.find(paraPlace.first);
            if (iter != queryPara.end())
            {
                paramViews[place - 1] = std::string_view(iter->second);
            }
            else
            {
                paramViews[place - 1] = std::string_view{};
            }
        }
    }
    req->setRoutingParameterViews(std::move(paramViews));
    return {RouteResult::Success, binder};
}

RouteResult HttpControllersRouter::routeWs(const HttpRequestImplPtr &req)
{
    const auto wsKey = req->findHeaderView("sec-websocket-key");
    if (!wsKey.empty())
    {
        const std::string &path = req->path();
        RouteResult routeResult{RouteResult::NotFound, nullptr};
        const auto checkWsMap = [&](const std::string &key) {
            auto iter = wsCtrlMap_.find(key);
            if (iter == wsCtrlMap_.end())
                return false;
            auto &ctrlInfo = iter->second;
            auto &binder = ctrlInfo.binders_[req->method()];
            if (binder && !binder->isHandlerReady()) [[unlikely]]
            {
                // See checkSimpleMap in route(): not-ready entries are
                // treated as absent.
                return false;
            }
            req->setMatchedPathPattern(iter->first);
            if (!binder) [[unlikely]]
            {
                routeResult = {RouteResult::MethodNotAllowed, nullptr};
            }
            else
            {
                routeResult = {RouteResult::Success, binder};
            }
            return true;
        };
        if (!wsCtrlMap_.empty() && checkWsMap(path))
            return routeResult;
        if (std::any_of(path.begin(), path.end(), [](unsigned char c) {
                return c != tolower(c);
            }))
        {
            std::string loweredPath(path.size(), '\0');
            std::transform(path.begin(),
                           path.end(),
                           loweredPath.begin(),
                           [](unsigned char c) { return tolower(c); });
            if (!wsCtrlMap_.empty() && checkWsMap(loweredPath))
                return routeResult;
        }
        {
            for (auto &ctrlInfo : wsCtrlVector_)
            {
                // The WS regexes are compiled icase (and the wsCtrlMap_
                // lookups are case-insensitive), so the literal-prefix
                // gate must ignore case too: a case-sensitive gate
                // rejects lowercase request paths before the icase
                // regex ever runs (mirrors route(), which passes true).
                if (ctrlInfo.literalPrefixReady_ &&
                    !ctrlInfo.literalPrefix_.empty() &&
                    !literalPrefixMatches(ctrlInfo.literalPrefix_,
                                          path,
                                          true))
                    continue;
                auto const &wsCtrlRegex = ctrlInfo.regex_;
                std::smatch result;
                if (std::regex_match(path, result, wsCtrlRegex))
                {
                    auto &binder = ctrlInfo.binders_[req->method()];
                    if (binder && !binder->isHandlerReady()) [[unlikely]]
                    {
                        // Controller class not found: keep scanning
                        // (the entry is treated as absent).
                        continue;
                    }
                    req->setMatchedPathPattern(ctrlInfo.pathPattern_);
                    if (!binder) [[unlikely]]
                    {
                        return {RouteResult::MethodNotAllowed, nullptr};
                    }
                    return {RouteResult::Success, binder};
                }
            }
        }
    }
    return {RouteResult::NotFound, nullptr};
}

size_t HttpControllersRouter::addRegexCtrlBinder(
    const std::shared_ptr<HttpControllerBinder> &binderPtr,
    const std::string &pathPattern,
    const std::string &pathParameterPattern,
    const std::vector<HttpMethod> &methods)
{
    auto existRouter = std::find_if(ctrlVector_.begin(),
                                    ctrlVector_.end(),
                                    [&pathParameterPattern](const auto &item) {
                                        return item.pathParameterPattern_ ==
                                               pathParameterPattern;
                                    });
    size_t index;
    if (existRouter == ctrlVector_.end())
    {
        struct HttpControllerRouterItem router;
        router.pathParameterPattern_ = pathParameterPattern;
        router.pathPattern_ = pathPattern;
        ctrlVector_.push_back(std::move(router));
        index = ctrlVector_.size() - 1;
    }
    else
    {
        index = static_cast<size_t>(existRouter - ctrlVector_.begin());
    }

    addCtrlBinderToRouterItem(binderPtr, ctrlVector_[index], methods);
    return index;
}
