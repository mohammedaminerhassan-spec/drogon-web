#pragma once

#include <ultrantor/http/HttpParser.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ultrantor
{
namespace http
{

class HttpResponseWriter;

class RadixRouter
{
  public:
    using Handler =
        std::function<void(const HttpRequestView &, HttpResponseWriter &)>;

    static constexpr std::size_t kMaxParams = 16;

    struct RouteParam
    {
        std::string_view key;
        std::string_view value;
    };

    struct MatchResult
    {
        const Handler *handler{nullptr};
        std::array<RouteParam, kMaxParams> params{};
        std::size_t paramCount{0};

        std::string_view param(std::string_view name) const noexcept
        {
            for (std::size_t i = 0; i < paramCount; ++i)
            {
                if (params[i].key == name)
                    return params[i].value;
            }
            return {};
        }
    };

    void addRoute(HttpMethod method, std::string_view path, Handler handler)
    {
        const std::size_t mIdx = methodIndex(method);
        if (mIdx >= kNumMethods)
            return;
        hasRoutes_ = true;

        if (path.find(':') == std::string_view::npos &&
            path.find('*') == std::string_view::npos)
        {
            auto &vec = staticRoutes_[mIdx];
            auto it = std::lower_bound(
                vec.begin(), vec.end(), path,
                [](const StaticRoute &r, std::string_view p) {
                    return r.path < p;
                });
            if (it != vec.end() && it->path == path)
            {
                it->handler = std::move(handler);
            }
            else
            {
                vec.insert(it, StaticRoute{std::string{path}, std::move(handler)});
            }
            return;
        }

        if (!roots_[mIdx])
            roots_[mIdx] = std::make_unique<Node>();
        insertRadix(roots_[mIdx].get(), path, std::move(handler));
    }

    bool hasRoutes() const noexcept
    {
        return hasRoutes_;
    }

    bool match(HttpMethod method,
               std::string_view path,
               MatchResult &out) const noexcept
    {
        out.handler = nullptr;
        out.paramCount = 0;
        const std::size_t mIdx = methodIndex(method);
        if (mIdx >= kNumMethods)
            return false;

        const auto &sVec = staticRoutes_[mIdx];
        if (!sVec.empty())
        {
            if (sVec.size() <= 8)
            {
                for (const auto &r : sVec)
                {
                    if (r.path == path)
                    {
                        out.handler = &r.handler;
                        return true;
                    }
                }
            }
            else
            {
                const auto it = std::lower_bound(
                    sVec.begin(), sVec.end(), path,
                    [](const StaticRoute &r, std::string_view p) {
                        return r.path < p;
                    });
                if (it != sVec.end() && it->path == path)
                {
                    out.handler = &it->handler;
                    return true;
                }
            }
        }

        if (!roots_[mIdx])
            return false;
        return matchRadix(roots_[mIdx].get(), path, out);
    }

  private:
    static constexpr std::size_t kNumMethods = 9;

    static std::size_t methodIndex(HttpMethod m) noexcept
    {
        const auto idx = static_cast<std::size_t>(m);
        return idx < kNumMethods ? idx : kNumMethods;
    }

    struct StaticRoute
    {
        std::string path;
        Handler handler;
    };

    struct Node
    {
        std::string segment;
        bool isParam{false};
        bool isWildcard{false};
        std::string paramName;
        std::vector<std::unique_ptr<Node>> staticChildren;
        std::unique_ptr<Node> paramChild;
        std::unique_ptr<Node> wildcardChild;
        Handler handler;
        bool hasHandler{false};
    };

    // Comparator keeping Node::staticChildren sorted by segment for
    // binary-search matching (insertion preserves uniqueness).
    static bool childSegmentLess(const std::unique_ptr<Node> &child,
                                 std::string_view seg) noexcept
    {
        return child->segment < seg;
    }

    static std::string_view nextSegment(std::string_view &path) noexcept
    {
        while (!path.empty() && path.front() == '/')
            path.remove_prefix(1);
        if (path.empty())
            return {};
        const std::size_t slash = path.find('/');
        if (slash == std::string_view::npos)
        {
            const auto seg = path;
            path = {};
            return seg;
        }
        const auto seg = path.substr(0, slash);
        path.remove_prefix(slash + 1);
        return seg;
    }

    static void insertRadix(Node *root,
                            std::string_view path,
                            Handler handler)
    {
        Node *cur = root;
        std::string_view rest = path;
        while (true)
        {
            const std::string_view seg = nextSegment(rest);
            if (seg.empty())
                break;

            if (seg.front() == '*')
            {
                if (!cur->wildcardChild)
                {
                    cur->wildcardChild = std::make_unique<Node>();
                    cur->wildcardChild->isWildcard = true;
                    cur->wildcardChild->paramName =
                        seg.size() > 1 ? std::string{seg.substr(1)}
                                       : std::string{"*"};
                }
                cur = cur->wildcardChild.get();
                break;
            }
            if (seg.front() == ':')
            {
                if (!cur->paramChild)
                {
                    cur->paramChild = std::make_unique<Node>();
                    cur->paramChild->isParam = true;
                    cur->paramChild->paramName = std::string{seg.substr(1)};
                }
                cur = cur->paramChild.get();
                continue;
            }

            // staticChildren is kept sorted by segment so matching can
            // binary-search instead of scanning every sibling linearly.
            Node *next = nullptr;
            auto it = std::lower_bound(cur->staticChildren.begin(),
                                       cur->staticChildren.end(),
                                       seg,
                                       childSegmentLess);
            if (it != cur->staticChildren.end() && (*it)->segment == seg)
            {
                next = it->get();
            }
            else
            {
                auto child = std::make_unique<Node>();
                child->segment = std::string{seg};
                next = child.get();
                cur->staticChildren.insert(it, std::move(child));
            }
            cur = next;
        }
        cur->handler = std::move(handler);
        cur->hasHandler = true;
    }

    static bool matchRadix(const Node *node,
                           std::string_view rest,
                           MatchResult &out) noexcept
    {
        while (!rest.empty() && rest.front() == '/')
            rest.remove_prefix(1);

        if (rest.empty())
        {
            if (node->hasHandler)
            {
                out.handler = &node->handler;
                return true;
            }
            return false;
        }

        const std::size_t slash = rest.find('/');
        const std::string_view seg =
            slash == std::string_view::npos ? rest : rest.substr(0, slash);
        const std::string_view nextRest =
            slash == std::string_view::npos ? std::string_view{}
                                            : rest.substr(slash + 1);

        // staticChildren is sorted by segment (see insertRadix).
        auto staticIt = std::lower_bound(node->staticChildren.begin(),
                                         node->staticChildren.end(),
                                         seg,
                                         childSegmentLess);
        if (staticIt != node->staticChildren.end() &&
            (*staticIt)->segment == seg)
        {
            if (matchRadix(staticIt->get(), nextRest, out))
                return true;
        }

        if (node->paramChild)
        {
            const std::size_t savedCount = out.paramCount;
            if (out.paramCount < kMaxParams)
            {
                out.params[out.paramCount++] =
                    RouteParam{node->paramChild->paramName, seg};
            }
            if (matchRadix(node->paramChild.get(), nextRest, out))
                return true;
            out.paramCount = savedCount;
        }

        if (node->wildcardChild && node->wildcardChild->hasHandler)
        {
            if (out.paramCount < kMaxParams)
            {
                out.params[out.paramCount++] =
                    RouteParam{node->wildcardChild->paramName, rest};
            }
            out.handler = &node->wildcardChild->handler;
            return true;
        }

        return false;
    }

    std::array<std::vector<StaticRoute>, kNumMethods> staticRoutes_{};
    std::array<std::unique_ptr<Node>, kNumMethods> roots_{};
    bool hasRoutes_{false};
};

}
}
