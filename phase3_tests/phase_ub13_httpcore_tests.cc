// phase_ub13_httpcore_tests.cc — standalone suite for the HTTP-core
// hardening fixes from the completed audit (findings 1, 2, 3, 4, 8,
// 9, 12, 13, 14, 15, 16, 19).
//
// Covers (deterministic, loopback, short timeouts):
//  - finding 1:  pipelined null-response no longer stalls the
//                connection (slot completed with a synthesized 500);
//  - finding 2:  binder handlers stay exactly-once after the
//                binder-level guard removal (downstream pack guard),
//                including a handler that answers twice;
//  - finding 3:  WS regex routes with uppercase pattern text match
//                lowercase request paths (icase regex + icase prefix
//                gate);
//  - finding 4:  the raw Cookie header is visible to
//                getHeader("cookie")/headers();
//  - finding 8:  renderToBuffer() cached path honors the
//                contentLengthIsAllowed() gate (204/1xx);
//  - finding 9:  a 204 answering Connection: close is server-side
//                shut down (client observes EOF);
//  - finding 12: HTTP/1.0 WS upgrade gets an HTTP/1.0 101 status
//                line (applyConnectionDecision on the WS path);
//  - finding 13: Sec-WebSocket-Version must be 13; Origin allowlist
//                enforcement;
//  - finding 14: Idempotency keys of unauthenticated callers from
//                different remote addresses do not cross-replay;
//  - finding 15: absolute-form request targets are cross-checked
//                against Host (mismatch -> 400, match -> served);
//  - finding 16: leading-zero Content-Length is rejected (400);
//  - finding 19: invalid WebSocket close codes are not echoed (the
//                connection is closed), valid ones still are.
//
// Raw-socket protocol tests are POSIX-only (CI runs Linux); on other
// platforms the suite degrades to the portable unit sections.

#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>
#include <drogon/HttpMiddleware.h>
#include <drogon/HttpFilter.h>
#include <drogon/JsonValue.h>
#include <drogon/WebSocketController.h>
#include <drogon/plugins/IdempotencyFilter.h>
#include <drogon/utils/HttpConstraint.h>
#include "../lib/src/HttpResponseImpl.h"
#include "../lib/src/HttpRequestImpl.h"
#include "../lib/src/MiddlewaresFunction.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace
{

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                            \
    do                                                                         \
    {                                                                          \
        ++g_checks;                                                            \
        if (!(cond))                                                           \
        {                                                                      \
            ++g_failures;                                                      \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": "        \
                      << #cond << std::endl;                                   \
        }                                                                      \
    } while (false)

using drogon::HttpResponse;
using drogon::HttpResponsePtr;

constexpr uint16_t kPort = 18130;
constexpr const char *kHost = "127.0.0.1";

// ---------------------------------------------------------------------------
// Portable unit section (finding 8): renderToBuffer() cached/expired>=0
// path must honor contentLengthIsAllowed() like the buffer overload.
// ---------------------------------------------------------------------------

void renderToBufferGateTests()
{
    using drogon::HttpResponseImpl;

    // 204 with a body on the cached (expired>=0) path: no body bytes.
    {
        auto resp = std::make_shared<HttpResponseImpl>(
            drogon::k204NoContent, drogon::CT_NONE);
        resp->setBody("SHOULD-NOT-APPEAR");
        resp->setExpiredTime(0);
        auto buf = resp->renderToBuffer();
        const std::string rendered(buf->peek(), buf->readableBytes());
        CHECK(rendered.find("SHOULD-NOT-APPEAR") == std::string::npos);
        CHECK(rendered.find("204") != std::string::npos);
    }
    // 1xx with a body on the cached path: no body bytes.
    {
        auto resp = std::make_shared<HttpResponseImpl>(
            drogon::k100Continue, drogon::CT_NONE);
        resp->setBody("SHOULD-NOT-APPEAR");
        resp->setExpiredTime(0);
        auto buf = resp->renderToBuffer();
        const std::string rendered(buf->peek(), buf->readableBytes());
        CHECK(rendered.find("SHOULD-NOT-APPEAR") == std::string::npos);
    }
    // 200 control: the body IS emitted on the cached path.
    {
        auto resp = std::make_shared<HttpResponseImpl>(
            drogon::k200OK, drogon::CT_TEXT_PLAIN);
        resp->setBody("BODY-OK");
        resp->setExpiredTime(0);
        auto buf = resp->renderToBuffer();
        const std::string rendered(buf->peek(), buf->readableBytes());
        CHECK(rendered.find("BODY-OK") != std::string::npos);
    }
    // Buffer-overload parity for 204 (expired<0): no body bytes.
    {
        HttpResponseImpl resp(drogon::k204NoContent, drogon::CT_NONE);
        resp.setBody("SHOULD-NOT-APPEAR");
        ultrantor::MsgBuffer out;
        resp.renderToBuffer(out);
        const std::string rendered(out.peek(), out.readableBytes());
        CHECK(rendered.find("SHOULD-NOT-APPEAR") == std::string::npos);
    }
    std::cout << "[ub13] renderToBuffer content-length gate: done"
              << std::endl;
}

// ---------------------------------------------------------------------------
// Portable unit section: the filter chain (doFilters / doFilterChains)
// keeps its exactly-once and exception semantics after the chain-state
// consolidation. Also covers the custom-status-message ownership fix
// (setCustomStatusCode with a transient buffer).
// ---------------------------------------------------------------------------

void customStatusMessageOwnershipTest()
{
    using drogon::HttpResponseImpl;
    auto resp = std::make_shared<HttpResponseImpl>(
        drogon::k200OK, drogon::CT_TEXT_PLAIN);
    {
        // Transient buffer: the response must own the message copy,
        // not view it (the view would dangle by render time).
        std::string transient = "Custom Gone";
        // Public 2-arg wrapper on HttpResponse: the 3-arg virtual on
        // HttpResponseImpl is private and hides it in unqualified
        // lookup. The qualified call routes through virtual dispatch
        // to the impl override whose message-ownership fix this test
        // verifies (transient buffer must not dangle by render time).
        resp->HttpResponse::setCustomStatusCode(
            499, std::string_view{transient.data(), transient.size()});
    }
    auto buf = resp->renderToBuffer();
    const std::string rendered(buf->peek(), buf->readableBytes());
    CHECK(rendered.find("499 Custom Gone") != std::string::npos);
    std::cout << "[ub13] custom status message ownership: done" << std::endl;
}

struct Ub13TagFilter : drogon::HttpFilterBase
{
    void doFilter(const drogon::HttpRequestPtr &,
                  std::function<void(const drogon::HttpResponsePtr &)> &&fcb,
                  drogon::FilterChainCallback &&) override
    {
        auto resp = drogon::HttpResponse::newHttpResponse(
            drogon::k200OK, drogon::CT_TEXT_PLAIN);
        resp->setBody("tagged");
        fcb(resp);
    }
};

struct Ub13PassFilter : drogon::HttpFilterBase
{
    void doFilter(const drogon::HttpRequestPtr &,
                  std::function<void(const drogon::HttpResponsePtr &)> &&,
                  drogon::FilterChainCallback &&fccb) override
    {
        fccb();
    }
};

struct Ub13ThrowFilter : drogon::HttpFilterBase
{
    void doFilter(const drogon::HttpRequestPtr &,
                  std::function<void(const drogon::HttpResponsePtr &)> &&,
                  drogon::FilterChainCallback &&) override
    {
        throw std::runtime_error("ub13 filter boom");
    }
};

struct Ub13AnswerThenThrowFilter : drogon::HttpFilterBase
{
    void doFilter(const drogon::HttpRequestPtr &,
                  std::function<void(const drogon::HttpResponsePtr &)> &&fcb,
                  drogon::FilterChainCallback &&) override
    {
        auto resp = drogon::HttpResponse::newHttpResponse(
            drogon::k200OK, drogon::CT_TEXT_PLAIN);
        resp->setBody("tagged");
        fcb(resp);
        throw std::runtime_error("ub13 filter boom after answer");
    }
};

void filterChainTests()
{
    auto req = std::static_pointer_cast<drogon::HttpRequestImpl>(
        drogon::HttpRequest::newHttpRequest());
    using drogon::middlewares_function::doFilters;

    // 1. An answering filter delivers its response.
    {
        std::vector<std::shared_ptr<drogon::HttpFilterBase>> filters;
        filters.push_back(std::make_shared<Ub13TagFilter>());
        int calls = 0;
        std::string body;
        doFilters(filters,
                  req,
                  [&calls, &body](const drogon::HttpResponsePtr &resp) {
                      ++calls;
                      if (resp)
                          body = std::string(resp->getBody());
                  });
        CHECK(calls == 1);
        CHECK(body == "tagged");
    }
    // 2. A pass filter chains to the next filter.
    {
        std::vector<std::shared_ptr<drogon::HttpFilterBase>> filters;
        filters.push_back(std::make_shared<Ub13PassFilter>());
        filters.push_back(std::make_shared<Ub13TagFilter>());
        int calls = 0;
        std::string body;
        doFilters(filters,
                  req,
                  [&calls, &body](const drogon::HttpResponsePtr &resp) {
                      ++calls;
                      if (resp)
                          body = std::string(resp->getBody());
                  });
        CHECK(calls == 1);
        CHECK(body == "tagged");
    }
    // 3. Chain exhaustion delivers nullptr (continue to routing).
    {
        std::vector<std::shared_ptr<drogon::HttpFilterBase>> filters;
        filters.push_back(std::make_shared<Ub13PassFilter>());
        filters.push_back(std::make_shared<Ub13PassFilter>());
        int calls = 0;
        bool sawNull = false;
        doFilters(filters,
                  req,
                  [&calls, &sawNull](const drogon::HttpResponsePtr &resp) {
                      ++calls;
                      sawNull = (resp == nullptr);
                  });
        CHECK(calls == 1);
        CHECK(sawNull);
    }
    // 4. A throwing filter is isolated into a 500.
    {
        std::vector<std::shared_ptr<drogon::HttpFilterBase>> filters;
        filters.push_back(std::make_shared<Ub13ThrowFilter>());
        filters.push_back(std::make_shared<Ub13TagFilter>());
        int calls = 0;
        int status = 0;
        doFilters(filters,
                  req,
                  [&calls, &status](const drogon::HttpResponsePtr &resp) {
                      ++calls;
                      if (resp)
                          status = static_cast<int>(resp->statusCode());
                  });
        CHECK(calls == 1);
        CHECK(status == 500);
    }
    // 5. Exactly-once: a filter that answers and then throws must not
    //    deliver a second (exception) response.
    {
        std::vector<std::shared_ptr<drogon::HttpFilterBase>> filters;
        filters.push_back(std::make_shared<Ub13AnswerThenThrowFilter>());
        int calls = 0;
        std::string body;
        doFilters(filters,
                  req,
                  [&calls, &body](const drogon::HttpResponsePtr &resp) {
                      ++calls;
                      if (resp)
                          body = std::string(resp->getBody());
                  });
        CHECK(calls == 1);
        CHECK(body == "tagged");
    }
    std::cout << "[ub13] filter chain exactly-once/exception: done"
              << std::endl;
}

// ---------------------------------------------------------------------------
// Raw-socket client (POSIX).
// ---------------------------------------------------------------------------

#ifndef _WIN32

struct ParsedResponse
{
    int status{0};
    std::string statusLine;
    std::vector<std::pair<std::string, std::string>> headers;  // names lowered
    std::string body;

    const std::string *header(const std::string &lowerName) const
    {
        for (const auto &kv : headers)
        {
            if (kv.first == lowerName)
                return &kv.second;
        }
        return nullptr;
    }
};

class RawClient
{
  public:
    RawClient() = default;
    ~RawClient()
    {
        close();
    }
    RawClient(const RawClient &) = delete;
    RawClient &operator=(const RawClient &) = delete;

    // Connect with retry: the listener may not be up yet when the
    // test starts (the app's startListening is queued on the main
    // loop).
    bool connect(const std::string &host,
                 uint16_t port,
                 double overallTimeoutSeconds = 5.0,
                 const std::string &bindIp = "")
    {
        const auto deadline =
            std::chrono::steady_clock::now() +
            std::chrono::milliseconds(
                static_cast<long>(overallTimeoutSeconds * 1000));
        while (std::chrono::steady_clock::now() < deadline)
        {
            fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
            if (fd_ < 0)
                return false;
            if (!bindIp.empty())
            {
                // Pin the source address: on loopback the kernel would
                // otherwise pick 127.0.0.1 as the source for every
                // 127.x destination, making distinct "remote" callers
                // indistinguishable to the server (see the idempotency
                // scope-separation test).
                sockaddr_in bindAddr{};
                bindAddr.sin_family = AF_INET;
                bindAddr.sin_port = 0;
                bindAddr.sin_addr.s_addr = inet_addr(bindIp.c_str());
                if (::bind(fd_,
                           reinterpret_cast<sockaddr *>(&bindAddr),
                           sizeof(bindAddr)) != 0)
                {
                    close();
                    return false;
                }
            }
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(port);
            addr.sin_addr.s_addr = inet_addr(host.c_str());
            if (::connect(fd_,
                          reinterpret_cast<sockaddr *>(&addr),
                          sizeof(addr)) ==
                0)
            {
                return true;
            }
            close();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return false;
    }

    bool sendAll(const std::string &data)
    {
        size_t sent = 0;
        while (sent < data.size())
        {
            const ssize_t n =
                ::send(fd_, data.data() + sent, data.size() - sent, 0);
            if (n <= 0)
                return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    // Read one HTTP response (status line + headers + content-length
    // body). False on timeout/EOF-before-complete.
    bool readResponse(ParsedResponse &out, double timeoutSeconds)
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(static_cast<long>(
                                  timeoutSeconds * 1000));
        size_t headerEnd = std::string::npos;
        while ((headerEnd = buf_.find("\r\n\r\n")) == std::string::npos)
        {
            if (!recvChunk(deadline))
                return false;
        }
        const std::string_view head(buf_.data(), headerEnd);
        const auto firstLineEnd = head.find('\n');
        if (firstLineEnd == std::string_view::npos)
            return false;
        out.statusLine.assign(head.substr(0, firstLineEnd));
        // "HTTP/1.x NNN reason"
        const auto sp1 = out.statusLine.find(' ');
        const auto sp2 =
            sp1 == std::string::npos
                ? std::string::npos
                : out.statusLine.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos)
            return false;
        out.status = std::atoi(
            out.statusLine.substr(sp1 + 1, sp2 - sp1 - 1).c_str());
        size_t pos = firstLineEnd + 1;
        while (pos < headerEnd)
        {
            const auto lineEnd = head.find("\r\n", pos);
            const size_t end =
                lineEnd == std::string_view::npos ? headerEnd : lineEnd;
            const std::string_view line = head.substr(pos, end - pos);
            const auto colon = line.find(':');
            if (colon != std::string_view::npos && colon > 0)
            {
                std::string name(line.substr(0, colon));
                for (char &c : name)
                    c = static_cast<char>(
                        std::tolower(static_cast<unsigned char>(c)));
                std::string value(line.substr(colon + 1));
                size_t start = value.find_first_not_of(" \t");
                size_t stop = value.find_last_not_of(" \t");
                value = start == std::string::npos
                          ? std::string()
                          : value.substr(start, stop - start + 1);
                out.headers.emplace_back(std::move(name), std::move(value));
            }
            pos = end + 2;
        }
        size_t contentLength = 0;
        for (const auto &kv : out.headers)
        {
            if (kv.first == "content-length")
            {
                contentLength =
                    static_cast<size_t>(std::atol(kv.second.c_str()));
            }
        }
        const size_t needed = headerEnd + 4 + contentLength;
        while (buf_.size() < needed)
        {
            if (!recvChunk(deadline))
                return false;
        }
        out.body.assign(buf_, headerEnd + 4, contentLength);
        buf_.erase(0, needed);
        return true;
    }

    // Read raw bytes (WS frames etc.). Returns false on timeout.
    bool recvRaw(std::string &out, double timeoutSeconds)
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(static_cast<long>(
                                  timeoutSeconds * 1000));
        return recvChunk(deadline, &out);
    }

    // True when the server closes the connection within the timeout.
    bool waitForEof(double timeoutSeconds)
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(static_cast<long>(
                                  timeoutSeconds * 1000));
        while (true)
        {
            pollfd pfd{fd_, POLLIN, 0};
            const auto remaining = std::chrono::duration_cast<
                                       std::chrono::milliseconds>(
                                       deadline -
                                       std::chrono::steady_clock::now())
                                       .count();
            if (remaining <= 0)
                return false;
            const int pr = ::poll(&pfd, 1, static_cast<int>(remaining));
            if (pr <= 0)
                return false;
            char tmp[4096];
            const ssize_t n = ::recv(fd_, tmp, sizeof(tmp), 0);
            if (n == 0)
                return true;  // EOF
            if (n < 0)
                return false;
            // Data still pending: keep draining until EOF/timeout.
        }
    }

    void close()
    {
        if (fd_ >= 0)
        {
            ::close(fd_);
            fd_ = -1;
        }
    }

  private:
    bool recvChunk(const std::chrono::steady_clock::time_point &deadline,
                   std::string *extraOut = nullptr)
    {
        pollfd pfd{fd_, POLLIN, 0};
        const auto remaining = std::chrono::duration_cast<
                                   std::chrono::milliseconds>(
                                   deadline -
                                   std::chrono::steady_clock::now())
                                   .count();
        if (remaining <= 0)
            return false;
        const int pr = ::poll(&pfd, 1, static_cast<int>(remaining));
        if (pr <= 0)
            return false;
        char tmp[8192];
        const ssize_t n = ::recv(fd_, tmp, sizeof(tmp), 0);
        if (n <= 0)
            return false;
        if (extraOut != nullptr)
            extraOut->append(tmp, static_cast<size_t>(n));
        else
            buf_.append(tmp, static_cast<size_t>(n));
        return true;
    }

    int fd_{-1};
    std::string buf_;
};

// Client->server WS frame (masked, as RFC 6455 requires).
std::string makeMaskedWsFrame(uint8_t opcode,
                              const std::string &payload,
                              uint32_t mask)
{
    std::string frame;
    frame.push_back(static_cast<char>(0x80 | opcode));
    frame.push_back(static_cast<char>(0x80 | (payload.size() & 0x7F)));
    const char *m = reinterpret_cast<const char *>(&mask);
    frame.append(m, 4);
    for (size_t i = 0; i < payload.size(); ++i)
        frame.push_back(static_cast<char>(payload[i] ^ m[i % 4]));
    return frame;
}

std::string wsUpgradeRequest(const std::string &path,
                             const std::string &hostPort,
                             const std::string &version,
                             const std::string &origin)
{
    std::string req = "GET " + path + " HTTP/1.1\r\n";
    req += "Host: " + hostPort + "\r\n";
    req += "Upgrade: websocket\r\n";
    req += "Connection: Upgrade\r\n";
    req += "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n";
    if (!version.empty())
        req += "Sec-WebSocket-Version: " + version + "\r\n";
    if (!origin.empty())
        req += "Origin: " + origin + "\r\n";
    req += "\r\n";
    return req;
}

// ---------------------------------------------------------------------------
// Server-side state shared with handlers.
// ---------------------------------------------------------------------------

std::atomic<int> g_onceCount{0};
std::atomic<int> g_idemCount{0};

// WS controller with an UPPERCASE regex pattern: finding 3 requires
// lowercase request paths to match it.
class Ub13WsController
    : public drogon::WebSocketController<Ub13WsController>
{
  public:
    WS_PATH_LIST_BEGIN
        WS_ADD_PATH_VIA_REGEX("^/Ub13Ws/([^/]*)$");
    WS_PATH_LIST_END

    void handleNewMessage(const drogon::WebSocketConnectionPtr &,
                          std::string &&,
                          const drogon::WebSocketMessageType &) override
    {
    }
    void handleNewConnection(const drogon::HttpRequestPtr &,
                             const drogon::WebSocketConnectionPtr &) override
    {
    }
    void handleConnectionClosed(
        const drogon::WebSocketConnectionPtr &) override
    {
    }
};

void registerHandlers()
{
    using namespace drogon;

    // Finding 1: handler answering with a null response.
    app().registerHandler(
        "/ub13/null",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            cb(nullptr);
        },
        {Get});

    // Control handler for the pipelining test.
    app().registerHandler(
        "/ub13/ok",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto resp = HttpResponse::newHttpResponse(k200OK, CT_TEXT_PLAIN);
            resp->setBody("ok");
            cb(resp);
        },
        {Get});

    // Finding 2: exactly-once under load + double-answer handler.
    app().registerHandler(
        "/ub13/once",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            g_onceCount.fetch_add(1, std::memory_order_relaxed);
            auto resp = HttpResponse::newHttpResponse(k200OK, CT_TEXT_PLAIN);
            resp->setBody("once");
            cb(resp);
        },
        {Get});
    app().registerHandler(
        "/ub13/double",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto r1 = HttpResponse::newHttpResponse(k200OK, CT_TEXT_PLAIN);
            r1->setBody("first");
            cb(r1);
            auto r2 = HttpResponse::newHttpResponse(k200OK, CT_TEXT_PLAIN);
            r2->setBody("second");
            cb(r2);  // must be absorbed by the downstream exactly-once guard
        },
        {Get});

    // Finding 4: cookie header visibility.
    app().registerHandler(
        "/ub13/cookie",
        [](const HttpRequestPtr &req,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto resp = HttpResponse::newHttpResponse(k200OK, CT_TEXT_PLAIN);
            resp->setBody("hdr=[" + req->getHeader("cookie") +
                          "] sid=[" + req->getCookie("sid") + "]");
            cb(resp);
        },
        {Get});

    // Finding 16: body echo for Content-Length cases.
    app().registerHandler(
        "/ub13/echo",
        [](const HttpRequestPtr &req,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto resp = HttpResponse::newHttpResponse(k200OK, CT_TEXT_PLAIN);
            resp->setBody(std::string(req->getBody()));
            cb(resp);
        },
        {Post});

    // Finding 9: 204 answering Connection: close.
    app().registerHandler(
        "/ub13/204close",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto resp =
                HttpResponse::newHttpResponse(k204NoContent, CT_NONE);
            resp->setCloseConnection(true);
            cb(resp);
        },
        {Get});

    // Finding 10: a simple controller whose class does not exist must
    // make the route behave as absent (404) instead of crashing on a
    // null controller or racing an erase from the main loop.
    app().registerHttpSimpleController("/ub13/missing",
                                       "Ub13NoSuchController",
                                       {});

#if defined(__cpp_impl_coroutine)
    // Finding 14: idempotency scope separation between unauthenticated
    // callers from different remote addresses.
    {
        drogon::IdempotencyFilter::Config cfg;
        cfg.enabled = true;
        cfg.headerName = "Idempotency-Key";
        drogon::IdempotencyFilter::setConfig(std::move(cfg));
    }
    app().registerHandler(
        "/ub13/idem",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            const int n = g_idemCount.fetch_add(1, std::memory_order_relaxed) +
                         1;
            auto resp = HttpResponse::newHttpResponse(k200OK, CT_TEXT_PLAIN);
            resp->setBody("run-" + std::to_string(n));
            cb(resp);
        },
        {drogon::internal::HttpConstraint(
             drogon::IdempotencyFilter::classTypeName()),
         Post});
#endif
}

// ---------------------------------------------------------------------------
// Integration tests.
// ---------------------------------------------------------------------------

void testPipeliningNullResponse()
{
    // Finding 1: a null answer must not leave the pipelining slot
    // unresolved (head-of-line block). The first request gets the
    // synthesized 500; the second must still be served.
    RawClient client;
    CHECK(client.connect(kHost, kPort));
    const std::string pipelined =
        "GET /ub13/null HTTP/1.1\r\nHost: x\r\n\r\n"
        "GET /ub13/ok HTTP/1.1\r\nHost: x\r\n\r\n";
    CHECK(client.sendAll(pipelined));
    ParsedResponse r1;
    const bool got1 = client.readResponse(r1, 5.0);
    CHECK(got1);
    CHECK(r1.status == 500);
    ParsedResponse r2;
    const bool got2 = client.readResponse(r2, 5.0);
    CHECK(got2);
    CHECK(r2.status == 200);
    CHECK(r2.body == "ok");
    client.close();
    std::cout << "[ub13] pipelined null-response no stall: done" << std::endl;
}

void testBinderExactlyOnce()
{
    // Finding 2: after removing the binder-level guard, exactly-once
    // delivery must hold end-to-end (downstream pack guard), and a
    // handler answering twice must not stall or duplicate.
    RawClient client;
    CHECK(client.connect(kHost, kPort));
    constexpr int kRequests = 50;
    const std::string request =
        "GET /ub13/once HTTP/1.1\r\nHost: x\r\n\r\n";
    bool allOk = true;
    for (int i = 0; i < kRequests; ++i)
    {
        if (!client.sendAll(request))
        {
            allOk = false;
            break;
        }
        ParsedResponse resp;
        if (!client.readResponse(resp, 5.0) || resp.status != 200 ||
            resp.body != "once")
        {
            allOk = false;
            break;
        }
    }
    CHECK(allOk);
    CHECK(g_onceCount.load(std::memory_order_relaxed) == kRequests);

    // Double-answer handler: exactly one response on the wire, and the
    // connection stays usable afterwards.
    ParsedResponse dbl;
    CHECK(client.sendAll("GET /ub13/double HTTP/1.1\r\nHost: x\r\n\r\n"));
    CHECK(client.readResponse(dbl, 5.0));
    CHECK(dbl.status == 200);
    CHECK(dbl.body == "first");
    ParsedResponse after;
    CHECK(client.sendAll("GET /ub13/ok HTTP/1.1\r\nHost: x\r\n\r\n"));
    CHECK(client.readResponse(after, 5.0));
    CHECK(after.status == 200);
    CHECK(after.body == "ok");
    client.close();
    std::cout << "[ub13] binder exactly-once (" << kRequests
              << " requests): done" << std::endl;
}

void testCookieHeaderVisibility()
{
    // Finding 4: the raw Cookie header must be visible via
    // getHeader("cookie") while cookies still parse.
    RawClient client;
    CHECK(client.connect(kHost, kPort));
    CHECK(client.sendAll("GET /ub13/cookie HTTP/1.1\r\nHost: x\r\n"
                         "Cookie: sid=abc123; theme=dark\r\n\r\n"));
    ParsedResponse resp;
    CHECK(client.readResponse(resp, 5.0));
    CHECK(resp.status == 200);
    CHECK(resp.body == "hdr=[sid=abc123; theme=dark] sid=[abc123]");

    // Multiple Cookie headers: pairs from both headers parse;
    // getHeader("cookie") reports the first (first-wins, matching
    // findHeaderView/materializeHeaders).
    CHECK(client.sendAll("GET /ub13/cookie HTTP/1.1\r\nHost: x\r\n"
                         "Cookie: sid=one\r\nCookie: theme=dark\r\n\r\n"));
    ParsedResponse resp2;
    CHECK(client.readResponse(resp2, 5.0));
    CHECK(resp2.status == 200);
    CHECK(resp2.body == "hdr=[sid=one] sid=[one]");
    client.close();
    std::cout << "[ub13] cookie header visibility: done" << std::endl;
}

void testLeadingZeroContentLength()
{
    // Finding 16: leading-zero Content-Length is rejected (400), while
    // plain "0" and normal values stay valid.
    {
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll("POST /ub13/echo HTTP/1.1\r\nHost: x\r\n"
                             "Content-Length: 0005\r\n\r\n12345"));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 400);
        client.close();
    }
    {
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll("POST /ub13/echo HTTP/1.1\r\nHost: x\r\n"
                             "Content-Length: 0\r\n\r\n"));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 200);
        CHECK(resp.body.empty());
        client.close();
    }
    {
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll("POST /ub13/echo HTTP/1.1\r\nHost: x\r\n"
                             "Content-Length: 5\r\n\r\n12345"));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 200);
        CHECK(resp.body == "12345");
        client.close();
    }
    std::cout << "[ub13] leading-zero Content-Length rejected: done"
              << std::endl;
}

void testAbsoluteFormTarget()
{
    // Finding 15: absolute-form authority must agree with Host.
    const std::string hostPort = std::string(kHost) + ":" +
                                 std::to_string(kPort);
    {
        // Mismatched authority -> 400 (host-confusion rejected).
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll("GET http://other.example.com/ub13/ok HTTP/1.1\r\n"
                             "Host: " +
                             hostPort + "\r\n\r\n"));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 400);
        client.close();
    }
    {
        // Matching authority -> served.
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll("GET http://" + hostPort +
                             "/ub13/ok HTTP/1.1\r\nHost: " + hostPort +
                             "\r\n\r\n"));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 200);
        CHECK(resp.body == "ok");
        client.close();
    }
    {
        // Port-tolerant match (authority without port) -> served.
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll("GET http://" + std::string(kHost) +
                             "/ub13/ok HTTP/1.1\r\nHost: " + hostPort +
                             "\r\n\r\n"));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 200);
        CHECK(resp.body == "ok");
        client.close();
    }
    {
        // HTTP/1.0 absolute-form without Host: nothing to conflict
        // with -> allowed (documented behavior).
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll("GET http://any.example/ub13/ok HTTP/1.0\r\n\r\n"));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 200);
        CHECK(resp.body == "ok");
        client.close();
    }
    std::cout << "[ub13] absolute-form Host cross-check: done" << std::endl;
}

void testMissingControllerNotFound()
{
    // Finding 10: the not-found controller entry is marked invalid
    // (not erased): routing treats it as absent -> 404, no crash.
    RawClient client;
    CHECK(client.connect(kHost, kPort));
    CHECK(client.sendAll("GET /ub13/missing HTTP/1.1\r\nHost: x\r\n\r\n"));
    ParsedResponse resp;
    CHECK(client.readResponse(resp, 5.0));
    CHECK(resp.status == 404);
    client.close();
    std::cout << "[ub13] missing controller -> 404: done" << std::endl;
}

void test204CloseShutdown()
{
    // Finding 9: a 204 answering Connection: close must be shut down
    // server-side; the client observes EOF right after the response.
    RawClient client;
    CHECK(client.connect(kHost, kPort));
    CHECK(client.sendAll("GET /ub13/204close HTTP/1.1\r\nHost: x\r\n"
                         "Connection: close\r\n\r\n"));
    ParsedResponse resp;
    CHECK(client.readResponse(resp, 5.0));
    CHECK(resp.status == 204);
    CHECK(client.waitForEof(3.0));
    client.close();
    std::cout << "[ub13] 204 + Connection: close shuts down: done"
              << std::endl;
}

void testWebSocketRoutingAndSecurity()
{
    const std::string hostPort = std::string(kHost) + ":" +
                                 std::to_string(kPort);

    // Finding 3: uppercase regex pattern matches a lowercase path.
    {
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll(wsUpgradeRequest("/ub13ws/foo", hostPort, "13",
                                              "")));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 101);
        CHECK(resp.statusLine.rfind("HTTP/1.1 101", 0) == 0);
        client.close();
    }
    // Finding 12: HTTP/1.0 upgrade gets an HTTP/1.0 101 status line.
    {
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll("GET /ub13ws/foo HTTP/1.0\r\n"
                             "Upgrade: websocket\r\n"
                             "Connection: Upgrade\r\n"
                             "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                             "Sec-WebSocket-Version: 13\r\n\r\n"));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 101);
        CHECK(resp.statusLine.rfind("HTTP/1.0 101", 0) == 0);
        client.close();
    }
    // Finding 13: Sec-WebSocket-Version must be 13.
    {
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll(wsUpgradeRequest("/ub13ws/foo", hostPort, "8",
                                              "")));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 400);
        client.close();
    }
    {
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll(wsUpgradeRequest("/ub13ws/foo", hostPort, "",
                                              "")));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 400);
        client.close();
    }
    // Finding 13: Origin allowlist (configured with
    // https://allowed.example in main()).
    {
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll(wsUpgradeRequest("/ub13ws/foo",
                                              hostPort,
                                              "13",
                                              "https://allowed.example")));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 101);
        client.close();
    }
    {
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll(wsUpgradeRequest("/ub13ws/foo",
                                              hostPort,
                                              "13",
                                              "https://evil.example")));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 403);
        client.close();
    }
    std::cout << "[ub13] WS regex icase routing + version/origin gate: done"
              << std::endl;
}

void testWebSocketCloseCodeValidation()
{
    const std::string hostPort = std::string(kHost) + ":" +
                                 std::to_string(kPort);

    // Finding 19: invalid close code (999) -> connection closed, no
    // echo.
    {
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll(wsUpgradeRequest("/ub13ws/foo", hostPort, "13",
                                              "")));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 101);
        std::string payload;
        payload.push_back(static_cast<char>((999 >> 8) & 0xFF));
        payload.push_back(static_cast<char>(999 & 0xFF));
        CHECK(client.sendAll(makeMaskedWsFrame(0x8, payload, 0x12345678u)));
        std::string echoed;
        const bool gotData = client.recvRaw(echoed, 2.0);
        const bool eof = client.waitForEof(2.0);
        CHECK(!gotData || echoed.empty() ||
              static_cast<unsigned char>(echoed[0]) != 0x88);
        CHECK(eof);
        client.close();
    }
    // Valid close code (1000) -> echoed back, then closed.
    {
        RawClient client;
        CHECK(client.connect(kHost, kPort));
        CHECK(client.sendAll(wsUpgradeRequest("/ub13ws/foo", hostPort, "13",
                                              "")));
        ParsedResponse resp;
        CHECK(client.readResponse(resp, 5.0));
        CHECK(resp.status == 101);
        std::string payload;
        payload.push_back(static_cast<char>(1000 >> 8));
        payload.push_back(static_cast<char>(1000 & 0xFF));
        CHECK(client.sendAll(makeMaskedWsFrame(0x8, payload, 0x01020304u)));
        std::string echoed;
        CHECK(client.recvRaw(echoed, 3.0));
        CHECK(echoed.size() >= 4);
        if (echoed.size() >= 4)
        {
            CHECK(static_cast<unsigned char>(echoed[0]) == 0x88);
            CHECK(static_cast<unsigned char>(echoed[1]) == 0x02);
            const int code =
                (static_cast<unsigned char>(echoed[2]) << 8) |
                static_cast<unsigned char>(echoed[3]);
            CHECK(code == 1000);
        }
        CHECK(client.waitForEof(2.0));
        client.close();
    }
    std::cout << "[ub13] WS close-code validation: done" << std::endl;
}

#if defined(__cpp_impl_coroutine)
void testIdempotencyScopeSeparation()
{
    // Finding 14: unauthenticated callers from different remote
    // addresses must not share an idempotency keyspace. Client A uses
    // 127.0.0.1, client B 127.0.0.2 (both loopback; the server listens
    // on 0.0.0.0).
    const std::string body = "idem-payload-X";
    auto postRequest = [&](const std::string &key) {
        std::string req = "POST /ub13/idem HTTP/1.1\r\nHost: x\r\n";
        req += "Idempotency-Key: " + key + "\r\n";
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        req += body;
        return req;
    };

    // Bind each client to its own loopback source address: without an
    // explicit bind the kernel selects 127.0.0.1 as the source for both
    // destinations, and the server correctly sees one remote caller.
    RawClient clientA;
    CHECK(clientA.connect(kHost, kPort, 5.0, "127.0.0.1"));
    RawClient clientB;
    CHECK(clientB.connect("127.0.0.2", kPort, 5.0, "127.0.0.2"));

    // A: first use of the key -> handler runs.
    CHECK(clientA.sendAll(postRequest("ub13-key-1")));
    ParsedResponse a1;
    CHECK(clientA.readResponse(a1, 5.0));
    CHECK(a1.status == 200);
    CHECK(a1.body == "run-1");
    CHECK(a1.header("x-idempotency-replayed") == nullptr);
    CHECK(g_idemCount.load(std::memory_order_relaxed) == 1);

    // B: same key, same body, different remote address -> must run the
    // handler again (NOT replay A's record).
    CHECK(clientB.sendAll(postRequest("ub13-key-1")));
    ParsedResponse b1;
    CHECK(clientB.readResponse(b1, 5.0));
    CHECK(b1.status == 200);
    CHECK(b1.body == "run-2");
    CHECK(b1.header("x-idempotency-replayed") == nullptr);
    CHECK(g_idemCount.load(std::memory_order_relaxed) == 2);

    // A again: same key/body/address -> replayed from the cache.
    CHECK(clientA.sendAll(postRequest("ub13-key-1")));
    ParsedResponse a2;
    CHECK(clientA.readResponse(a2, 5.0));
    CHECK(a2.status == 200);
    CHECK(a2.body == "run-1");
    const auto *replayed = a2.header("x-idempotency-replayed");
    CHECK(replayed != nullptr);
    if (replayed != nullptr)
        CHECK(*replayed == "true");
    CHECK(g_idemCount.load(std::memory_order_relaxed) == 2);

    clientA.close();
    clientB.close();
    std::cout << "[ub13] idempotency scope separation: done" << std::endl;
}
#endif  // __cpp_impl_coroutine

#endif  // _WIN32 (raw-socket client + protocol tests)

void runIntegrationTests()
{
    // Portable unit sections (no server needed).
    renderToBufferGateTests();
    customStatusMessageOwnershipTest();
    filterChainTests();

#ifndef _WIN32
    // Loopback server + raw-socket protocol tests.
    registerHandlers();
    drogon::app().addListener("0.0.0.0", kPort);
    // CSWSH hardening config for the WS tests (finding 13).
    drogon::app().setWebSocketAllowedOrigins(
        {"https://allowed.example"});

    std::promise<void> started;
    auto startedFuture = started.get_future();
    std::thread thread([&started]() {
        drogon::app().getLoop()->queueInLoop(
            [&started]() { started.set_value(); });
        drogon::app().run();
    });
    startedFuture.get();

    testPipeliningNullResponse();
    testBinderExactlyOnce();
    testCookieHeaderVisibility();
    testLeadingZeroContentLength();
    testAbsoluteFormTarget();
    testMissingControllerNotFound();
    test204CloseShutdown();
    testWebSocketRoutingAndSecurity();
    testWebSocketCloseCodeValidation();
#if defined(__cpp_impl_coroutine)
    testIdempotencyScopeSeparation();
#endif

    drogon::app().getLoop()->queueInLoop([]() { drogon::app().quit(); });
    if (thread.joinable())
        thread.join();
#else
    std::cout << "[ub13] server integration tests skipped on this platform"
              << std::endl;
#endif
}

}  // namespace

int main()
{
    try
    {
        runIntegrationTests();
    }
    catch (const std::exception &err)
    {
        std::cerr << "UNCAUGHT exception: " << err.what() << "\n";
        ++g_failures;
    }
    std::cout << "phase_ub13_httpcore_tests: " << (g_checks - g_failures)
              << "/" << g_checks << " checks passed";
    if (g_failures > 0)
        std::cout << " (" << g_failures << " FAILED)";
    std::cout << "\n";
    return g_failures == 0 ? 0 : 1;
}
