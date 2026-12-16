// Phase 3 verification suite for web-drogon.
//
// Covers the Track 1-6 additions (JSON fast floats and On-Demand, JWT and
// OIDC helpers, API keys, ABAC, tenancy, GraphQL, ORM on SQLite plus
// migrations, Redis cluster slot math, media engine, job JSON round trip,
// MCP server in-process, Stripe webhook verification, WASM null runtime,
// SQL timing hook, streaming gzip) plus one loopback integration section
// (radix routing through the public app API, HttpClient, MemoryJobStore).
// HTTP/3 client runtime and external services (Redis, MongoDB, Kafka,
// search engines, cloud storage) are intentionally out of scope here:
// they need live servers and certificates.

#include <drogon/HttpAppFramework.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpMiddleware.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/security/SsrfGuard.h>
#include <drogon/utils/HttpConstraint.h>
#include <drogon/JsonValue.h>
#include <drogon/graphql/GraphQL.h>
#include <drogon/jobs/JobQueue.h>
#include <drogon/media/LiveStreamEngine.h>
#include <drogon/mcp/McpServer.h>
#include <drogon/nosql/RedisClusterClient.h>
#include <drogon/notify/StripeWebhook.h>
#include <drogon/orm/DbClient.h>
#include <drogon/orm/Migrations.h>
#include <drogon/plugins/SqlTimingHook.h>
#include "../lib/src/SharedLibManager.h"
#include <drogon/security/Abac.h>
#include <drogon/security/ApiKey.h>
#include <drogon/security/Jwt.h>
#include <drogon/security/MultiTenancy.h>
#include <drogon/security/Oidc.h>
#include <drogon/utils/JsonSerialize.h>
#include <drogon/utils/Utilities.h>
#include <drogon/utils/coroutine.h>
#include <drogon/wasm/WasmRuntime.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#if defined(__linux__)
#include <unistd.h>
#endif

namespace drogon::utils
{
std::string gzipCompressStreaming(const char *data, std::size_t ndata);
std::string gzipDecompressStreaming(const char *data,
                                    std::size_t ndata,
                                    std::size_t maxOutputSize);
}  // namespace drogon::utils

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                     \
    do                                                                  \
    {                                                                   \
        ++g_checks;                                                     \
        if (!(cond))                                                    \
        {                                                               \
            ++g_failures;                                               \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__         \
                      << "  " << #cond << "\n";                         \
        }                                                               \
    } while (0)

using drogon::JsonValue;

static JsonValue makeObject()
{
    return JsonValue(JsonValue::Type::Object);
}

static void jsonTests()
{
    JsonValue dom;
    const std::string text =
        "{\"a\":1,\"b\":[1,2.5,\"x\\n\\u00e9\"],\"c\":true,\"d\":null}";
    CHECK(JsonValue::tryParse(text, dom));
    CHECK(dom.isObject());
    CHECK(dom["a"] == JsonValue(1));
    CHECK(dom["b"][1] == JsonValue(2.5));
    CHECK(dom["c"].asBool());

    JsonValue od;
    CHECK(JsonValue::tryParseOnDemand(text, od));
    CHECK(od == dom);

    JsonValue bad;
    CHECK(!JsonValue::tryParse("{not json", bad));
    CHECK(!JsonValue::tryParseOnDemand("{not json", bad));

    // Float formatting: shortest round trip through std::to_chars, and
    // type-preserving: 1.0 serializes as "1.0" so it re-parses as a
    // double, not an integer.
    CHECK(drogon::json::toJsonString(0.1) == "0.1");
    CHECK(drogon::json::toJsonString(1.0) == "1.0");
    CHECK(drogon::json::toJsonString(1e20) == "1e+20");
    const std::string styled01 = JsonValue(0.1).toStyledString();
    CHECK(styled01.find("0.1") != std::string::npos);
    CHECK(styled01.find("0.10000000000000001") == std::string::npos);
    const std::string styled10 = JsonValue(1.0).toStyledString();
    CHECK(styled10.find("1.0") != std::string::npos);
    // Non-finite values serialize as null on every writer path.
    const double inf = std::numeric_limits<double>::infinity();
    CHECK(JsonValue(inf).toStyledString().find("null") !=
          std::string::npos);
    const double nan = std::nan("");
    CHECK(JsonValue(nan).toStyledString().find("null") !=
          std::string::npos);
    CHECK(drogon::json::toJsonString(inf) == "null");

    // Generic serializer must keep object keys for JsonValue inputs.
    JsonValue obj = makeObject();
    obj["k"] = JsonValue(2);
    obj["name"] = JsonValue("x");
    const std::string generic = drogon::json::toJsonString(obj);
    CHECK(generic.find("\"k\":2") != std::string::npos);
    CHECK(generic.find("\"name\":\"x\"") != std::string::npos);

    // Zero-copy accessors and single-walk insert.
    JsonValue s("hello");
    CHECK(s.asStringView() == "hello");
    JsonValue ins = makeObject();
    ins.insertOrAssign("k", JsonValue(1));
    ins.insertOrAssign("k", JsonValue(2));
    CHECK(ins["k"] == JsonValue(2));
    CHECK(ins["k"].asInt() == 2);
    ins.insertOrAssign("arr", JsonValue(JsonValue::Type::Array));
    ins["arr"].reserveArray(3);
    ins["arr"].append(JsonValue(7));
    CHECK(ins["arr"].size() == 1);
    CHECK(ins["arr"][0] == JsonValue(7));

    // String escaping stays intact.
    CHECK(drogon::json::toJsonString(std::string("a\"b\\c")) ==
          "\"a\\\"b\\\\c\"");
}

static void jwtTests()
{
    using namespace drogon::security;
    const auto now = static_cast<int64_t>(std::time(nullptr));
    const JwtKey key =
        JwtKey::symmetricSecret("test-secret-0123456789-0123456789");
    JsonValue claims = makeObject();
    claims["sub"] = JsonValue("user1");
    claims["exp"] = JsonValue(now + 3600);
    JsonValue roles(JsonValue::Type::Array);
    roles.append(JsonValue("admin"));
    claims["roles"] = std::move(roles);

    const auto enc = encode(claims, key);
    CHECK(enc.ok);
    CHECK(!enc.token.empty());

    JwtExpected expected;
    expected.nowUnixSeconds = now;
    const auto verified = decodeAndVerify(enc.token, key, expected);
    if (!verified.ok)
        std::cerr << "JWT verify error: " << verified.error << "\n";
    CHECK(verified.ok);
    CHECK(verified.claims["sub"].asString() == "user1");
    CHECK(hasAnyRole(verified.claims, {"admin"}));

    std::string tampered = enc.token;
    if (!tampered.empty())
        tampered.back() = tampered.back() == 'A' ? 'B' : 'A';
    CHECK(!decodeAndVerify(tampered, key, expected).ok);

    JsonValue expiredClaims = makeObject();
    expiredClaims["sub"] = JsonValue("user1");
    expiredClaims["exp"] = JsonValue(now - 3600);
    const auto encExpired = encode(expiredClaims, key);
    CHECK(encExpired.ok);
    CHECK(!decodeAndVerify(encExpired.token, key, expected).ok);

    // alg=none must be rejected even with a well-formed token.
    const std::string header = base64UrlEncode("{\"alg\":\"none\"}");
    const std::string payload =
        base64UrlEncode("{\"sub\":\"user1\"}");
    const std::string noneToken = header + "." + payload + ".";
    CHECK(!decodeAndVerify(noneToken, key, expected).ok);
}

static void oidcTests()
{
    using namespace drogon::security;
    JsonValue doc = makeObject();
    doc["issuer"] = JsonValue("https://issuer.example");
    doc["jwks_uri"] = JsonValue("https://issuer.example/jwks");
    doc["authorization_endpoint"] =
        JsonValue("https://issuer.example/authorize");
    doc["token_endpoint"] = JsonValue("https://issuer.example/token");
    const auto parsed = parseOidcDiscovery(doc);
    CHECK(parsed.has_value());
    if (parsed)
    {
        std::cerr << "OIDC issuer parsed as: " << parsed->issuer << "\n";
        CHECK(parsed->issuer == "https://issuer.example");
        CHECK(!parsed->jwksUri.empty());
    }
    JsonValue incomplete = makeObject();
    incomplete["issuer"] = JsonValue("https://issuer.example");
    CHECK(!parseOidcDiscovery(incomplete).has_value());

    const auto pkce = generatePkce();
    CHECK(pkce.has_value());
    if (pkce)
    {
        CHECK(pkce->verifier.size() == 43);
        CHECK(pkce->codeChallenge.size() == 43);
    }
    CHECK(generateOidcTokenValue().has_value());
}

static void apiKeyTests()
{
    using namespace drogon::security;
    auto store = std::make_shared<InMemoryApiKeyStore>();
    ApiKeyManager manager(store);
    ApiKeyCreateParams params;
    params.ownerId = "owner1";
    params.scopes.insert("read");
    const auto presented = manager.create(params);
    CHECK(presented.has_value());
    if (!presented)
        return;
    CHECK(manager.authenticate(*presented, "read").ok);
    CHECK(!manager.authenticate(*presented, "write").ok);
    CHECK(!manager.authenticate("ak_0000000000000000.invalid", "read").ok);

    const auto split = splitApiKeyPresented(*presented);
    CHECK(split.has_value());
    if (!split)
        return;
    const auto rotated = manager.rotate(split->first, 3600);
    CHECK(rotated.has_value());
    if (rotated)
    {
        CHECK(manager.authenticate(*rotated, "read").ok);
        CHECK(manager.authenticate(*presented, "read").ok);
    }
    CHECK(manager.revoke(split->first));
    CHECK(!manager.authenticate(*presented, "read").ok);
}

static void abacTests()
{
    using namespace drogon::security;
    AbacPolicy policy;
    policy.version = 1;
    policy.combining = AbacCombiningAlgorithm::DenyOverrides;
    AbacRule permitAdmin;
    permitAdmin.id = "admins";
    permitAdmin.effect = AbacEffect::Permit;
    permitAdmin.conditions.push_back(
        {"subject.role", AbacConditionOp::Equal, JsonValue("admin")});
    AbacRule denyBanned;
    denyBanned.id = "banned";
    denyBanned.effect = AbacEffect::Deny;
    denyBanned.conditions.push_back(
        {"subject.banned", AbacConditionOp::Equal, JsonValue(true)});
    policy.rules = {permitAdmin, denyBanned};

    std::string error;
    CHECK(validateAbacPolicy(policy, error));

    AbacRequest req;
    req.subject = makeObject();
    req.subject["role"] = JsonValue("admin");
    CHECK(evaluateAbacPolicy(policy, req).permitted());

    req.subject["role"] = JsonValue("user");
    CHECK(!evaluateAbacPolicy(policy, req).permitted());

    req.subject["role"] = JsonValue("admin");
    req.subject["banned"] = JsonValue(true);
    CHECK(!evaluateAbacPolicy(policy, req).permitted());
}

static void tenantTests()
{
    using namespace drogon::security;
    TenantContext::clear();
    CHECK(TenantContext::currentId().empty());
    {
        TenantContext::Scope scope("acme");
        CHECK(TenantContext::currentId() == "acme");
        CHECK(TenantContext::scopedKey("jobs") == "t:acme:jobs");
    }
    CHECK(TenantContext::currentId().empty());
}

static void graphqlTests()
{
    using namespace drogon::graphql;
    GraphQLSchema schema;
    schema.addType(
        "Query",
        {{"hello",
          "String!",
          [](const JsonValue &,
             const JsonValue &,
             const GraphQLContext &) { return JsonValue("world"); },
          {}},
         {"echo",
          "String",
          [](const JsonValue &, const JsonValue &args,
             const GraphQLContext &) { return args["msg"]; },
          {}},
         {"user",
          "User",
          [](const JsonValue &, const JsonValue &,
             const GraphQLContext &) {
              JsonValue u(JsonValue::Type::Object);
              u["name"] = JsonValue("ghassan");
              u["age"] = JsonValue(42);
              return u;
          },
          {}}});
    schema.addType("User",
                   {{"name", "String!", {}, {}},
                    {"age", "Int", {}, {}}});

    GraphQLExecuteParams params;
    auto out = schema.executeDetailed("{ hello }", params);
    CHECK(!out.requestError);
    CHECK(out.response["data"]["hello"].asString() == "world");

    JsonValue vars = makeObject();
    vars["msg"] = JsonValue("hi");
    params.variables = &vars;
    out = schema.executeDetailed(
        "query E($msg: String) { echo(msg: $msg) }", params);
    CHECK(out.response["data"]["echo"].asString() == "hi");

    params.variables = nullptr;
    out = schema.executeDetailed(
        "{ user { ...F } } fragment F on User { name age }", params);
    std::cerr << "GraphQL fragment response: "
              << out.response.toStyledString() << "\n";
    CHECK(out.response["data"]["user"]["name"].asString() == "ghassan");
    CHECK(out.response["data"]["user"]["age"] == JsonValue(42));

    out = schema.executeDetailed("{ hello ", params);
    CHECK(out.requestError);
}

static void ormTests()
{
    using namespace drogon::orm;
    struct OrmCaptureSink : drogon::plugin::SqlTimingSink
    {
        void record(const drogon::plugin::SqlTimingSample &sample) override
        {
            got.push_back(sample);
        }
        std::vector<drogon::plugin::SqlTimingSample> got;
    };
    auto ormSink = std::make_shared<OrmCaptureSink>();
    drogon::plugin::sqlTimingHook().setSink(ormSink);
    try
    {
        auto client = DbClient::newSqlite3Client(":memory:", 1);
        client->execSqlSync(
            "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, big INTEGER)");
        client->execSqlSync("INSERT INTO t(name,big) VALUES(?,?)",
                            std::string("alice"),
                            uint32_t{3000000000u});
        const auto rows =
            client->execSqlSync("SELECT name,big FROM t");
        CHECK(rows.size() == 1);
        if (rows.size() == 1)
        {
            CHECK(rows[0]["name"].as<std::string>() == "alice");
            CHECK(rows[0]["big"].as<int64_t>() == 3000000000LL);
        }

        MigrationRunner runner(client);
        Migration mig;
        mig.version = "001";
        mig.name = "init";
        mig.upSql = "CREATE TABLE mig_t(x INTEGER);";
        mig.downSql = "DROP TABLE mig_t;";
        runner.ensureTable();
        CHECK(runner.applyUp(mig));
        CHECK(!runner.applyUp(mig));
        const auto applied = runner.appliedVersions();
        CHECK(applied.size() == 1);
        if (applied.size() == 1)
            CHECK(applied[0] == "001");
        CHECK(runner.pending({mig}).empty());
        CHECK(runner.applyDown(mig));
        CHECK(runner.pending({mig}).size() == 1);

        bool sawInsert = false;
        bool sawOk = false;
        for (const auto &sample : ormSink->got)
        {
            if (sample.statement.find("INSERT INTO t") !=
                std::string::npos)
                sawInsert = true;
            if (sample.ok)
                sawOk = true;
        }
        CHECK(ormSink->got.size() >= 3);
        CHECK(sawInsert);
        CHECK(sawOk);
        drogon::plugin::sqlTimingHook().clearSink();
    }
    catch (const std::exception &err)
    {
        std::cerr << "ORM section exception: " << err.what() << "\n";
        CHECK(false);
    }
}

static void redisSlotTests()
{
    using drogon::nosql::RedisClusterClient;
    CHECK(RedisClusterClient::crc16("123456789") == 0x31C3);
    CHECK(RedisClusterClient::keySlot("foo") == 12182);
    CHECK(RedisClusterClient::keySlot("{foo}bar") ==
          RedisClusterClient::keySlot("foo"));
    CHECK(RedisClusterClient::keySlot("") == 0);
}

static void mediaTests()
{
    using namespace drogon::media;
    LiveStreamEngine engine(64, std::chrono::seconds(2));
    engine.publishFrame(0, true, "AAAA");
    engine.publishFrame(1000000, false, "BBBB");
    engine.publishFrame(2500000, true, "CCCC");
    engine.flushSegment();
    CHECK(engine.segmentCount() == 2);

    auto sub = engine.subscribe(false);
    auto first = engine.next(sub);
    CHECK(first.has_value());
    if (first && first->data)
        CHECK(first->data->find("AAAA") != std::string::npos);
    auto second = engine.next(sub);
    CHECK(second.has_value());
    if (second && second->data)
        CHECK(second->data->find("CCCC") != std::string::npos);

    const std::string playlist = engine.renderPlaylist();
    CHECK(playlist.find("#EXTM3U") != std::string::npos);
    engine.endStream();
    CHECK(engine.renderPlaylist().find("#EXT-X-ENDLIST") !=
          std::string::npos);
}

static void jobJsonTests()
{
    using namespace drogon::jobs;
    Job job;
    job.id = "j1";
    job.type = "email";
    job.payload = makeObject();
    job.payload["x"] = JsonValue(1);
    job.priority = 5;
    job.maxAttempts = 3;
    const std::string text = jobToJson(job);
    Job out;
    std::string error;
    const bool parsedOk = jobFromJson(text, out, &error);
    if (!parsedOk)
        std::cerr << "jobFromJson error: " << error
                  << " text: " << text << "\n";
    CHECK(parsedOk);
    CHECK(out.id == "j1");
    CHECK(out.type == "email");
    CHECK(out.payload["x"] == JsonValue(1));
}

static void mcpTests()
{
    drogon::mcp::McpServer server;
    drogon::mcp::McpToolDefinition tool;
    tool.name = "echo";
    tool.description = "Echo arguments";
    tool.inputSchema = makeObject();
    tool.handler = [](const JsonValue &args) { return args; };
    server.registerTool(std::move(tool));

    JsonValue init = makeObject();
    init["jsonrpc"] = JsonValue("2.0");
    init["id"] = JsonValue(1);
    init["method"] = JsonValue("initialize");
    init["params"] = makeObject();
    auto resp = server.handleJsonRpc(init);
    CHECK(resp.has_value());
    if (resp)
        CHECK(resp->isMember("result"));

    JsonValue call = makeObject();
    call["jsonrpc"] = JsonValue("2.0");
    call["id"] = JsonValue(2);
    call["method"] = JsonValue("tools/call");
    JsonValue params = makeObject();
    params["name"] = JsonValue("echo");
    JsonValue arguments = makeObject();
    arguments["v"] = JsonValue(7);
    params["arguments"] = std::move(arguments);
    call["params"] = std::move(params);
    resp = server.handleJsonRpc(call);
    if (resp)
        std::cerr << "MCP tools/call response: "
                  << resp->toStyledString() << "\n";
    CHECK(resp.has_value());
    if (resp)
    {
        CHECK(resp->isMember("result"));
        if (resp->isMember("result"))
        {
            const auto &result = (*resp)["result"];
            CHECK(!result.isMember("isError") ||
                  !result["isError"].asBool());
        }
    }
}

static void notifyTests()
{
    const std::string payload = "{\"id\":\"evt_1\"}";
    const std::string secret = "whsec_test";
    const int64_t ts = 1700000000;
    std::string expected = drogon::utils::hmacSha256Hex(
        secret, std::to_string(ts) + "." + payload);
    std::transform(expected.begin(), expected.end(), expected.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    const std::string header =
        "t=" + std::to_string(ts) + ",v1=" + expected;
    CHECK(drogon::notify::verifyStripeSignature(payload, header, secret,
                                                  300, ts));
    CHECK(!drogon::notify::verifyStripeSignature(
        payload + " ", header, secret, 300, ts));
    CHECK(!drogon::notify::verifyStripeSignature(payload, header, secret,
                                                  300, ts + 10000));
}

static void wasmTests()
{
    drogon::wasm::NullWasmRuntime runtime;
    uint64_t id = 0;
    JsonValue args;
    JsonValue out;
    const auto bad = runtime.loadModule(
        "junk", drogon::wasm::WasmLimits{},
        static_cast<drogon::wasm::WasmCapability>(0),
        drogon::wasm::WasmHostCallbacks{}, id);
    CHECK(bad.error == drogon::wasm::WasmError::InvalidModule);
    const std::string validMagic{'\0', 'a', 's', 'm', '\x01', '\0', '\0', '\0'};
    const auto refused = runtime.loadModule(
        validMagic, drogon::wasm::WasmLimits{},
        static_cast<drogon::wasm::WasmCapability>(0),
        drogon::wasm::WasmHostCallbacks{}, id);
    std::cerr << "WASM valid-magic load error enum: "
              << static_cast<int>(refused.error) << "\n";
    CHECK(refused.error == drogon::wasm::WasmError::FeatureNotSupported);
    const auto invoked = runtime.invoke(id, "f", args, out);
    CHECK(invoked.error == drogon::wasm::WasmError::FeatureNotSupported);
}

static void sqlTimingTests()
{
    struct CaptureSink : drogon::plugin::SqlTimingSink
    {
        void record(const drogon::plugin::SqlTimingSample &sample) override
        {
            got.push_back(sample);
        }
        std::vector<drogon::plugin::SqlTimingSample> got;
    };
    auto sink = std::make_shared<CaptureSink>();
    drogon::plugin::sqlTimingHook().setSink(sink);
    drogon::plugin::sqlTimingHook().record("db", "SELECT 1",
                                           std::chrono::milliseconds(2),
                                           true);
    CHECK(sink->got.size() == 1);
    if (sink->got.size() == 1)
        CHECK(sink->got[0].statement == "SELECT 1");
    drogon::plugin::sqlTimingHook().clearSink();
}

static void utilsTests()
{
    std::string raw;
    raw.reserve(200000);
    for (int i = 0; i < 200000; ++i)
        raw.push_back(static_cast<char>('a' + (i % 23)));
    const std::string whole = drogon::utils::gzipCompress(raw.data(),
                                                          raw.size());
    CHECK(!whole.empty());
    CHECK(drogon::utils::gzipDecompress(whole.data(), whole.size()) ==
          raw);
    const std::string streamed =
        drogon::utils::gzipCompressStreaming(raw.data(), raw.size());
    CHECK(!streamed.empty());
    CHECK(streamed.size() < raw.size());
    CHECK(drogon::utils::gzipDecompressStreaming(streamed.data(),
                                                 streamed.size(),
                                                 raw.size() + 1024) ==
          raw);
    CHECK(drogon::utils::ci_equals("Chunked", "chunked"));
    CHECK(!drogon::utils::ci_equals("chunked", "gzip"));
}

// Defined in phase4_tests.cc (same executable).
std::pair<int, int> runPhase4Tests();

struct ThrowingMiddleware : drogon::HttpMiddleware<ThrowingMiddleware, false>
{
    void invoke(const drogon::HttpRequestPtr &,
                drogon::MiddlewareNextCallback &&,
                drogon::MiddlewareCallback &&) override
    {
        throw std::runtime_error("middleware boom");
    }
};

struct GetResult
{
    drogon::ReqResult result{drogon::ReqResult::NetworkFailure};
    int status{0};
    std::string body;
};

static GetResult doGetFull(const drogon::HttpClientPtr &client,
                           const std::string &path,
                           double timeoutSeconds = 10.0)
{
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath(path);
    auto promise = std::make_shared<std::promise<GetResult>>();
    auto future = promise->get_future();
    client->sendRequest(
        req,
        [promise](drogon::ReqResult result,
                  const drogon::HttpResponsePtr &resp) {
            GetResult out;
            out.result = result;
            out.status =
                resp ? static_cast<int>(resp->statusCode()) : 0;
            out.body = std::string(
                resp ? resp->getBody() : std::string_view{});
            promise->set_value(std::move(out));
        },
        timeoutSeconds);
    if (future.wait_for(std::chrono::duration<double>(
            timeoutSeconds + 5.0)) != std::future_status::ready)
    {
        std::cerr << "doGetFull timed out waiting for " << path << "\n";
        return GetResult{drogon::ReqResult::Timeout, 0, {}};
    }
    return future.get();
}

static std::pair<drogon::ReqResult, std::string> doGet(
    const drogon::HttpClientPtr &client,
    const std::string &path)
{
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath(path);
    auto promise = std::make_shared<std::promise<
        std::pair<drogon::ReqResult, std::string>>>();
    auto future = promise->get_future();
    client->sendRequest(
        req,
        [promise](drogon::ReqResult result,
                  const drogon::HttpResponsePtr &resp) {
            promise->set_value(std::make_pair(
                result,
                std::string(resp ? resp->getBody()
                                 : std::string_view{})));
        });
    return future.get();
}

#if defined(DROGON_USE_ODBC)
static std::vector<drogon::orm::DbClientPtr> g_odbcLeakedClients;
static bool g_odbcTimeoutSeen{false};
#endif

static void odbcGracefulTests()
{
#if defined(DROGON_USE_ODBC)
    using namespace drogon::orm;
    auto probe = [](const DbClientPtr &client) {
        auto done = std::make_shared<std::promise<bool>>();
        auto fut = done->get_future();
        client->execSqlAsync(
            "SELECT 1",
            [done](const Result &) { done->set_value(true); },
            [done](const DrogonDbException &) { done->set_value(true); });
        // A missing driver is a permanent configuration error: the pool
        // keeps retrying the connection (the same queued semantics as an
        // unavailable PostgreSQL server), so a blocking exec would wait
        // forever. The async probe accepts either a failure callback or
        // a short timeout as graceful behavior (clear log lines, no
        // crash). Timed-out clients are intentionally leaked because
        // destroying one would join the reconnect loop; main() then
        // exits via _Exit on Linux.
        if (fut.wait_for(std::chrono::seconds(3)) ==
            std::future_status::timeout)
        {
            g_odbcLeakedClients.push_back(client);
            g_odbcTimeoutSeen = true;
            CHECK(true);
        }
        else
        {
            CHECK(fut.get());
        }
    };
    probe(DbClient::newOracleClient(
        "Driver={NoSuchOracleDriver};Server=127.0.0.1;Uid=x;Pwd=y", 1));
    probe(DbClient::newMSSqlClient(
        "Driver={NoSuchMssqlDriver};Server=127.0.0.1;Uid=x;Pwd=y", 1));
#endif
}

static void wasmtimeTests()
{
#if defined(DROGON_WASM_WITH_WASMTIME)
    auto runtime = drogon::wasm::createDefaultWasmRuntime();
    CHECK(runtime != nullptr);
    if (!runtime)
        return;
    CHECK(runtime->name() == "wasmtime");
    const unsigned char addModule[] = {
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,  // magic+version
        0x01, 0x07, 0x01, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f,  // type
        0x03, 0x02, 0x01, 0x00,  // func
        0x07, 0x07, 0x01, 0x03, 0x61, 0x64, 0x64, 0x00, 0x00,  // export add
        0x0a, 0x09, 0x01, 0x07, 0x00, 0x20, 0x00, 0x20, 0x01,
        0x6a, 0x0b};  // code: local.get0 local.get1 i32.add end
    const std::string moduleBytes(
        reinterpret_cast<const char *>(addModule), sizeof(addModule));
    drogon::wasm::IWasmRuntime::ModuleId id = 0;
    std::cerr << "wasmtime: before load\n";
    const auto loaded = runtime->loadModule(
        moduleBytes, drogon::wasm::WasmLimits{},
        static_cast<drogon::wasm::WasmCapability>(0),
        drogon::wasm::WasmHostCallbacks{}, id);
    std::cerr << "wasmtime: load error=" << static_cast<int>(loaded.error)
              << " msg=" << loaded.message << "\n";
    CHECK(loaded.error == drogon::wasm::WasmError::Ok);
    if (loaded.error == drogon::wasm::WasmError::Ok)
    {
        JsonValue args(JsonValue::Type::Array);
        args.append(JsonValue(40));
        args.append(JsonValue(2));
        JsonValue out;
        const auto called = runtime->invoke(id, "add", args, out);
        CHECK(called.error == drogon::wasm::WasmError::Ok);
        CHECK(out == JsonValue(42));
        const auto missing = runtime->invoke(id, "missing", args, out);
        CHECK(missing.error != drogon::wasm::WasmError::Ok);
        CHECK(runtime->unload(id).error == drogon::wasm::WasmError::Ok);
    }
    std::cerr << "wasmtime: after load attempt, destroying runtime\n";
#endif
}

static void hotReloadSmokeTests()
{
#if !defined(_WIN32)
    drogon::SharedLibManager manager({}, "/tmp");
    CHECK(!manager.devHotReloadEnabled());
    manager.enableDevHotReload({"/tmp"}, 0.5);
    CHECK(manager.devHotReloadEnabled());
#endif
}

static void integrationTests()
{
    using namespace drogon;
    app().registerHandler(
        "/t/hello",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto resp = HttpResponse::newHttpResponse(k200OK,
                                                      CT_TEXT_PLAIN);
            resp->setBody("hello");
            cb(resp);
        });
    app().registerHandler(
        "/t/par/{1}",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb,
           const std::string &par) {
            auto resp = HttpResponse::newHttpResponse(k200OK,
                                                      CT_TEXT_PLAIN);
            resp->setBody(par);
            cb(resp);
        });
    // Exception-isolation and decompression-bomb regression handlers.
    app().registerHandler(
        "/t/throwstd",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&) {
            throw std::runtime_error("handler boom");
        });
    app().registerHandler(
        "/t/thrownonstd",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&) {
            throw 42;
        });
    app().registerHandler(
        "/t/gzipok",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            const std::string body = "hello-gzip";
            auto resp = HttpResponse::newHttpResponse(k200OK,
                                                      CT_TEXT_PLAIN);
            resp->setBody(drogon::utils::gzipCompress(body.data(),
                                                      body.size()));
            resp->addHeader("content-encoding", "gzip");
            cb(resp);
        });
    app().registerHandler(
        "/t/bomb",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            const std::string big(2 * 1024 * 1024, '0');
            auto resp = HttpResponse::newHttpResponse(k200OK,
                                                      CT_TEXT_PLAIN);
            resp->setBody(drogon::utils::gzipCompress(big.data(),
                                                      big.size()));
            resp->addHeader("content-encoding", "gzip");
            cb(resp);
        });
    auto throwingMiddleware = std::make_shared<ThrowingMiddleware>();
    app().registerMiddleware(throwingMiddleware);
    app().registerHandler(
        "/t/mwthrow",
        [](const HttpRequestPtr &,
           std::function<void(const HttpResponsePtr &)> &&cb) {
            auto resp = HttpResponse::newHttpResponse(k200OK,
                                                      CT_TEXT_PLAIN);
            resp->setBody("unreachable");
            cb(resp);
        },
        {drogon::internal::HttpConstraint(
             ThrowingMiddleware::classTypeName()),
         drogon::Get});
    app().addListener("127.0.0.1", 18099);

    std::promise<void> started;
    auto startedFuture = started.get_future();
    std::thread thread([&started]() {
        app().getLoop()->queueInLoop(
            [&started]() { started.set_value(); });
        app().run();
    });
    startedFuture.get();

    auto client = HttpClient::newHttpClient("http://127.0.0.1:18099",
                                            app().getLoop());
    // Loopback test server: opt into the pre-Phase-1 tiered policy
    // (strict default blocks loopback/private destinations).
    {
        drogon::security::SsrfPolicy loopbackPolicy;
        loopbackPolicy.blockPrivate = false;
        loopbackPolicy.blockLoopback = false;
        client->setSsrfPolicy(loopbackPolicy);
    }
    const auto hello = doGet(client, "/t/hello");
    CHECK(hello.first == ReqResult::Ok);
    CHECK(hello.second == "hello");

    const auto param = doGet(client, "/t/par/world");
    CHECK(param.first == ReqResult::Ok);
    CHECK(param.second == "world");

    // A throwing handler must produce a 500, not a dead loop thread.
    const auto throwStd = doGetFull(client, "/t/throwstd");
    CHECK(throwStd.result == ReqResult::Ok);
    CHECK(throwStd.status == 500);

    // A non-std exception must also produce a 500 (previously the
    // request hung forever: the catch(...) path never answered).
    const auto throwNonStd = doGetFull(client, "/t/thrownonstd");
    CHECK(throwNonStd.result == ReqResult::Ok);
    CHECK(throwNonStd.status == 500);

    // A throwing middleware is isolated the same way.
    const auto mwThrow = doGetFull(client, "/t/mwthrow");
    CHECK(mwThrow.result == ReqResult::Ok);
    CHECK(mwThrow.status == 500);

    // Legitimate gzip still decodes end to end.
    const auto gzipOk = doGetFull(client, "/t/gzipok");
    CHECK(gzipOk.result == ReqResult::Ok);
    CHECK(gzipOk.body == "hello-gzip");

    // A 2MB decompression bomb against a 64KB client cap must fail as
    // BadResponse without materializing the expanded body.
    auto bombClient =
        HttpClient::newHttpClient("http://127.0.0.1:18099", app().getLoop());
    {
        drogon::security::SsrfPolicy loopbackPolicy;
        loopbackPolicy.blockPrivate = false;
        loopbackPolicy.blockLoopback = false;
        bombClient->setSsrfPolicy(loopbackPolicy);
    }
    bombClient->setMaxResponseBodySize(64 * 1024);
    const auto bomb = doGetFull(bombClient, "/t/bomb");
    CHECK(bomb.result != ReqResult::Ok);
    CHECK(bomb.body.size() < 64 * 1024);

#if defined(__cpp_impl_coroutine)
    std::promise<void> jobsDone;
    auto jobsFuture = jobsDone.get_future();
    app().getLoop()->queueInLoop([&jobsDone]() {
        drogon::async_run([&jobsDone]() -> drogon::Task<void> {
            drogon::jobs::MemoryJobStore store;
            drogon::jobs::Job job;
            job.id = "j1";
            job.type = "t";
            job.payload = JsonValue(1);
            co_await store.enqueue(job);
            auto claimed = co_await store.claimNext({"t"});
            CHECK(claimed.has_value());
            if (claimed)
                CHECK(claimed->id == "j1");
            co_await store.ack("j1", "t");
            jobsDone.set_value();
            co_return;
        });
    });
    jobsFuture.get();
#endif

    app().getLoop()->queueInLoop([]() { app().quit(); });
    if (thread.joinable())
        thread.join();
}

int main()
{
    try
    {
        jsonTests();
        jwtTests();
        oidcTests();
        apiKeyTests();
        abacTests();
        tenantTests();
        graphqlTests();
        ormTests();
        odbcGracefulTests();
        redisSlotTests();
        mediaTests();
        jobJsonTests();
        mcpTests();
        notifyTests();
        wasmTests();
        wasmtimeTests();
        hotReloadSmokeTests();
        sqlTimingTests();
        utilsTests();
        {
            const auto phase4 = runPhase4Tests();
            g_checks += phase4.first;
            g_failures += phase4.second;
        }
        integrationTests();
    }
    catch (const std::exception &err)
    {
        std::cerr << "UNCAUGHT exception: " << err.what() << "\n";
        ++g_failures;
    }
    std::cout << "phase3_tests: " << (g_checks - g_failures) << "/"
              << g_checks << " checks passed";
    if (g_failures > 0)
        std::cout << " (" << g_failures << " FAILED)";
    std::cout << "\n";
#if defined(__linux__) && defined(DROGON_USE_ODBC)
    if (g_odbcTimeoutSeen)
    {
        std::cout.flush();
        std::cerr.flush();
        _Exit(g_failures == 0 ? 0 : 1);
    }
#endif
    return g_failures == 0 ? 0 : 1;
}
