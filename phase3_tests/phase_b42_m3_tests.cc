#include <drogon/HttpAppFramework.h>
#include <drogon/HttpBinder.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>

#include "../lib/src/HttpControllersRouter.h"
#include "../lib/src/HttpRequestImpl.h"
#include "../lib/src/HttpResponseImpl.h"
#include "../lib/src/RangeParser.h"

#include <cmath>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace drogon;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                       \
    do                                                                    \
    {                                                                     \
        ++g_checks;                                                       \
        if (!(cond))                                                      \
        {                                                                 \
            ++g_failures;                                                 \
            std::cerr << "FAIL phase_b42_m3 " << __FILE__ << ":"          \
                      << __LINE__ << "  " << #cond << "\n";               \
        }                                                                 \
    } while (0)

namespace
{

void headerViewTests()
{
    auto req = std::make_shared<HttpRequestImpl>(nullptr);
    req->setVersion(Version::kHttp11);
    req->setMethod(Get);

    CHECK(req->addHeader("Host: example.com"));
    CHECK(req->addHeader("X-Custom-Header: some-long-value-over-15"));
    CHECK(req->findHeaderView("host") == "example.com");
    CHECK(req->findHeaderView("HOST") == "example.com");
    CHECK(req->findHeaderView("x-custom-header") ==
          "some-long-value-over-15");
    CHECK(req->findHeaderView("missing").empty());

    // Duplicates: first value wins for ordinary headers.
    CHECK(req->addHeader("X-Dup: first"));
    CHECK(req->addHeader("X-Dup: second"));
    CHECK(req->findHeaderView("x-dup") == "first");

    // Duplicates of framing headers are rejected.
    CHECK(!req->addHeader("Host: other.example"));
    CHECK(req->findHeaderView("host") == "example.com");
    CHECK(req->addHeader("Content-Length: 42"));
    CHECK(req->getContentLengthHeaderValue() ==
          std::optional<size_t>{42});
    CHECK(!req->addHeader("Content-Length: 7"));
    CHECK(req->getContentLengthHeaderValue() ==
          std::optional<size_t>{42});

    // Connection token side effect still applies on the view path.
    CHECK(req->keepAlive());
    CHECK(req->addHeader("Connection: close"));
    CHECK(!req->keepAlive());

    // Cookies are parsed into the cookie map AND kept as a regular
    // header view (the Cookie header is a real request header; filters
    // and middleware must see it via getHeader/headers()/findHeaderView).
    CHECK(req->addHeader("Cookie: a=1; b=two words"));
    CHECK(req->getCookie("a") == "1");
    CHECK(req->getCookie("b") == "two words");
    CHECK(req->findHeaderView("cookie") == "a=1; b=two words");

    // Invalid lines are rejected.
    CHECK(!req->addHeader("NoColonLine"));
    CHECK(!req->addHeader("Bad Header: v"));

    // Materialization preserves values and flips later adds to the
    // map path.
    CHECK(req->getHeaderBy("host") == "example.com");
    CHECK(req->headers().size() == 6);
    CHECK(req->headers().find("cookie") != req->headers().end());
    CHECK(req->findHeaderView("x-custom-header") ==
          "some-long-value-over-15");
    CHECK(!req->addHeader("Host: third.example"));
    CHECK(req->addHeader("X-After: yes"));
    CHECK(req->getHeaderBy("x-after") == "yes");

    req->removeHeaderBy("x-dup");
    CHECK(req->findHeaderView("x-dup").empty());

    // Reset returns the object to the view path with no stale data.
    req->reset();
    CHECK(req->findHeaderView("host").empty());
    CHECK(req->headers().empty());
    CHECK(req->getCookie("a").empty());
    req->setVersion(Version::kHttp11);
    CHECK(req->addHeader("Host: reused.example"));
    CHECK(req->findHeaderView("host") == "reused.example");
}

void cookieOnlyTests()
{
    auto req = std::make_shared<HttpRequestImpl>(nullptr);
    req->setVersion(Version::kHttp11);
    CHECK(req->addHeader("Cookie: session=abc; theme=dark"));
    CHECK(req->getCookie("session") == "abc");
    CHECK(req->getCookie("theme") == "dark");
    // The raw Cookie header is also visible as a regular header.
    CHECK(req->headers().size() == 1);
    CHECK(req->headers().find("cookie") != req->headers().end());
}

struct BinderCapture
{
    int id = -1;
    double ratio = 0;
    std::string name;
    int statusCode = -1;
};

void binderCursorTests()
{
    auto runCase = [&](const std::vector<std::string> &params) {
        auto capture = std::make_shared<BinderCapture>();
        auto handler = [capture](
                           const HttpRequestPtr &,
                           std::function<void(const HttpResponsePtr &)> &&cb,
                           int id,
                           double ratio,
                           std::string name) {
            capture->id = id;
            capture->ratio = ratio;
            capture->name = std::move(name);
            cb(HttpResponse::newHttpResponse());
        };
        internal::HttpBinder<decltype(handler)> binder(std::move(handler));
        auto req = HttpRequest::newHttpRequest();
        binder.handleHttpRequestCursor(
            params,
            req,
            [capture](const HttpResponsePtr &resp) {
                capture->statusCode =
                    resp ? static_cast<int>(resp->statusCode()) : -1;
            });
        return capture;
    };

    auto basic = runCase({"42", "3.5", "hello"});
    CHECK(basic->id == 42);
    CHECK(std::fabs(basic->ratio - 3.5) < 1e-9);
    CHECK(basic->name == "hello");
    CHECK(basic->statusCode == 200);

    // std::stoi-family semantics: leading space skipped, trailing
    // suffix ignored, explicit plus accepted, INT_MIN in range.
    CHECK(runCase({"  -17x", "1", "n"})->id == -17);
    CHECK(runCase({"+9", "1", "n"})->id == 9);
    CHECK(runCase({"-2147483648", "1", "n"})->id ==
          (std::numeric_limits<int>::min)());
    CHECK(runCase({"2147483647", "1", "n"})->id ==
          (std::numeric_limits<int>::max)());

    // Empty parameter yields the default-constructed value.
    auto emptyId = runCase({"", "2.5", "n"});
    CHECK(emptyId->id == 0);
    CHECK(std::fabs(emptyId->ratio - 2.5) < 1e-9);

    // Invalid and overflowing numerics take the bad-parameter path
    // (400) exactly as the std::stoi-based conversion did.
    CHECK(runCase({"abc", "1", "n"})->statusCode == 400);
    CHECK(runCase({"99999999999999999999999", "1", "n"})->statusCode ==
          400);
    CHECK(runCase({"2147483648", "1", "n"})->statusCode == 400);
    CHECK(runCase({"42", "notanumber", "n"})->statusCode == 400);

    // Legacy deque entry point still works through the adapter.
    auto capture = std::make_shared<BinderCapture>();
    auto handler = [capture](
                       const HttpRequestPtr &,
                       std::function<void(const HttpResponsePtr &)> &&cb,
                       int id,
                       double ratio,
                       std::string name) {
        capture->id = id;
        capture->ratio = ratio;
        capture->name = std::move(name);
        cb(HttpResponse::newHttpResponse());
    };
    internal::HttpBinder<decltype(handler)> binder(std::move(handler));
    std::deque<std::string> dequeArgs{"7", "0.25", "legacy"};
    binder.handleHttpRequest(dequeArgs,
                             HttpRequest::newHttpRequest(),
                             [](const HttpResponsePtr &) {});
    CHECK(capture->id == 7);
    CHECK(std::fabs(capture->ratio - 0.25) < 1e-9);
    CHECK(capture->name == "legacy");
}

internal::HttpBinderBasePtr makeIntBinder()
{
    auto handler = [](const HttpRequestPtr &,
                      std::function<void(const HttpResponsePtr &)> &&cb,
                      int) { cb(HttpResponse::newHttpResponse()); };
    return std::make_shared<internal::HttpBinder<decltype(handler)>>(
        std::move(handler));
}

HttpRequestImplPtr makeRoutedRequest(HttpMethod method,
                                     const std::string &path)
{
    auto req = std::make_shared<HttpRequestImpl>(nullptr);
    req->setMethod(method);
    req->setPath(path);
    return req;
}

void routerTests()
{
    auto &router = HttpControllersRouter::instance();
    router.reset();

    // Registration order: the explicit regex route is index 0, the
    // radix-eligible path route is index 1.
    router.addHttpRegex("^/items/([0-9]+)$",
                        makeIntBinder(),
                        {Get},
                        {},
                        "regexItems");
    router.addHttpPath("/items/{name}",
                       makeIntBinder(),
                       {Get},
                       {},
                       "pathItems");
    router.addHttpPath("/users/{id}",
                       makeIntBinder(),
                       {Get},
                       {},
                       "pathUsers");
    router.init({});

    // Regex route wins over the later radix route when it matches.
    {
        auto req = makeRoutedRequest(Get, "/items/42");
        const auto result = router.route(req);
        CHECK(result.result == RouteResult::Success);
        CHECK(req->getRoutingParameters() ==
              std::vector<std::string>{"42"});
    }
    // Regex misses (prefix matches, pattern does not): the radix
    // route still wins, proving the prefix skip is only a filter.
    {
        auto req = makeRoutedRequest(Get, "/items/abc");
        const auto result = router.route(req);
        CHECK(result.result == RouteResult::Success);
        CHECK(req->getRoutingParameters() ==
              std::vector<std::string>{"abc"});
    }
    // Prefix mismatch: provably no regex match, and no radix match.
    {
        auto req = makeRoutedRequest(Get, "/other/42");
        const auto result = router.route(req);
        CHECK(result.result == RouteResult::NotFound);
    }
    {
        auto req = makeRoutedRequest(Get, "/users/123");
        const auto result = router.route(req);
        CHECK(result.result == RouteResult::Success);
        CHECK(req->getRoutingParameters() ==
              std::vector<std::string>{"123"});
    }
    {
        auto req = makeRoutedRequest(Get, "/users");
        const auto result = router.route(req);
        CHECK(result.result == RouteResult::NotFound);
    }

    router.reset();
}

void rangeViewTests()
{
    std::vector<FileRange> ranges;
    CHECK(parseRangeHeader("bytes=0-99", 1000, ranges) == SinglePart);
    CHECK(ranges.size() == 1 && ranges[0].start == 0 &&
          ranges[0].end == 100);

    ranges.clear();
    CHECK(parseRangeHeader("bytes=-100", 1000, ranges) == SinglePart);
    CHECK(ranges.size() == 1 && ranges[0].start == 900 &&
          ranges[0].end == 1000);

    ranges.clear();
    CHECK(parseRangeHeader("bytes=500-", 1000, ranges) == SinglePart);
    CHECK(ranges.size() == 1 && ranges[0].start == 500 &&
          ranges[0].end == 1000);

    // A non-NUL-terminated view must parse within its bounds only.
    const std::string backing = "bytes=0-99TRAILING";
    ranges.clear();
    CHECK(parseRangeHeader(std::string_view(backing).substr(0, 10),
                           1000,
                           ranges) == SinglePart);
    CHECK(ranges.size() == 1 && ranges[0].start == 0 &&
          ranges[0].end == 100);

    ranges.clear();
    CHECK(parseRangeHeader("items=0-1", 1000, ranges) == InvalidRange);
    CHECK(parseRangeHeader("bytes=2000-3000", 1000, ranges) ==
          NotSatisfiable);
}

void responseHeaderLineTests()
{
    auto resp = HttpResponse::newHttpResponse();
    auto *impl = static_cast<HttpResponseImpl *>(resp.get());
    CHECK(impl->addHeader("X-Back42-Header: some-response-value"));
    CHECK(resp->getHeader("X-Back42-Header") ==
          "some-response-value");
    CHECK(!impl->addHeader("NoColonHere"));
}

void addHeaderViewTests()
{
    auto req = std::make_shared<HttpRequestImpl>(nullptr);
    req->setVersion(Version::kHttp11);
    req->addHeaderView("Host", "view.example");
    CHECK(req->findHeaderView("host") == "view.example");
    // Duplicate replaces in place, like the public addHeader.
    req->addHeaderView("X-Token", "first");
    req->addHeaderView("x-token", "second");
    CHECK(req->findHeaderView("x-token") == "second");
    // Invalid field names are ignored.
    req->addHeaderView("Bad Header", "v");
    CHECK(req->findHeaderView("bad header").empty());
    // Materialization keeps view-path values.
    CHECK(req->getHeaderBy("host") == "view.example");
    CHECK(req->getHeaderBy("x-token") == "second");
    // Post-materialization adds go through the map.
    req->addHeaderView("X-After", "map");
    CHECK(req->getHeaderBy("x-after") == "map");
}

void stackSlicesTests()
{
    auto resp = HttpResponse::newHttpResponse();
    resp->setBody("hello");
    auto *impl = static_cast<HttpResponseImpl *>(resp.get());
    ultrantor::IoSlice slices[4];
    const size_t count = impl->appendToIovecs(slices, 4);
    CHECK(count == 2);
    if (count == 2)
    {
        const std::string header{slices[0].data != nullptr
                                     ? static_cast<const char *>(
                                           slices[0].data)
                                     : "",
                                 slices[0].size};
        CHECK(header.rfind("HTTP/1.1 200", 0) == 0);
        CHECK((std::string_view{static_cast<const char *>(slices[1].data),
                                slices[1].size} == "hello"));
    }
    // Expired-cache responses signal the renderToBuffer fallback.
    resp->setExpiredTime(60);
    CHECK(impl->appendToIovecs(slices, 4) == 0);
}

void fileResponseFromFdTests()
{
#ifndef _WIN32
    const auto path =
        std::filesystem::temp_directory_path() /
        "phase_b42_m3_file_response_test.txt";
    {
        FILE *file = std::fopen(path.string().c_str(), "w");
        CHECK(file != nullptr);
        if (file != nullptr)
        {
            CHECK(std::fputs("0123456789", file) >= 0);
            std::fclose(file);
        }
    }
    // Known-size overload: range slice with trusted size.
    {
        const int fd = ::open(path.string().c_str(), O_RDONLY);
        CHECK(fd >= 0);
        auto resp = HttpResponse::newFileResponseFromFd(fd,
                                                        10,
                                                        2,
                                                        3,
                                                        true,
                                                        "",
                                                        CT_TEXT_PLAIN,
                                                        "",
                                                        HttpRequestPtr());
        CHECK(resp->statusCode() == k206PartialContent);
        CHECK(resp->body() == "234");
        CHECK(resp->getHeader("Content-Range") == "bytes 2-4/10");
    }
    // Known-size overload: out-of-range offset is a 416.
    {
        const int fd = ::open(path.string().c_str(), O_RDONLY);
        CHECK(fd >= 0);
        auto resp = HttpResponse::newFileResponseFromFd(fd,
                                                        10,
                                                        20,
                                                        3,
                                                        true,
                                                        "",
                                                        CT_TEXT_PLAIN,
                                                        "",
                                                        HttpRequestPtr());
        CHECK(resp->statusCode() == k416RequestedRangeNotSatisfiable);
        CHECK(resp->getHeader("Content-Range") == "bytes */10");
    }
    // Legacy overload still fstats and behaves the same.
    {
        const int fd = ::open(path.string().c_str(), O_RDONLY);
        CHECK(fd >= 0);
        auto resp = HttpResponse::newFileResponseFromFd(fd,
                                                        0,
                                                        0,
                                                        false,
                                                        "",
                                                        CT_TEXT_PLAIN,
                                                        "",
                                                        HttpRequestPtr());
        CHECK(resp->statusCode() == k200OK);
        CHECK(resp->body() == "0123456789");
    }
    std::remove(path.string().c_str());
#endif
}

}  // namespace

int main()
{
    try
    {
        headerViewTests();
        cookieOnlyTests();
        binderCursorTests();
        routerTests();
        rangeViewTests();
        responseHeaderLineTests();
        addHeaderViewTests();
        stackSlicesTests();
        fileResponseFromFdTests();
    }
    catch (const std::exception &err)
    {
        std::cerr << "UNCAUGHT exception: " << err.what() << "\n";
        ++g_failures;
    }
    catch (...)
    {
        std::cerr << "UNCAUGHT unknown exception\n";
        ++g_failures;
    }
    std::cout << "phase_b42_m3_tests: " << (g_checks - g_failures) << "/"
              << g_checks << " checks passed";
    if (g_failures > 0)
        std::cout << " (" << g_failures << " FAILED)";
    std::cout << "\n";
    return g_failures == 0 ? 0 : 1;
}
