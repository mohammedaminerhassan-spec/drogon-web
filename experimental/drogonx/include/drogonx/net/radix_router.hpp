#pragma once
#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

namespace drogonx::net {
using RouteHandler = void (*)(void *) noexcept;
struct RouteMatch {
    RouteHandler handler{nullptr};
    void *context{nullptr};
    [[nodiscard]] explicit operator bool() const noexcept { return handler != nullptr; }
};

// Character trie for exact method + path routing. Registration allocates;
// lookup is allocation-free and does not mutate the router.
class RadixRouter final {
    struct Node {
        struct Edge { char label; std::unique_ptr<Node> child; };
        std::vector<Edge> edges;
        RouteHandler handler{nullptr};
        void *context{nullptr};
    };
public:
    RadixRouter() = default;
    RadixRouter(const RadixRouter &) = delete;
    RadixRouter &operator=(const RadixRouter &) = delete;

    [[nodiscard]] bool add(std::string_view method, std::string_view path,
        RouteHandler handler, void *context = nullptr) {
        if (method.empty() || path.empty() || path.front() != '/' ||
            handler == nullptr || has_control(method) || has_control(path)) return false;
        Node *node = &root_;
        for (const char c : method) node = child(*node, c);
        node = child(*node, static_cast<char>(0));
        for (const char c : path) node = child(*node, c);
        if (node->handler != nullptr) return false;
        node->handler = handler;
        node->context = context;
        ++route_count_;
        return true;
    }

    [[nodiscard]] RouteMatch find(std::string_view method,
                                  std::string_view path) const noexcept {
        const Node *node = &root_;
        for (const char c : method) {
            node = find_child(*node, c);
            if (node == nullptr) return {};
        }
        node = find_child(*node, static_cast<char>(0));
        if (node == nullptr) return {};
        for (const char c : path) {
            node = find_child(*node, c);
            if (node == nullptr) return {};
        }
        return {node->handler, node->context};
    }

    [[nodiscard]] std::size_t route_count() const noexcept { return route_count_; }

private:
    [[nodiscard]] static bool has_control(std::string_view value) noexcept {
        for (const unsigned char c : value) if (c <= 0x20 || c == 0x7f) return true;
        return false;
    }
    [[nodiscard]] static Node *child(Node &node, char label) {
        for (auto &edge : node.edges) if (edge.label == label) return edge.child.get();
        node.edges.push_back({label, std::make_unique<Node>()});
        return node.edges.back().child.get();
    }
    [[nodiscard]] static const Node *find_child(const Node &node, char label) noexcept {
        for (const auto &edge : node.edges) if (edge.label == label) return edge.child.get();
        return nullptr;
    }
    Node root_;
    std::size_t route_count_{0};
};
} // namespace drogonx::net
