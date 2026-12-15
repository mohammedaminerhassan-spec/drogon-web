// Phase 4 verification suite for web-drogon.
//
// Covers the hardening repairs: bounded decompression (client-side
// decompression bombs), SSRF guard ranges, JWT minimum-secret policy,
// header/cookie injection rejection, Range header arithmetic, rate
// limiters, circuit breaker, LRU/CacheMap bounds, multipart parsing and
// upload path traversal, schema validation, password hashing and
// SQLite ORM behavior (parameter binding, bad SQL, transaction
// rollback). Runs before the loopback integration section in
// phase3_tests.cc; the integration-only checks (throwing handlers,
// throwing middleware, live gzip bomb through HttpClient) live there.

#include <drogon/CacheMap.h>
#include <drogon/Cookie.h>
#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/JsonValue.h>
#include <drogon/MultiPart.h>
#include <drogon/RateLimiter.h>
#include <drogon/config.h>
#include <drogon/plugins/CsrfFilter.h>
#include <drogon/plugins/GlobalFilters.h>
#include <drogon/plugins/JwtAuth.h>
#include <drogon/plugins/RbacFilter.h>
#include <drogon/security/Abac.h>
#include <drogon/security/Jwt.h>
#include <drogon/security/SsrfGuard.h>
#include <drogon/security/TenantFilter.h>
#include <drogon/utils/CircuitBreaker.h>
#include <drogon/utils/LruCache.h>
#include <drogon/utils/PasswordHash.h>
#include <drogon/utils/SchemaValidator.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/net/EventLoop.h>

#include "../lib/src/HttpResponseImpl.h"
#include "../lib/src/RangeParser.h"
#include "../ultrantor/ultrantor/net/inner/BufferNode.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

#if USE_SQLITE3
#include <drogon/orm/DbClient.h>
#endif

static int g_phase4Checks = 0;
static int g_phase4Failures = 0;

#define CHECK(cond)                                                     \
    do                                                                  \
    {                                                                   \
        ++g_phase4Checks;                                               \
        if (!(cond))                                                    \
        {                                                               \
            ++g_phase4Failures;                                         \
            std::cerr << "FAIL phase4 " << __FILE__ << ":" << __LINE__ \
                      << "  " << #cond << "\n";                         \
        }                                                               \
    } while (0)

using drogon::JsonValue;

namespace
{

template <typename Fn>
void runSection(const char *name, Fn &&fn)
{
    try
    {
        fn();
    }
    catch (const std::exception &e)
    {
        ++g_phase4Checks;
        ++g_phase4Failures;
        std::cerr << "FAIL phase4 section " << name
                  << " threw: " << e.what() << "\n";
    }
    catch (...)
    {
        ++g_phase4Checks;
        ++g_phase4Failures;
        std::cerr << "FAIL phase4 section " << name
                  << " threw unknown exception\n";
    }
}

std::string patternedBytes(size_t n)
{
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i)
        out.push_back(static_cast<char>('a' + (i % 23)));
    return out;
}

void decompressLimitedTests()
{
    const std::string raw = patternedBytes(200000);
    const std::string gz =
        drogon::utils::gzipCompress(raw.data(), raw.size());
    CHECK(!gz.empty());

    std::string out;
    CHECK(drogon::utils::gzipDecompressLimited(gz.data(),
                                               gz.size(),
                                               raw.size(),
                                               out));
    CHECK(out == raw);
    // One byte under the true size must fail, not truncate late.
    CHECK(!drogon::utils::gzipDecompressLimited(gz.data(),
                                                gz.size(),
                                                raw.size() - 1,
                                                out));
    CHECK(out.empty());
    CHECK(!drogon::utils::gzipDecompressLimited(gz.data(),
                                                gz.size(),
                                                1024,
                                                out));
    CHECK(!drogon::utils::gzipDecompressLimited("not gzip at all",
                                                15,
                                                1 << 20,
                                                out));
    CHECK(drogon::utils::gzipDecompressLimited("", 0, 0, out));
    CHECK(out.empty());

#ifdef USE_BROTLI
    const std::string br =
        drogon::utils::brotliCompress(raw.data(), raw.size());
    CHECK(!br.empty());
    CHECK(drogon::utils::brotliDecompressLimited(br.data(),
                                                 br.size(),
                                                 raw.size(),
                                                 out));
    CHECK(out == raw);
    CHECK(!drogon::utils::brotliDecompressLimited(br.data(),
                                                  br.size(),
                                                  1024,
                                                  out));
    CHECK(out.empty());
#endif

#ifdef USE_ZSTD
    const std::string zs =
        drogon::utils::zstdCompress(raw.data(), raw.size());
    CHECK(!zs.empty());
    CHECK(drogon::utils::zstdDecompressLimited(zs.data(),
                                               zs.size(),
                                               raw.size(),
                                               out));
    CHECK(out == raw);
    CHECK(!drogon::utils::zstdDecompressLimited(zs.data(),
                                                zs.size(),
                                                1024,
                                                out));
    CHECK(out.empty());
#endif

    // Impl-level bounded gunzip keeps the body untouched on failure.
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->addHeader("content-encoding", "gzip");
    resp->setBody(gz);
    auto *impl = static_cast<drogon::HttpResponseImpl *>(resp.get());
    CHECK(!impl->gunzipLimited(1024));
    CHECK(resp->getBody().size() == gz.size());
    CHECK(impl->gunzipLimited(raw.size()));
    CHECK(resp->getBody() == raw);
}

void ssrfTests()
{
    using namespace drogon::security;
    const SsrfPolicy policy;
    CHECK(SsrfGuard::isBlockedIpString("127.0.0.1", policy));
    CHECK(SsrfGuard::isBlockedIpString("10.1.2.3", policy));
    CHECK(SsrfGuard::isBlockedIpString("172.16.0.1", policy));
    CHECK(SsrfGuard::isBlockedIpString("172.31.255.255", policy));
    CHECK(!SsrfGuard::isBlockedIpString("172.32.0.1", policy));
    CHECK(SsrfGuard::isBlockedIpString("192.168.1.1", policy));
    CHECK(SsrfGuard::isBlockedIpString("169.254.169.254", policy));
    CHECK(SsrfGuard::isBlockedIpString("0.0.0.0", policy));
    CHECK(SsrfGuard::isBlockedIpString("224.0.0.1", policy));
    CHECK(!SsrfGuard::isBlockedIpString("8.8.8.8", policy));
    CHECK(!SsrfGuard::isBlockedIpString("100.64.0.1", policy));
    CHECK(SsrfGuard::isBlockedIpString("::1", policy));
    CHECK(SsrfGuard::isBlockedIpString("fd00::1", policy));
    CHECK(SsrfGuard::isBlockedIpString("fe80::1", policy));
    CHECK(SsrfGuard::isBlockedIpString("::ffff:127.0.0.1", policy));
    CHECK(!SsrfGuard::isBlockedIpString("2606:4700:4700::1111", policy));

    SsrfPolicy cgnat = policy;
    cgnat.blockCgnat = true;
    CHECK(SsrfGuard::isBlockedIpString("100.64.0.1", cgnat));

    SsrfPolicy allowLocal = policy;
    allowLocal.allowHosts = {"127.0.0.1"};
    CHECK(!SsrfGuard::isBlockedIpString("127.0.0.1",
                                       allowLocal,
                                       "127.0.0.1"));
    // Allowlisting is an exact configured-host match, not a range.
    CHECK(SsrfGuard::isBlockedIpString("127.0.0.2",
                                       allowLocal,
                                       "127.0.0.1"));

    // Default policy (HttpClient default): fail-closed strict baseline
    // (Phase-1) — loopback/private are blocked too; local/internal
    // clients must opt into a permissive SsrfPolicy explicitly.
    const SsrfPolicy tiered = SsrfGuard::tieredDefaultPolicy();
    CHECK(SsrfGuard::isBlockedIpString("169.254.169.254", tiered));
    CHECK(SsrfGuard::isBlockedIpString("169.254.1.1", tiered));
    CHECK(SsrfGuard::isBlockedIpString("0.0.0.0", tiered));
    CHECK(SsrfGuard::isBlockedIpString("224.0.0.1", tiered));
    CHECK(SsrfGuard::isBlockedIpString("127.0.0.1", tiered));
    CHECK(SsrfGuard::isBlockedIpString("192.168.1.1", tiered));
    CHECK(!SsrfGuard::isBlockedIpString("8.8.8.8", tiered));

    // Encoded IPv4 forms that inet_aton/getaddrinfo accept must not slip
    // past the literal check: single-integer, short, octal and hex forms.
    CHECK(SsrfGuard::isBlockedIpString("2130706433", policy));
    CHECK(SsrfGuard::isBlockedIpString("127.1", policy));
    CHECK(SsrfGuard::isBlockedIpString("0177.0.0.1", policy));
    CHECK(SsrfGuard::isBlockedIpString("0x7f000001", policy));
    CHECK(SsrfGuard::isBlockedIpString("2852039166", policy));
    // Ordinary hostnames are not literal IPs: they are judged on their
    // resolved addresses, so the literal check must not block them.
    CHECK(!SsrfGuard::isBlockedIpString("example.com", policy));
    CHECK(!SsrfGuard::isBlockedIpString("api.internal.example", policy));
}

struct FilterOutcome
{
    bool passed{false};
    int status{0};
};

template <typename Filter>
FilterOutcome runFilter(Filter &filter, const drogon::HttpRequestPtr &req)
{
    FilterOutcome out;
    filter.doFilter(
        req,
        [&out](const drogon::HttpResponsePtr &resp) {
            out.status =
                resp ? static_cast<int>(resp->statusCode()) : 0;
        },
        [&out]() { out.passed = true; });
    return out;
}

drogon::HttpRequestPtr makeRequest(drogon::HttpMethod method,
                                   const std::string &path)
{
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(method);
    req->setPath(path);
    return req;
}

void filterFailClosedTests()
{
    // RBAC: no claims at all is unauthenticated, and a verified identity
    // with no configured role policy must be rejected, not waved through.
    {
        drogon::RbacFilter filter;
        auto noClaims = makeRequest(drogon::Get, "/admin");
        auto out1 = runFilter(filter, noClaims);
        CHECK(!out1.passed);
        CHECK(out1.status == 401);

        JsonValue claims(JsonValue::Type::Object);
        claims["sub"] = JsonValue("user1");
        JsonValue roles(JsonValue::Type::Array);
        roles.append(JsonValue("admin"));
        claims["roles"] = std::move(roles);

        auto withClaims = makeRequest(drogon::Get, "/admin");
        withClaims->attributes()->insert(
            std::string(drogon::kJwtClaimsAttribute), std::any(claims));
        const auto out2 = runFilter(filter, withClaims);
        CHECK(!out2.passed);
        CHECK(out2.status == 403);

        drogon::RbacFilter::Config cfg;
        cfg.requiredRoles = {"admin"};
        drogon::RbacFilter::setConfig(cfg);
        const auto out3 = runFilter(filter, withClaims);
        CHECK(out3.passed);

        JsonValue userClaims(JsonValue::Type::Object);
        JsonValue userRoles(JsonValue::Type::Array);
        userRoles.append(JsonValue("user"));
        userClaims["roles"] = std::move(userRoles);
        auto userReq = makeRequest(drogon::Get, "/admin");
        userReq->attributes()->insert(
            std::string(drogon::kJwtClaimsAttribute),
            std::any(userClaims));
        const auto out4 = runFilter(filter, userReq);
        CHECK(!out4.passed);
        CHECK(out4.status == 403);
    }

    // Tenant: by default a plain header must not select a tenant. The
    // header source only works when the application explicitly opts in.
    {
        auto req = makeRequest(drogon::Get, "/");
        req->addHeader("X-Tenant-Id", "tenant1");
        bool conflict = true;
        const drogon::TenantFilter::Config defaults;
        CHECK(drogon::TenantFilter::extractTenantId(req, defaults,
                                                    conflict)
                  .empty());
        CHECK(!conflict);
        drogon::TenantFilter::Config optIn;
        optIn.allowHeader = true;
        CHECK(drogon::TenantFilter::extractTenantId(req, optIn, conflict) ==
              "tenant1");
    }

    // CSRF: a bare Bearer scheme word grants no exemption; a real token
    // does (browser cross-site requests cannot attach it).
    {
        drogon::CsrfFilter filter;
        auto bare = makeRequest(drogon::Post, "/transfer");
        bare->addHeader("Authorization", "Bearer");
        const auto out1 = runFilter(filter, bare);
        CHECK(!out1.passed);
        CHECK(out1.status == 403);

        auto real = makeRequest(drogon::Post, "/transfer");
        real->addHeader("Authorization", "Bearer abc123token");
        const auto out2 = runFilter(filter, real);
        CHECK(out2.passed);
    }

    // JwtAuth exempt prefixes must end at a path boundary: exempting
    // "/public" must not exempt "/public-admin".
    {
        drogon::JwtAuthFilter::Config cfg;
        cfg.exemptPathPrefixes = {"/public"};
        drogon::JwtAuthFilter::setConfig(std::move(cfg));
        drogon::JwtAuthFilter filter;
        CHECK(runFilter(filter, makeRequest(drogon::Get, "/public"))
                  .passed);
        CHECK(runFilter(filter, makeRequest(drogon::Get, "/public/docs"))
                  .passed);
        const auto sneaky =
            runFilter(filter, makeRequest(drogon::Get, "/public-admin"));
        CHECK(!sneaky.passed);
        CHECK(sneaky.status == 401);
    }

    // GlobalFilters: an unknown filter name must fail startup loudly
    // instead of silently running without that security filter.
    {
        auto plugin = std::make_shared<drogon::plugin::GlobalFilters>();
        JsonValue config(JsonValue::Type::Object);
        JsonValue filters(JsonValue::Type::Array);
        filters.append(JsonValue("NoSuchFilterXYZ"));
        config["filters"] = std::move(filters);
        bool threw = false;
        try
        {
            plugin->initAndStart(config);
        }
        catch (const std::exception &)
        {
            threw = true;
        }
        CHECK(threw);
    }
}

void abacValidationTests()
{
    using namespace drogon::security;
    std::string error;

    // Permit with zero conditions matches everyone: invalid policy, and
    // the evaluator itself must never permit on it.
    AbacPolicy emptyPermit;
    AbacRule permitAll;
    permitAll.id = "permit-all";
    permitAll.effect = AbacEffect::Permit;
    emptyPermit.rules = {permitAll};
    CHECK(!validateAbacPolicy(emptyPermit, error));
    AbacRequest req;
    req.subject = JsonValue(JsonValue::Type::Object);
    CHECK(!evaluateAbacPolicy(emptyPermit, req).permitted());

    // Unconditional Deny stays valid as a kill-switch and denies.
    AbacPolicy denyAll;
    AbacRule denyRule;
    denyRule.id = "deny-all";
    denyRule.effect = AbacEffect::Deny;
    denyAll.rules = {denyRule};
    CHECK(validateAbacPolicy(denyAll, error));
    CHECK(!evaluateAbacPolicy(denyAll, req).permitted());
}

void jwtPolicyTests()
{
    using namespace drogon::security;
    const auto now = static_cast<int64_t>(std::time(nullptr));
    JsonValue claims(JsonValue::Type::Object);
    claims["sub"] = JsonValue("user1");
    claims["exp"] = JsonValue(now + 3600);

    const auto shortKey = JwtKey::symmetricSecret("short");
    const auto encShort = encode(claims, shortKey);
    CHECK(!encShort.ok);

    // Even a correctly signed token must be rejected when the
    // configured HS256 secret is below 256 bits.
    const std::string header = base64UrlEncode("{\"alg\":\"HS256\"}");
    const std::string payload = base64UrlEncode(
        "{\"sub\":\"user1\",\"exp\":" + std::to_string(now + 3600) + "}");
    const std::string signingInput = header + "." + payload;
    const std::string sig = drogon::utils::hmacSha256("short", signingInput);
    const std::string token = signingInput + "." + base64UrlEncode(sig);
    JwtExpected expected;
    expected.nowUnixSeconds = now;
    CHECK(!decodeAndVerify(token, shortKey, expected).ok);

    // A 32-byte secret works end to end.
    const auto key =
        JwtKey::symmetricSecret("0123456789abcdefghijklmnopqrstuv");
    const auto enc = encode(claims, key);
    CHECK(enc.ok);
    CHECK(decodeAndVerify(enc.token, key, expected).ok);

    // Clock-skew tolerance is clamped to 300s: a token expired 4000s ago
    // stays expired even with a generous configured skew, while one
    // expired 120s ago remains inside tolerance.
    JwtExpected generousSkew = expected;
    generousSkew.clockSkewSeconds = 3600;
    JsonValue staleClaims(JsonValue::Type::Object);
    staleClaims["sub"] = JsonValue("user1");
    staleClaims["exp"] = JsonValue(now - 4000);
    const auto encStale = encode(staleClaims, key);
    CHECK(encStale.ok);
    CHECK(!decodeAndVerify(encStale.token, key, generousSkew).ok);
    JsonValue recentClaims(JsonValue::Type::Object);
    recentClaims["sub"] = JsonValue("user1");
    recentClaims["exp"] = JsonValue(now - 120);
    const auto encRecent = encode(recentClaims, key);
    CHECK(encRecent.ok);
    CHECK(decodeAndVerify(encRecent.token, key, generousSkew).ok);
}

void headerAndCookieTests()
{
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->addHeader("x-test", "ok\r\nInjected: 1");
    CHECK(resp->getHeader("x-test").empty());
    resp->addHeader("x-good", "yes");
    CHECK(resp->getHeader("x-good") == "yes");

    drogon::Cookie cookie("session", "abc123");
    cookie.setHttpOnly(true);
    cookie.setSecure(true);
    const std::string rendered = cookie.cookieString();
    CHECK(rendered.find("session=abc123") != std::string::npos);
    CHECK(rendered.find("HttpOnly") != std::string::npos);
    CHECK(rendered.find("Secure") != std::string::npos);
    CHECK(rendered.find("SameSite=Lax") != std::string::npos);

    drogon::Cookie bad("bad", "x\r\nSet-Cookie: evil=1");
    CHECK(bad.cookieString().empty());
}

void rangeTests()
{
    using namespace drogon;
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

    ranges.clear();
    CHECK(parseRangeHeader("bytes=0-99,200-299", 1000, ranges) ==
          MultiPart);
    CHECK(ranges.size() == 2);

    ranges.clear();
    CHECK(parseRangeHeader("bytes=99999999999999999999999-", 1000, ranges) ==
          NotSatisfiable);
    ranges.clear();
    CHECK(parseRangeHeader("items=0-1", 1000, ranges) == InvalidRange);
    ranges.clear();
    CHECK(parseRangeHeader("bytes=2000-3000", 1000, ranges) ==
          NotSatisfiable);
}

void limiterAndBreakerTests()
{
    auto fixed = drogon::RateLimiter::newRateLimiter(
        drogon::RateLimiterType::kFixedWindow,
        2,
        std::chrono::seconds(60));
    CHECK(fixed->isAllowed());
    CHECK(fixed->isAllowed());
    CHECK(!fixed->isAllowed());

    auto bucket = drogon::RateLimiter::newRateLimiter(
        drogon::RateLimiterType::kTokenBucket,
        2,
        std::chrono::seconds(60));
    CHECK(bucket->isAllowed());
    CHECK(bucket->isAllowed());
    CHECK(!bucket->isAllowed());

    drogon::CircuitBreakerConfig cfg;
    cfg.failureThreshold = 3;
    cfg.resetTimeout = std::chrono::seconds(60);
    cfg.successThreshold = 1;
    drogon::CircuitBreaker breaker(cfg);
    CHECK(breaker.allow());
    breaker.recordFailure();
    breaker.recordFailure();
    CHECK(breaker.state() == drogon::CircuitState::Closed);
    breaker.recordFailure();
    CHECK(breaker.state() == drogon::CircuitState::Open);
    CHECK(!breaker.allow());
    breaker.reset();
    CHECK(breaker.state() == drogon::CircuitState::Closed);
    CHECK(breaker.allow());
}

void cacheTests()
{
    drogon::utils::LruCache<std::string, int> lru(2, 0);
    CHECK(lru.put(std::string("a"), 1));
    CHECK(lru.put(std::string("b"), 2));
    CHECK(lru.get("a").value_or(-1) == 1);  // promote a
    CHECK(lru.put(std::string("c"), 3));    // evicts b (LRU)
    CHECK(!lru.get("b").has_value());
    CHECK(lru.get("a").value_or(-1) == 1);
    CHECK(lru.get("c").value_or(-1) == 3);

    // CacheMap needs an EventLoop. The main test thread may already own
    // the framework main loop (earlier sections call app()), and two
    // loops in one thread are forbidden, so run this part on a dedicated
    // thread like ultrantorTests does.
    std::thread cacheThread([]() {
        ultrantor::EventLoop loop;
        drogon::CacheMap<std::string, int> cache(&loop);
        int value = 42;
        cache.insert(std::string("k"), value);
        int fetched = 0;
        CHECK(cache.findAndFetch("k", fetched));
        CHECK(fetched == 42);
        CHECK(cache.find("k"));
        cache.erase("k");
        CHECK(!cache.find("k"));
        CHECK(cache.size() == 0);
    });
    cacheThread.join();
}

void schemaTests()
{
    using Validator = drogon::SchemaValidator;
    Validator::Rule rule;
    rule.type = Validator::Type::Object;
    Validator::Rule nameRule;
    nameRule.type = Validator::Type::String;
    nameRule.required = true;
    nameRule.minLength = 1;
    rule.fields.emplace("name", nameRule);
    Validator::Rule ageRule;
    ageRule.type = Validator::Type::Int;
    ageRule.required = true;
    ageRule.minimum = 0;
    rule.fields.emplace("age", ageRule);

    JsonValue good(JsonValue::Type::Object);
    good["name"] = JsonValue("bob");
    good["age"] = JsonValue(30);
    CHECK(Validator::isValid(good, rule));

    JsonValue badAge(JsonValue::Type::Object);
    badAge["name"] = JsonValue("bob");
    badAge["age"] = JsonValue(-1);
    CHECK(!Validator::isValid(badAge, rule));

    JsonValue missing(JsonValue::Type::Object);
    missing["age"] = JsonValue(30);
    CHECK(!Validator::isValid(missing, rule));
}

void passwordAndEncodingTests()
{
    drogon::utils::PasswordHashOptions fast;
    // 8192 KiB is the minimum the options validator accepts for new hashes.
    fast.memoryKiB = 8192;
    fast.iterations = 1;
    fast.parallelism = 1;
    const std::string hash =
        drogon::utils::hashPassword("correct horse battery staple", fast);
    CHECK(!hash.empty());
    CHECK(hash.rfind("$argon2", 0) == 0);
    CHECK(drogon::utils::verifyPassword("correct horse battery staple",
                                        hash));
    CHECK(!drogon::utils::verifyPassword("wrong password", hash));
    CHECK(!drogon::utils::needsRehash(hash, fast));

    const std::string encoded =
        drogon::utils::base64Encode(std::string_view("hello world"));
    CHECK(encoded == "aGVsbG8gd29ybGQ=");
    CHECK(drogon::utils::base64Decode(encoded) == "hello world");
    CHECK(drogon::utils::getSecureTokenHex(16).size() == 32);
    CHECK(drogon::utils::getSecureTokenHex(16) !=
          drogon::utils::getSecureTokenHex(16));
}

drogon::MultiPartParser parseMultipart(const std::string &fileName,
                                       const std::string &content)
{
    const std::string body =
        "--BOUNDARY\r\n"
        "Content-Disposition: form-data; name=\"field1\"\r\n"
        "\r\n"
        "value1\r\n"
        "--BOUNDARY\r\n"
        "Content-Disposition: form-data; name=\"file1\"; filename=\"" +
        fileName +
        "\"\r\n"
        "Content-Type: text/plain\r\n"
        "\r\n" +
        content +
        "\r\n"
        "--BOUNDARY--\r\n";
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Post);
    req->addHeader("content-type",
                   "multipart/form-data; boundary=BOUNDARY");
    req->setBody(body);
    drogon::MultiPartParser parser;
    CHECK(parser.parse(req) == 0);
    return parser;
}

void multipartAndUploadTests()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string unique =
        std::to_string(std::chrono::steady_clock::now()
                           .time_since_epoch()
                           .count());
    fs::path uploadDir =
        fs::temp_directory_path() / ("drogon_phase4_" + unique);
    fs::create_directories(uploadDir, ec);
    CHECK(!ec);
    drogon::app().setUploadPath(uploadDir.string());

    auto parser = parseMultipart("hello.txt", "FILEDATA");
    CHECK(parser.getParameter<std::string>("field1") == "value1");
    CHECK(parser.getFiles().size() == 1);
    if (parser.getFiles().size() == 1)
    {
        const auto &file = parser.getFiles()[0];
        CHECK(file.getFileName() == "hello.txt");
        CHECK(file.fileContent() == "FILEDATA");
        CHECK(file.save() == 0);
        std::ifstream in(uploadDir / "hello.txt");
        std::stringstream ss;
        ss << in.rdbuf();
        CHECK(ss.str() == "FILEDATA");
    }

    auto evil = parseMultipart("../../evil_outside.txt", "EVIL");
    CHECK(evil.getFiles().size() == 1);
    if (evil.getFiles().size() == 1)
    {
        const auto &file = evil.getFiles()[0];
        CHECK(file.saveAs("../../evil_outside.txt") == -1);
        CHECK(file.save() == -1);
        CHECK(!fs::exists(
            uploadDir.parent_path().parent_path() / "evil_outside.txt"));
        CHECK(!fs::exists(uploadDir.parent_path() / "evil_outside.txt"));
        CHECK(!fs::exists(uploadDir / "evil_outside.txt"));
    }

    fs::remove_all(uploadDir, ec);
}

void jsonDepthTests()
{
    std::string deep(2000, '[');
    deep.append(2000, ']');
    JsonValue out;
    CHECK(!JsonValue::tryParse(deep, out));

    std::string shallow(50, '[');
    shallow.append(50, ']');
    CHECK(JsonValue::tryParse(shallow, out));

    // Integers outside int64/uint64 range degrade to double instead of
    // failing the whole document (both parse paths).
    JsonValue bigDom;
    std::string bigError;
    const bool bigDomOk =
        JsonValue::tryParse("{\"id\":18446744073709551616}", bigDom,
                            &bigError);
    if (!bigDomOk)
        std::cerr << "bigint DOM parse error: " << bigError << "\n";
    CHECK(bigDomOk);
    CHECK(bigDom["id"].type() == JsonValue::Type::Double);
    CHECK(bigDom["id"] == JsonValue(18446744073709551616.0));
    JsonValue bigOd;
    std::string bigOdError;
    const bool bigOdOk =
        JsonValue::tryParseOnDemand("18446744073709551616", bigOd,
                                    &bigOdError);
    if (!bigOdOk)
        std::cerr << "bigint OnDemand parse error: " << bigOdError << "\n";
    CHECK(bigOdOk);
    CHECK(bigOd.type() == JsonValue::Type::Double);

    // Input byte cap is enforced before parsing.
    drogon::JsonValueParseOptions tiny;
    tiny.maxBytes = 16;
    JsonValue capped;
    CHECK(!JsonValue::tryParse("{\"a\":123456789012345}", capped, nullptr,
                               tiny));
    CHECK(JsonValue::tryParse("{\"a\":1}", capped, nullptr, tiny));

    // Float type preservation across a serialize/parse round trip, and
    // JsonSerialize writes char as a one-character string.
    JsonValue roundTrip;
    CHECK(JsonValue::tryParse(JsonValue(1.0).toJsonString(), roundTrip));
    CHECK(roundTrip.type() == JsonValue::Type::Double);
    CHECK(drogon::json::toJsonString('x') == "\"x\"");
    CHECK(drogon::json::toJsonString(1.5) == "1.5");
    CHECK(drogon::json::toJsonString(2.0) == "2.0");
}

void ultrantorTests()
{
    ultrantor::MsgBuffer buf;
    buf.append("hello", 5);
    CHECK(buf.readableBytes() == 5);
    CHECK(std::string(buf.peek(), 5) == "hello");
    buf.retrieve(2);
    CHECK(buf.readableBytes() == 3);
    CHECK(std::string(buf.peek(), buf.readableBytes()) == "llo");
    buf.append(" world", 6);
    CHECK(buf.readableBytes() == 9);
    const size_t capBefore = buf.capacityBytes();
    buf.retrieveAll();
    CHECK(buf.readableBytes() == 0);
    CHECK(buf.capacityBytes() == capBefore);

    auto node = ultrantor::BufferNode::newMemBufferNode();
    node->append("abc", 3);
    CHECK(node->remainingBytes() == 3);
    CHECK(node->capacityBytes() >= 3);
    node->retrieve(3);
    CHECK(node->remainingBytes() == 0);
    const std::string big(128 * 1024, 'x');
    node->append(big.data(), big.size());
    CHECK(node->capacityBytes() > 64 * 1024);

    std::atomic<int> fired{0};
    std::atomic<int> cancelledFired{0};
    std::atomic<bool> inLoopRan{false};
    std::thread th([&]() {
        ultrantor::EventLoop loop;
        // Cancel before the loop starts running: the erase is queued
        // and must still win over the 50ms timer below.
        const auto cancelId =
            loop.runAfter(0.05, [&]() { cancelledFired++; });
        loop.invalidateTimer(cancelId);
        loop.runInLoop([&]() { inLoopRan = true; });
        loop.runAfter(0.01, [&]() { fired++; });
        loop.runAfter(0.3, [&]() { loop.quit(); });
        loop.loop();
    });
    th.join();
    CHECK(inLoopRan.load());
    CHECK(fired.load() == 1);
    CHECK(cancelledFired.load() == 0);
}

#if USE_SQLITE3
void ormSqliteTests()
{
    using namespace drogon::orm;
    auto client = DbClient::newSqlite3Client(":memory:", 1);
    client->execSqlSync(
        "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT)");
    // Bound parameters: the payload must be stored as data, never run.
    const std::string payload = "x'); DROP TABLE t;--";
    client->execSqlSync("INSERT INTO t(name) VALUES(?)", payload);
    const auto rows = client->execSqlSync("SELECT name FROM t");
    CHECK(rows.size() == 1);
    if (rows.size() == 1)
        CHECK(rows[0]["name"].as<std::string>() == payload);

    bool threw = false;
    try
    {
        client->execSqlSync("SELEC oops FROM t");
    }
    catch (const std::exception &)
    {
        threw = true;
    }
    CHECK(threw);

    auto trans = client->newTransaction();
    trans->execSqlSync("INSERT INTO t(name) VALUES(?)",
                       std::string("rolled-back"));
    trans->rollback();
    trans.reset();
    const auto after = client->execSqlSync("SELECT name FROM t");
    CHECK(after.size() == 1);

    // Destroying a transaction without commit must roll back, never
    // silently commit the partial work.
    {
        auto abandoned = client->newTransaction();
        abandoned->execSqlSync("INSERT INTO t(name) VALUES(?)",
                               std::string("destructor-rolled-back"));
    }
    const auto afterAbandoned = client->execSqlSync("SELECT name FROM t");
    CHECK(afterAbandoned.size() == 1);

    // Explicit commit persists the work.
    {
        auto committed = client->newTransaction();
        committed->execSqlSync("INSERT INTO t(name) VALUES(?)",
                               std::string("committed"));
        committed->commit();
        committed.reset();
    }
    const auto afterCommit = client->execSqlSync("SELECT name FROM t");
    CHECK(afterCommit.size() == 2);

    // commit() requested while an async insert is still queued/in
    // flight must commit after it, not race ahead of it.
    {
        auto asyncTrans = client->newTransaction();
        asyncTrans->execSqlAsync(
            "INSERT INTO t(name) VALUES(?)",
            [](const Result &) {},
            [](const DrogonDbException &) {},
            std::string("async-committed"));
        asyncTrans->commit();
        asyncTrans.reset();
    }
    const auto asyncRows = client->execSqlSync(
        "SELECT name FROM t WHERE name='async-committed'");
    CHECK(asyncRows.size() == 1);

    // REAL columns round-trip at full double precision (the old %f
    // conversion truncated to 6 decimals).
    client->execSqlSync("CREATE TABLE tf(v REAL)");
    client->execSqlSync("INSERT INTO tf(v) VALUES(?)", 1.123456789);
    const auto floatRows = client->execSqlSync("SELECT v FROM tf");
    CHECK(floatRows.size() == 1);
    if (floatRows.size() == 1)
    {
        const double roundTrip = floatRows[0]["v"].as<double>();
        CHECK(std::abs(roundTrip - 1.123456789) < 1e-12);
    }
}
#endif

}  // namespace

std::pair<int, int> runPhase4Tests()
{
    runSection("decompressLimited", decompressLimitedTests);
    runSection("ssrf", ssrfTests);
    runSection("filterFailClosed", filterFailClosedTests);
    runSection("abacValidation", abacValidationTests);
    runSection("jwtPolicy", jwtPolicyTests);
    runSection("headerAndCookie", headerAndCookieTests);
    runSection("range", rangeTests);
    runSection("limiterAndBreaker", limiterAndBreakerTests);
    runSection("cache", cacheTests);
    runSection("schema", schemaTests);
    runSection("passwordAndEncoding", passwordAndEncodingTests);
    runSection("multipartAndUpload", multipartAndUploadTests);
    runSection("jsonDepth", jsonDepthTests);
    runSection("ultrantor", ultrantorTests);
#if USE_SQLITE3
    runSection("ormSqlite", ormSqliteTests);
#else
    std::cout << "phase4: SQLite not compiled in, ORM section skipped\n";
#endif
    return {g_phase4Checks, g_phase4Failures};
}
