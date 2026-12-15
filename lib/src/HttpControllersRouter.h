#pragma once

#include "impl_forwards.h"
#include "ControllerBinderBase.h"
#include <ultrantor/utils/NonCopyable.h>
#include <cstdint>
#include <deque>
#include <memory>
#include <regex>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_map>

namespace drogon
{
class HttpControllerBinder;
class HttpSimpleControllerBinder;
struct WebsocketControllerBinder;

class HttpControllersRouter : public ultrantor::NonCopyable
{
  public:
    static HttpControllersRouter &instance()
    {
        static HttpControllersRouter inst;
        return inst;
    }

    void init(const std::vector<ultrantor::EventLoop *> &ioLoops);
    void reset();

    void registerHttpSimpleController(
        const std::string &pathName,
        const std::string &ctrlName,
        const std::vector<internal::HttpConstraint> &constraints);
    void registerWebSocketController(
        const std::string &pathName,
        const std::string &ctrlName,
        const std::vector<internal::HttpConstraint> &constraints);
    void registerWebSocketControllerRegex(
        const std::string &regExp,
        const std::string &ctrlName,
        const std::vector<internal::HttpConstraint> &constraints);
    void addHttpPath(const std::string &path,
                     const internal::HttpBinderBasePtr &binder,
                     const std::vector<HttpMethod> &validMethods,
                     const std::vector<std::string> &middlewareNames,
                     const std::string &handlerName = "");
    void addHttpRegex(const std::string &regExp,
                      const internal::HttpBinderBasePtr &binder,
                      const std::vector<HttpMethod> &validMethods,
                      const std::vector<std::string> &middlewareNames,
                      const std::string &handlerName = "");
    RouteResult route(const HttpRequestImplPtr &req);
    RouteResult routeWs(const HttpRequestImplPtr &req);
    std::vector<HttpHandlerInfo> getHandlersInfo() const;

  private:
    size_t addRegexCtrlBinder(
        const std::shared_ptr<HttpControllerBinder> &binderPtr,
        const std::string &pathPattern,
        const std::string &pathParameterPattern,
        const std::vector<HttpMethod> &methods);
    bool radixRegisterRoute(size_t ctrlIndex, const std::string &originPath);
    bool radixLookup(std::string_view path,
                     HttpMethod method,
                     size_t &winnerCtrlIndex,
                     int32_t &winnerRouteIndex);

    struct SimpleControllerRouterItem
    {
        std::shared_ptr<HttpSimpleControllerBinder> binders_[Invalid]{nullptr};
    };

    struct HttpControllerRouterItem
    {
        std::string pathParameterPattern_;
        std::string pathPattern_;
        std::regex regex_;
        std::shared_ptr<HttpControllerBinder> binders_[Invalid]{nullptr};
        bool inRadix_{false};
        // Mandatory literal prefix of pathParameterPattern_ (empty
        // when no safe prefix exists); computed at init time.
        std::string literalPrefix_;
        bool literalPrefixReady_{false};
    };

    struct WebSocketControllerRouterItem
    {
        std::shared_ptr<WebsocketControllerBinder> binders_[Invalid]{nullptr};
    };

    struct RegExWebSocketControllerRouterItem
    {
        std::string pathPattern_;
        std::regex regex_;
        std::shared_ptr<WebsocketControllerBinder> binders_[Invalid]{nullptr};
        std::string literalPrefix_;
        bool literalPrefixReady_{false};
    };
    struct StaticCtrlSlot
    {
        std::string key_;
        HttpControllerRouterItem item_;
        bool occupied_{false};
    };
    std::vector<StaticCtrlSlot> staticCtrlSlots_;
    size_t staticCtrlCount_{0};

    HttpControllerRouterItem *findStaticCtrl(std::string_view key);
    HttpControllerRouterItem &insertStaticCtrl(
        const std::string &key,
        HttpControllerRouterItem &&item);
    struct RadixToken
    {
        bool isParam{false};
        std::string_view text;
    };
    struct RadixRoute
    {
        std::string templateText_;
        std::vector<RadixToken> tokens_;
        size_t ctrlIndex_{0};
    };
    struct RadixNode
    {
        std::string edge_;
        int32_t paramChild_{-1};
        std::vector<int32_t> literalChildren_;
        int32_t terminalRoute_{-1};
    };
    std::deque<RadixNode> radixNodes_;
    std::vector<std::unique_ptr<RadixRoute>> radixRoutes_;

    std::unordered_map<std::string, SimpleControllerRouterItem> simpleCtrlMap_;
    std::vector<HttpControllerRouterItem> ctrlVector_;
    std::unordered_map<std::string, WebSocketControllerRouterItem> wsCtrlMap_;
    std::vector<RegExWebSocketControllerRouterItem> wsCtrlVector_;
};
}
