#include <drogon/HttpAppFramework.h>
#include <drogon/HttpClient.h>
#include <drogon/plugins/WasmPlugin.h>
#include <drogon/security/SsrfGuard.h>

#include <ultrantor/utils/Logger.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <utility>

using namespace drogon;
using namespace drogon::plugin;

namespace
{
constexpr std::size_t kMaxModuleBytes = 64 * 1024 * 1024;
constexpr std::size_t kMaxNameLength = 64;
constexpr std::size_t kMaxExportLength = 128;
constexpr std::size_t kDefaultWorkers = 2;
constexpr std::size_t kMaxWorkers = 16;
constexpr std::size_t kMaxKvKeyBytes = 4096;
constexpr std::size_t kMaxKvValueBytes = 1024 * 1024;
constexpr std::size_t kMaxKvTotalBytes = 32 * 1024 * 1024;
constexpr std::size_t kMaxFetchUrlBytes = 8192;
constexpr std::size_t kMaxFetchBodyBytes = 16 * 1024 * 1024;
constexpr double kFetchTimeoutSeconds = 10.0;
constexpr std::size_t kMaxFetchClients = 32;

bool isValidRouteSegment(const std::string &value, std::size_t maxLength)
{
    if (value.empty() || value.size() > maxLength)
    {
        return false;
    }
    for (const char c : value)
    {
        const bool allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                             (c >= '0' && c <= '9') || c == '_' || c == '-' ||
                             c == '.';
        if (!allowed)
        {
            return false;
        }
    }
    return true;
}

bool readWholeFile(const std::string &path, std::string &out, std::string &errorOut)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        errorOut = "cannot open the file";
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size < 0)
    {
        errorOut = "cannot determine the file size";
        return false;
    }
    if (static_cast<std::size_t>(size) > kMaxModuleBytes)
    {
        errorOut = "file exceeds the " + std::to_string(kMaxModuleBytes) +
                   "-byte cap";
        return false;
    }
    out.clear();
    if (size > 0)
    {
        out.assign(static_cast<std::size_t>(size), '\0');
        file.read(out.data(), size);
        const std::streamsize bytesRead = file.gcount();
        if (bytesRead < 0)
        {
            errorOut = "read error";
            return false;
        }
        out.resize(static_cast<std::size_t>(bytesRead));
    }
    return true;
}

HttpResponsePtr makeJsonError(HttpStatusCode status,
                              const std::string &code,
                              const std::string &message)
{
    JsonValue body(JsonValue::Type::Object);
    body["error"] = JsonValue(message);
    body["code"] = JsonValue(code);
    auto resp = HttpResponse::newHttpJsonResponse(std::move(body));
    resp->setStatusCode(status);
    resp->addHeader("Cache-Control", "no-store");
    return resp;
}

HttpStatusCode mapWasmErrorToHttp(wasm::WasmError error)
{
    switch (error)
    {
        case wasm::WasmError::NotFound:
            return k404NotFound;
        case wasm::WasmError::CapabilityDenied:
            return k403Forbidden;
        case wasm::WasmError::FeatureNotSupported:
            return k501NotImplemented;
        case wasm::WasmError::Trap:
        case wasm::WasmError::HostError:
        case wasm::WasmError::InvalidModule:
        default:
            return k500InternalServerError;
    }
}

std::string toLowerAscii(std::string value)
{
    std::transform(value.begin(),
                   value.end(),
                   value.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    return value;
}
}

WasmPlugin::WasmPlugin() = default;

WasmPlugin::~WasmPlugin() = default;

std::string WasmPlugin::runtimeName() const
{
    return runtime_ ? runtime_->name() : std::string();
}

std::size_t WasmPlugin::moduleCount() const
{
    std::lock_guard<std::mutex> lock(modulesMutex_);
    return modules_.size();
}

void WasmPlugin::initAndStart(const JsonValue &config)
{
    if (enabled_.load())
    {
        LOG_WARN << "WasmPlugin: initAndStart called twice; ignoring";
        return;
    }
    if (!config.isObject())
    {
        LOG_ERROR << "WasmPlugin: the config must be a JSON object; the "
                     "plugin stays disabled";
        return;
    }
    if (config.isMember("base_path"))
    {
        const auto &value = config["base_path"];
        if (!value.isString())
        {
            LOG_ERROR << "WasmPlugin: 'base_path' must be a string; using "
                         "'/wasm'";
        }
        else
        {
            auto path = value.asString();
            if (path.empty())
            {
                path = "/wasm";
            }
            if (path.front() != '/')
            {
                path.insert(path.begin(), '/');
            }
            while (path.size() > 1 && path.back() == '/')
            {
                path.pop_back();
            }
            if (path.size() > 1 &&
                path.find_first_of("{} \t") != std::string::npos)
            {
                LOG_ERROR << "WasmPlugin: 'base_path' contains invalid "
                             "characters; using '/wasm'";
                path = "/wasm";
            }
            else
            {
                basePath_ = path;
            }
        }
    }
    std::size_t workerCount = kDefaultWorkers;
    if (config.isMember("workers"))
    {
        const auto &value = config["workers"];
        if (!value.isNumeric())
        {
            LOG_ERROR << "WasmPlugin: 'workers' must be a number; using "
                      << kDefaultWorkers;
        }
        else if (!value.isIntegral() || value.asInt64() < 1)
        {
            LOG_WARN << "WasmPlugin: 'workers' must be a positive integer; "
                        "using "
                     << kDefaultWorkers;
        }
        else
        {
            workerCount = static_cast<std::size_t>(
                std::min<std::int64_t>(value.asInt64(),
                                       static_cast<std::int64_t>(kMaxWorkers)));
        }
    }

    runtime_ = wasm::createDefaultWasmRuntime();
    if (!runtime_)
    {
        LOG_ERROR << "WasmPlugin: no wasm runtime is available; the plugin "
                     "stays disabled";
        return;
    }
    if (runtime_->name() == "null")
    {
        LOG_WARN << "WasmPlugin: the wasm runtime is the null fallback (the "
                    "build lacks DROGON_USE_WASMTIME); module loads will "
                    "report feature_not_supported";
    }
    workers_ = std::make_shared<ultrantor::ConcurrentTaskQueue>(
        workerCount, "wasm-plugin");

    if (!config.isMember("modules"))
    {
        LOG_WARN << "WasmPlugin: no 'modules' configured; the plugin "
                    "registers no routes";
    }
    else if (!config["modules"].isArray())
    {
        LOG_ERROR << "WasmPlugin: 'modules' must be an array";
    }
    else
    {
        for (const auto &entry : config["modules"])
        {
            loadModuleFromConfig(entry);
        }
    }
    enabled_.store(true);
    LOG_INFO << "WasmPlugin: base_path=" << basePath_
             << " runtime=" << runtime_->name() << " workers=" << workerCount
             << " modules=" << moduleCount();
}

wasm::WasmCapability WasmPlugin::parseCapabilities(const JsonValue &entry)
{
    wasm::WasmCapability capabilities = wasm::WasmCapability::None;
    if (!entry.isMember("capabilities"))
    {
        return capabilities;
    }
    const auto &value = entry["capabilities"];
    if (!value.isArray())
    {
        LOG_ERROR << "WasmPlugin: 'capabilities' must be an array; ignoring";
        return capabilities;
    }
    for (const auto &item : value)
    {
        if (!item.isString())
        {
            LOG_ERROR << "WasmPlugin: capability entries must be strings; "
                         "skipping one";
            continue;
        }
        const std::string name = item.asString();
        if (name == "log")
        {
            capabilities |= wasm::WasmCapability::Log;
        }
        else if (name == "http_get")
        {
            capabilities |= wasm::WasmCapability::HttpGet;
        }
        else if (name == "kv_read")
        {
            capabilities |= wasm::WasmCapability::KvRead;
        }
        else if (name == "kv_put")
        {
            capabilities |= wasm::WasmCapability::KvPut;
        }
        else if (name == "clock")
        {
            capabilities |= wasm::WasmCapability::Clock;
        }
        else
        {
            LOG_ERROR << "WasmPlugin: unknown capability '" << name
                      << "'; ignoring it";
        }
    }
    return capabilities;
}

wasm::WasmLimits WasmPlugin::parseLimits(const JsonValue &entry)
{
    wasm::WasmLimits limits;
    // Default guest memory cap. A zero maxMemoryBytes makes the
    // wasmtime store limiter unlimited, so without this default a
    // malicious module could grow its linear memory until the host is
    // exhausted (fuel/epoch limits bound CPU, not RSS). Operators can
    // raise or remove the cap with limits.max_memory_bytes; an
    // explicit 0 still means "unlimited".
    limits.maxMemoryBytes = 64 * 1024 * 1024;
    if (!entry.isMember("limits"))
    {
        return limits;
    }
    const auto &value = entry["limits"];
    if (!value.isObject())
    {
        LOG_ERROR << "WasmPlugin: 'limits' must be an object; using defaults";
        return limits;
    }
    if (value.isMember("max_memory_bytes"))
    {
        const auto &field = value["max_memory_bytes"];
        if (field.isUInt64())
        {
            limits.maxMemoryBytes = static_cast<std::size_t>(field.asUInt64());
        }
        else if (field.isInt64() && field.asInt64() >= 0)
        {
            limits.maxMemoryBytes = static_cast<std::size_t>(field.asInt64());
        }
        else
        {
            LOG_ERROR << "WasmPlugin: 'limits.max_memory_bytes' must be a "
                         "non-negative integer; ignoring it";
        }
    }
    if (value.isMember("max_instructions"))
    {
        const auto &field = value["max_instructions"];
        if (field.isUInt64())
        {
            limits.maxInstructions = field.asUInt64();
        }
        else if (field.isInt64() && field.asInt64() >= 0)
        {
            limits.maxInstructions = static_cast<uint64_t>(field.asInt64());
        }
        else
        {
            LOG_ERROR << "WasmPlugin: 'limits.max_instructions' must be a "
                         "non-negative integer; ignoring it";
        }
    }
    if (value.isMember("timeout_ms"))
    {
        const auto &field = value["timeout_ms"];
        if (field.isUInt64())
        {
            limits.timeoutMs = field.asUInt64() > 0xFFFFFFFFull
                                   ? 0xFFFFFFFFu
                                   : static_cast<uint32_t>(field.asUInt64());
        }
        else if (field.isInt64() && field.asInt64() >= 0)
        {
            limits.timeoutMs = static_cast<uint32_t>(
                std::min<std::int64_t>(field.asInt64(), 0xFFFFFFFFll));
        }
        else
        {
            LOG_ERROR << "WasmPlugin: 'limits.timeout_ms' must be a "
                         "non-negative integer; ignoring it";
        }
    }
    return limits;
}

void WasmPlugin::loadModuleFromConfig(const JsonValue &entry)
{
    if (!entry.isObject())
    {
        LOG_ERROR << "WasmPlugin: a module entry must be a JSON object";
        return;
    }
    std::string name;
    if (!entry.isMember("name") || !entry["name"].isString() ||
        !isValidRouteSegment(entry["name"].asString(), kMaxNameLength))
    {
        LOG_ERROR << "WasmPlugin: a module entry needs a 'name' made of "
                     "[A-Za-z0-9_.-] (1.."
                  << kMaxNameLength << " chars)";
        return;
    }
    name = entry["name"].asString();
    {
        std::lock_guard<std::mutex> lock(modulesMutex_);
        for (const auto &existing : modules_)
        {
            if (existing.name == name)
            {
                LOG_ERROR << "WasmPlugin: duplicate module name '" << name
                          << "'";
                return;
            }
        }
    }
    std::string exportName;
    if (!entry.isMember("export") || !entry["export"].isString() ||
        !isValidRouteSegment(entry["export"].asString(), kMaxExportLength))
    {
        LOG_ERROR << "WasmPlugin: module '" << name
                  << "' needs an 'export' name made of [A-Za-z0-9_.-] (1.."
                  << kMaxExportLength << " chars)";
        return;
    }
    exportName = entry["export"].asString();
    if (!entry.isMember("path") || !entry["path"].isString() ||
        entry["path"].asString().empty())
    {
        LOG_ERROR << "WasmPlugin: module '" << name
                  << "' needs a 'path' to a .wasm file";
        return;
    }
    const std::string path = entry["path"].asString();

    std::string bytes;
    std::string readError;
    if (!readWholeFile(path, bytes, readError))
    {
        LOG_ERROR << "WasmPlugin: cannot load module '" << name << "' from '"
                  << path << "': " << readError;
        return;
    }
    if (!wasm::hasWasmMagic(bytes))
    {
        LOG_ERROR << "WasmPlugin: the file '" << path << "' of module '"
                  << name << "' is not a wasm module";
        return;
    }

    wasm::WasmHostCallbacks callbacks;
    callbacks.log = [name](std::string_view line) {
        LOG_INFO << "[wasm:" << name << "] " << line;
    };
    callbacks.httpGet = [this](std::string_view url) {
        return fetchUrl(url);
    };
    callbacks.kvGet = [this](std::string_view key)
        -> std::optional<std::string> {
        if (key.empty() || key.size() > kMaxKvKeyBytes)
        {
            return std::nullopt;
        }
        std::lock_guard<std::mutex> lock(kvMutex_);
        const auto it = kvStore_.find(std::string(key));
        if (it == kvStore_.end())
        {
            return std::nullopt;
        }
        return it->second;
    };
    callbacks.kvPut = [this](std::string_view key,
                             std::string_view value) -> bool {
        if (key.empty() || key.size() > kMaxKvKeyBytes ||
            value.size() > kMaxKvValueBytes)
        {
            return false;
        }
        std::lock_guard<std::mutex> lock(kvMutex_);
        const auto it = kvStore_.find(std::string(key));
        if (it != kvStore_.end())
        {
            kvBytes_ -= it->second.size();
            it->second.assign(value.data(), value.size());
            kvBytes_ += it->second.size();
            return true;
        }
        const std::size_t added = key.size() + value.size();
        if (kvBytes_ + added > kMaxKvTotalBytes)
        {
            LOG_WARN << "WasmPlugin: kv_put rejected, the key-value budget ("
                     << kMaxKvTotalBytes << " bytes) is exhausted";
            return false;
        }
        kvStore_.emplace(std::string(key), std::string(value));
        kvBytes_ += added;
        return true;
    };
    callbacks.clockUnixMs = []() -> int64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    };

    wasm::IWasmRuntime::ModuleId moduleId = 0;
    const wasm::WasmStatus status = runtime_->loadModule(
        bytes, parseLimits(entry), parseCapabilities(entry),
        std::move(callbacks), moduleId);
    if (!status.ok())
    {
        LOG_ERROR << "WasmPlugin: failed to load module '" << name << "' from '"
                  << path << "': " << wasm::toStringView(status.error)
                  << (status.message.empty() ? std::string()
                                             : ": " + status.message);
        return;
    }
    const Module module{name, exportName, moduleId};
    {
        std::lock_guard<std::mutex> lock(modulesMutex_);
        modules_.push_back(module);
    }
    registerModuleRoute(module);
    LOG_INFO << "WasmPlugin: loaded module '" << name << "' export '"
             << exportName << "' from '" << path << "' (" << bytes.size()
             << " bytes)";
}

void WasmPlugin::registerModuleRoute(const Module &module)
{
    const std::string route =
        basePath_ + "/" + module.name + "/" + module.exportName;
    std::weak_ptr<WasmPlugin> weakPtr = weak_from_this();
    drogon::app().registerHandler(
        route,
        [weakPtr,
         moduleName = module.name,
         exportName = module.exportName](
            const HttpRequestPtr &req,
            std::function<void(const HttpResponsePtr &)> &&callback) {
            auto self = weakPtr.lock();
            if (!self)
            {
                callback(makeJsonError(k404NotFound,
                                       "plugin_gone",
                                       "the WasmPlugin is no longer available"));
                return;
            }
            if (!self->enabled_.load(std::memory_order_acquire))
            {
                callback(makeJsonError(k503ServiceUnavailable,
                                       "plugin_shutting_down",
                                       "the WasmPlugin is shutting down"));
                return;
            }
            self->handleInvoke(moduleName,
                               exportName,
                               req,
                               std::move(callback));
        },
        {Get, Post},
        "WasmPlugin." + module.name + "." + module.exportName);
}

std::optional<std::string> WasmPlugin::fetchUrl(std::string_view url)
{
    if (url.empty() || url.size() > kMaxFetchUrlBytes)
    {
        return std::nullopt;
    }
    for (const char c : url)
    {
        const unsigned char uch = static_cast<unsigned char>(c);
        if (uch < 0x20 || uch == 0x7f)
        {
            return std::nullopt;
        }
    }
    const std::string fullUrl(url);
    const std::size_t schemeEnd = fullUrl.find("://");
    if (schemeEnd == std::string::npos || schemeEnd == 0)
    {
        return std::nullopt;
    }
    const std::string scheme =
        toLowerAscii(fullUrl.substr(0, schemeEnd));
    if (scheme != "http" && scheme != "https")
    {
        LOG_WARN << "WasmPlugin http_get: refusing the scheme '" << scheme
                 << "'";
        return std::nullopt;
    }
    const std::size_t authorityStart = schemeEnd + 3;
    std::size_t authorityEnd = fullUrl.find('/', authorityStart);
    if (authorityEnd == std::string::npos)
    {
        authorityEnd = fullUrl.size();
    }
    const std::string authority =
        fullUrl.substr(authorityStart, authorityEnd - authorityStart);
    if (authority.empty() || authority.find('@') != std::string::npos)
    {
        return std::nullopt;
    }
    std::string host = authority;
    if (!host.empty() && host.front() == '[')
    {
        const std::size_t close = host.find(']');
        if (close == std::string::npos)
        {
            return std::nullopt;
        }
        host = host.substr(1, close - 1);
    }
    else
    {
        const std::size_t colon = host.rfind(':');
        if (colon != std::string::npos)
        {
            host = host.substr(0, colon);
        }
    }
    const security::SsrfPolicy policy =
        security::SsrfGuard::tieredDefaultPolicy();
    bool hostLooksLikeIp = false;
    if (!host.empty())
    {
        hostLooksLikeIp =
            host.find(':') != std::string::npos ||
            host.find_first_not_of("0123456789.") == std::string::npos;
    }
    if (hostLooksLikeIp &&
        security::SsrfGuard::isBlockedIpString(host, policy, host))
    {
        LOG_WARN << "WasmPlugin http_get: refusing the blocked address '"
                 << host << "'";
        return std::nullopt;
    }
    const std::string origin = fullUrl.substr(0, authorityEnd);
    const std::string pathAndQuery = fullUrl.substr(authorityEnd);
    const std::string target =
        pathAndQuery.empty() ? std::string("/") : pathAndQuery;
    // Reuse one client per origin so repeated guest fetches keep
    // connections warm. The body cap is applied to the client BEFORE
    // sending so an oversized response is rejected at the HTTP layer
    // instead of being fully buffered and checked afterwards.
    drogon::HttpClientPtr client;
    {
        std::lock_guard<std::mutex> lock(fetchClientsMutex_);
        const auto cached = fetchClients_.find(origin);
        if (cached != fetchClients_.end())
        {
            client = cached->second;
        }
        else
        {
            client = HttpClient::newHttpClient(origin, nullptr, true);
            if (client)
            {
                client->setSsrfPolicy(policy);
                client->setMaxResponseBodySize(kMaxFetchBodyBytes);
                if (fetchClients_.size() >= kMaxFetchClients)
                {
                    // In-flight fetches hold their own shared_ptr, so
                    // dropping the map entries is safe.
                    fetchClients_.clear();
                }
                fetchClients_.emplace(origin, client);
            }
        }
    }
    if (!client)
    {
        return std::nullopt;
    }
    auto req = HttpRequest::newHttpRequest();
    req->setMethod(Get);
    req->setPath(target);
    const auto result = client->sendRequest(req, kFetchTimeoutSeconds);
    const ReqResult res = result.first;
    const HttpResponsePtr resp = result.second;
    if (res != ReqResult::Ok || !resp)
    {
        LOG_WARN << "WasmPlugin http_get: request to '" << origin << target
                 << "' failed: " << std::string(to_string_view(res));
        return std::nullopt;
    }
    if (resp->statusCode() >= k400BadRequest)
    {
        LOG_WARN << "WasmPlugin http_get: '" << origin << target
                 << "' answered " << static_cast<int>(resp->statusCode());
        return std::nullopt;
    }
    const std::string_view body = resp->body();
    if (body.size() > kMaxFetchBodyBytes)
    {
        LOG_WARN << "WasmPlugin http_get: the response from '" << origin
                 << target << "' exceeds the size cap";
        return std::nullopt;
    }
    return std::string(body);
}

void WasmPlugin::handleInvoke(
    const std::string &moduleName,
    const std::string &exportName,
    const HttpRequestPtr &req,
    std::function<void(const HttpResponsePtr &)> &&callback)
{
    wasm::IWasmRuntime::ModuleId moduleId = 0;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(modulesMutex_);
        for (const auto &module : modules_)
        {
            if (module.name == moduleName)
            {
                moduleId = module.moduleId;
                found = true;
                break;
            }
        }
    }
    if (!found)
    {
        callback(makeJsonError(k404NotFound,
                               "module_not_found",
                               "no such wasm module: " + moduleName));
        return;
    }
    JsonValue args;
    std::string parseError;
    const std::string_view body = req->body();
    if (!body.empty())
    {
        if (!JsonValue::tryParse(body, args, &parseError))
        {
            callback(makeJsonError(k400BadRequest,
                                   "invalid_json",
                                   "the request body is not valid JSON: " +
                                       parseError));
            return;
        }
        if (!args.isNull() && !args.isArray())
        {
            callback(makeJsonError(
                k400BadRequest,
                "invalid_args",
                "wasm invoke args must be null or a JSON array of scalar "
                "values"));
            return;
        }
    }
    else
    {
        const std::string &rawArgs = req->getParameter("args");
        if (!rawArgs.empty())
        {
            if (!JsonValue::tryParse(rawArgs, args, &parseError))
            {
                callback(makeJsonError(
                    k400BadRequest,
                    "invalid_json",
                    "the 'args' query parameter is not valid JSON: " +
                        parseError));
                return;
            }
            if (!args.isNull() && !args.isArray())
            {
                callback(makeJsonError(
                    k400BadRequest,
                    "invalid_args",
                    "wasm invoke args must be null or a JSON array of "
                    "scalar values"));
                return;
            }
        }
    }
    auto workers = workers_;
    if (!workers)
    {
        callback(makeJsonError(k503ServiceUnavailable,
                               "plugin_not_ready",
                               "the WasmPlugin worker queue is "
                               "unavailable"));
        return;
    }
    std::weak_ptr<WasmPlugin> weakPtr = weak_from_this();
    workers->runTaskInQueue([weakPtr, moduleId, exportName, args, callback]() {
        auto self = weakPtr.lock();
        if (!self || !self->runtime_)
        {
            callback(makeJsonError(k503ServiceUnavailable,
                                   "plugin_unavailable",
                                   "the WasmPlugin is unavailable"));
            return;
        }
        JsonValue result;
        wasm::WasmStatus status;
        try
        {
            status = self->runtime_->invoke(moduleId, exportName, args, result);
        }
        catch (...)
        {
            status.error = wasm::WasmError::HostError;
            status.message = "the wasm runtime threw an exception";
        }
        if (status.ok())
        {
            auto resp = HttpResponse::newHttpJsonResponse(std::move(result));
            resp->addHeader("Cache-Control", "no-store");
            callback(std::move(resp));
        }
        else
        {
            callback(makeJsonError(
                mapWasmErrorToHttp(status.error),
                std::string(wasm::toStringView(status.error)),
                status.message.empty() ? std::string("wasm invoke failed")
                                       : status.message));
        }
    });
}

void WasmPlugin::shutdown()
{
    if (!enabled_.exchange(false))
    {
        return;
    }
    if (runtime_)
    {
        std::vector<wasm::IWasmRuntime::ModuleId> ids;
        {
            std::lock_guard<std::mutex> lock(modulesMutex_);
            ids.reserve(modules_.size());
            for (const auto &module : modules_)
            {
                ids.push_back(module.moduleId);
            }
            modules_.clear();
        }
        for (const auto id : ids)
        {
            const wasm::WasmStatus status = runtime_->unload(id);
            if (!status.ok())
            {
                LOG_WARN << "WasmPlugin: unloading module " << id
                         << " failed: " << wasm::toStringView(status.error);
            }
        }
    }
    LOG_INFO << "WasmPlugin plugin is shutdown";
}