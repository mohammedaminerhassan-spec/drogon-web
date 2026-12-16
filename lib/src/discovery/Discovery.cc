#include <drogon/discovery/Discovery.h>

#include <drogon/utils/Utilities.h>
#include <ultrantor/net/EventLoop.h>
#include <ultrantor/utils/Logger.h>

#include <algorithm>
#include <cmath>
#include <random>
#include <thread>
#include <utility>

namespace drogon
{
namespace discovery
{
namespace
{

bool parseEndpoint(const std::string &endpoint,
                   std::string &clientHost,
                   std::string &pathPrefix)
{
    std::string_view rest;
    std::string scheme;
    if (endpoint.compare(0, 7, "http://") == 0)
    {
        scheme = "http";
        rest = std::string_view(endpoint).substr(7);
    }
    else if (endpoint.compare(0, 8, "https://") == 0)
    {
        scheme = "https";
        rest = std::string_view(endpoint).substr(8);
    }
    else
    {
        return false;
    }
    if (rest.empty())
        return false;
    const size_t slash = rest.find('/');
    std::string_view authority = rest;
    pathPrefix.clear();
    if (slash != std::string_view::npos)
    {
        authority = rest.substr(0, slash);
        pathPrefix.assign(rest.substr(slash));
        while (!pathPrefix.empty() && pathPrefix.back() == '/')
            pathPrefix.pop_back();
    }
    if (authority.empty() ||
        authority.find('@') != std::string_view::npos ||
        authority.find_first_of(" \t\r\n") != std::string_view::npos)
    {
        return false;
    }
    clientHost = scheme + "://" + std::string(authority);
    return true;
}

DiscoveryResult resultFromResponse(ReqResult reqResult,
                                   const HttpResponsePtr &resp)
{
    DiscoveryResult result;
    result.ok = reqResult == ReqResult::Ok && resp &&
                static_cast<int>(resp->statusCode()) >= 200 &&
                static_cast<int>(resp->statusCode()) < 300;
    if (resp)
        result.statusCode = static_cast<int>(resp->statusCode());
    if (!result.ok)
    {
        result.error = "discovery request failed with status " +
                       std::to_string(result.statusCode);
        if (resp && !resp->getBody().empty())
        {
            result.error.append(": ");
            result.error.append(resp->getBody());
            if (result.error.size() > 512)
                result.error.resize(512);
        }
    }
    return result;
}

bool parseJsonBody(const HttpResponsePtr &resp, JsonValue &out)
{
    if (!resp)
        return false;
    std::string error;
    return JsonValue::tryParse(resp->getBody(), out, &error);
}

std::vector<ServiceInstance> parseHealthInstances(const JsonValue &root)
{
    std::vector<ServiceInstance> out;
    if (!root.isArray())
        return out;
    for (const auto &entry : root)
    {
        if (!entry.isObject() || !entry.isMember("Service") ||
            !entry["Service"].isObject())
            continue;
        const JsonValue &service = entry["Service"];
        ServiceInstance instance;
        instance.name = service.isMember("ServiceName") &&
                                service["ServiceName"].isString()
                            ? service["ServiceName"].asString()
                            : std::string{};
        instance.id = service.isMember("ID") && service["ID"].isString()
                          ? service["ID"].asString()
                          : std::string{};
        instance.address =
            service.isMember("Address") && service["Address"].isString()
                ? service["Address"].asString()
                : std::string{};
        instance.port = service.isMember("Port") &&
                                service["Port"].isNumeric()
                            ? service["Port"].asInt()
                            : 0;
        if (service.isMember("Tags") && service["Tags"].isArray())
        {
            for (const auto &tag : service["Tags"])
                if (tag.isString())
                    instance.tags.push_back(tag.asString());
        }
        instance.healthy = true;
        if (entry.isMember("Checks") && entry["Checks"].isArray())
        {
            for (const auto &check : entry["Checks"])
            {
                if (!check.isObject() || !check.isMember("Status") ||
                    !check["Status"].isString())
                    continue;
                if (check["Status"].asString() != "passing")
                    instance.healthy = false;
            }
        }
        out.push_back(std::move(instance));
    }
    return out;
}

uint64_t parseConsulIndex(const HttpResponsePtr &resp)
{
    if (!resp)
        return 0;
    const std::string &value = resp->getHeader("x-consul-index");
    if (value.empty())
        return 0;
    try
    {
        return static_cast<uint64_t>(std::stoull(value));
    }
    catch (...)
    {
        return 0;
    }
}

std::string formatSeconds(double value)
{
    if (!(value > 0.0) || !std::isfinite(value))
        value = 0.0;
    return std::to_string(static_cast<long long>(value)) + "s";
}

double jitteredBackoffSeconds(double baseSeconds)
{
    if (!(baseSeconds > 0.0) || !std::isfinite(baseSeconds))
        return 0.0;
    thread_local std::mt19937_64 rng(
        std::random_device{}() ^
        (std::hash<std::thread::id>{}(std::this_thread::get_id()) << 32));
    std::uniform_real_distribution<double> dist(0.75, 1.25);
    return baseSeconds * dist(rng);
}

double nextBackoffSeconds(double currentSeconds)
{
    if (!(currentSeconds > 0.0))
        return 1.0;
    return (std::min)(currentSeconds * 2.0, 30.0);
}

HttpRequestPtr snapshotRequest(const WatchSnapshot &snapshot,
                               HttpMethod method,
                               const std::string &path,
                               const std::string &tokenHeader)
{
    auto request = HttpRequest::newHttpRequest();
    request->setMethod(method);
    request->setPath(snapshot.pathPrefix + path);
    if (!snapshot.token.empty())
        request->addHeader(tokenHeader, snapshot.token);
    return request;
}

bool snapshotDestroyed(const WatchSnapshotPtr &snapshot)
{
    return !snapshot ||
           snapshot->destroyed.load(std::memory_order_acquire);
}

}

void WatchHandle::cancel()
{
    cancelled_.store(true, std::memory_order_release);
    active_.store(false, std::memory_order_release);
}

bool WatchHandle::cancelled() const
{
    return cancelled_.load(std::memory_order_acquire);
}

bool WatchHandle::active() const
{
    return active_.load(std::memory_order_acquire);
}

ConsulClient::ConsulClient(ConsulConfig config, HttpClientPtr client)
    : config_(std::move(config)), client_(std::move(client))
{
    endpointValid_ =
        parseEndpoint(config_.endpoint, clientHost_, pathPrefix_);
    if (!client_ && endpointValid_)
        client_ = HttpClient::newHttpClient(clientHost_);
    auto snapshot = std::make_shared<WatchSnapshot>();
    snapshot->endpointValid = endpointValid_;
    snapshot->pathPrefix = pathPrefix_;
    snapshot->token = config_.token;
    snapshot->datacenter = config_.datacenter;
    snapshot->timeoutSeconds = config_.timeoutSeconds;
    snapshot->maxWatchWaitSeconds = config_.maxWatchWaitSeconds;
    snapshot->client = client_;
    watchSnapshot_ = std::move(snapshot);
}

ConsulClient::~ConsulClient()
{
    if (watchSnapshot_)
        watchSnapshot_->destroyed.store(true, std::memory_order_release);
}

HttpRequestPtr ConsulClient::makeRequest(HttpMethod method,
                                         const std::string &path)
{
    auto request = HttpRequest::newHttpRequest();
    request->setMethod(method);
    request->setPath(pathPrefix_ + path);
    if (!config_.token.empty())
        request->addHeader("x-consul-token", config_.token);
    if (!config_.datacenter.empty())
        request->setQueryParameter("dc", config_.datacenter);
    return request;
}

void ConsulClient::registerService(const Registration &registration,
                                   DiscoveryCallback callback)
{
    auto done = [callback](DiscoveryResult result) mutable {
        if (callback)
            callback(std::move(result));
    };
    if (!endpointValid_ || !client_)
    {
        DiscoveryResult result;
        result.error = "invalid Consul endpoint";
        done(std::move(result));
        return;
    }
    JsonValue body(JsonValue::Type::Object);
    if (!registration.id.empty())
        body["ID"] = registration.id;
    body["Name"] = registration.name;
    if (!registration.address.empty())
        body["Address"] = registration.address;
    if (registration.port > 0)
        body["Port"] = registration.port;
    if (!registration.tags.empty())
    {
        JsonValue tags(JsonValue::Type::Array);
        for (const auto &tag : registration.tags)
            tags.append(JsonValue(tag));
        body["Tags"] = std::move(tags);
    }
    auto request = makeRequest(Put, "/v1/agent/service/register");
    request->setContentTypeString("application/json");
    request->setBody(body.toJsonString());
    client_->sendRequest(
        request,
        [done](ReqResult reqResult, const HttpResponsePtr &resp) mutable {
            done(resultFromResponse(reqResult, resp));
        },
        config_.timeoutSeconds);
}

void ConsulClient::deregisterService(const std::string &serviceId,
                                     DiscoveryCallback callback)
{
    auto done = [callback](DiscoveryResult result) mutable {
        if (callback)
            callback(std::move(result));
    };
    if (!endpointValid_ || !client_ || serviceId.empty())
    {
        DiscoveryResult result;
        result.error = "invalid Consul deregistration request";
        done(std::move(result));
        return;
    }
    auto request = makeRequest(
        Put,
        "/v1/agent/service/deregister/" +
            utils::urlEncode(serviceId));
    client_->sendRequest(
        request,
        [done](ReqResult reqResult, const HttpResponsePtr &resp) mutable {
            done(resultFromResponse(reqResult, resp));
        },
        config_.timeoutSeconds);
}

void ConsulClient::serviceNames(StringListCallback callback)
{
    auto done = [callback](DiscoveryResult result,
                           std::vector<std::string> names) mutable {
        if (callback)
            callback(std::move(result), std::move(names));
    };
    if (!endpointValid_ || !client_)
    {
        DiscoveryResult result;
        result.error = "invalid Consul endpoint";
        done(std::move(result), {});
        return;
    }
    auto request = makeRequest(Get, "/v1/catalog/services");
    client_->sendRequest(
        request,
        [done](ReqResult reqResult, const HttpResponsePtr &resp) mutable {
            DiscoveryResult result = resultFromResponse(reqResult, resp);
            std::vector<std::string> names;
            if (result.ok)
            {
                JsonValue root;
                if (parseJsonBody(resp, root) && root.isObject())
                {
                    names = root.getMemberNames();
                }
                else
                {
                    result.ok = false;
                    result.error = "cannot parse Consul services response";
                }
            }
            done(std::move(result), std::move(names));
        },
        config_.timeoutSeconds);
}

void ConsulClient::instances(const std::string &serviceName,
                             bool passingOnly,
                             InstancesCallback callback)
{
    auto done = [callback](DiscoveryResult result,
                           std::vector<ServiceInstance> instances) mutable {
        if (callback)
            callback(std::move(result), std::move(instances));
    };
    if (!endpointValid_ || !client_ || serviceName.empty())
    {
        DiscoveryResult result;
        result.error = "invalid Consul instances request";
        done(std::move(result), {});
        return;
    }
    std::string path = "/v1/health/service/" +
                       utils::urlEncode(serviceName);
    if (passingOnly)
        path += "?passing=true";
    auto request = makeRequest(Get, path);
    client_->sendRequest(
        request,
        [done](ReqResult reqResult, const HttpResponsePtr &resp) mutable {
            DiscoveryResult result = resultFromResponse(reqResult, resp);
            std::vector<ServiceInstance> instances;
            if (result.ok)
            {
                JsonValue root;
                if (parseJsonBody(resp, root))
                {
                    instances = parseHealthInstances(root);
                }
                else
                {
                    result.ok = false;
                    result.error = "cannot parse Consul health response";
                }
            }
            done(std::move(result), std::move(instances));
        },
        config_.timeoutSeconds);
}

WatchHandlePtr ConsulClient::watchServices(
    const std::string &serviceName,
    bool passingOnly,
    std::function<void(const DiscoveryResult &,
                       const std::vector<ServiceInstance> &,
                       uint64_t)> onChange)
{
    auto handle = std::make_shared<WatchHandle>();
    handle->active_.store(true, std::memory_order_release);
    watchStep(watchSnapshot_,
              serviceName,
              passingOnly,
              0,
              handle,
              std::move(onChange),
              0.0);
    return handle;
}

void ConsulClient::watchStep(
    const WatchSnapshotPtr &snapshot,
    const std::string &serviceName,
    bool passingOnly,
    uint64_t index,
    const WatchHandlePtr &handle,
    const std::function<void(const DiscoveryResult &,
                             const std::vector<ServiceInstance> &,
                             uint64_t)> &onChange,
    double backoffSeconds)
{
    if (snapshotDestroyed(snapshot) || !handle || handle->cancelled())
        return;
    if (!snapshot->endpointValid || !snapshot->client ||
        serviceName.empty())
    {
        if (onChange)
        {
            DiscoveryResult result;
            result.error = "invalid Consul watch request";
            onChange(result, {}, 0);
        }
        handle->active_.store(false, std::memory_order_release);
        return;
    }
    std::string path = "/v1/health/service/" +
                       utils::urlEncode(serviceName);
    std::string query;
    if (passingOnly)
        query += "passing=true";
    if (index > 0)
    {
        if (!query.empty())
            query.push_back('&');
        query.append("index=");
        query.append(std::to_string(index));
    }
    if (!query.empty())
        path.push_back('?');
    path.append(query);
    if (index > 0 || snapshot->maxWatchWaitSeconds > 0)
    {
        if (path.find('?') == std::string::npos)
            path.push_back('?');
        else
            path.push_back('&');
        path.append("wait=");
        path.append(formatSeconds(snapshot->maxWatchWaitSeconds));
    }
    auto request = snapshotRequest(*snapshot, Get, path, "x-consul-token");
    if (!snapshot->datacenter.empty())
        request->setQueryParameter("dc", snapshot->datacenter);
    const double waitSeconds = snapshot->maxWatchWaitSeconds;
    const double timeout =
        waitSeconds > 0 ? waitSeconds + 5.0 : snapshot->timeoutSeconds;
    std::weak_ptr<WatchHandle> weakHandle = handle;
    snapshot->client->sendRequest(
        request,
        [snapshot, serviceName, passingOnly, handle, weakHandle, onChange,
         backoffSeconds](ReqResult reqResult,
                         const HttpResponsePtr &resp) mutable {
            auto live = weakHandle.lock();
            if (!live || live->cancelled() ||
                snapshotDestroyed(snapshot))
                return;
            DiscoveryResult result = resultFromResponse(reqResult, resp);
            std::vector<ServiceInstance> instances;
            uint64_t nextIndex = parseConsulIndex(resp);
            if (result.ok)
            {
                JsonValue root;
                if (parseJsonBody(resp, root))
                {
                    instances = parseHealthInstances(root);
                }
                else
                {
                    result.ok = false;
                    result.error = "cannot parse Consul watch response";
                }
            }
            if (onChange)
                onChange(result, instances, nextIndex);
            if (snapshotDestroyed(snapshot))
            {
                live->active_.store(false, std::memory_order_release);
                return;
            }
            if (!live->cancelled() && result.ok)
            {
                watchStep(snapshot,
                          serviceName,
                          passingOnly,
                          nextIndex,
                          live,
                          onChange,
                          0.0);
                return;
            }
            if (live->cancelled())
                return;
            const double nextBackoff = nextBackoffSeconds(backoffSeconds);
            auto *loop = snapshot->client ? snapshot->client->getLoop()
                                          : nullptr;
            if (!loop)
            {
                live->active_.store(false, std::memory_order_release);
                return;
            }
            loop->runAfter(
                jitteredBackoffSeconds(nextBackoff),
                [snapshot, serviceName, passingOnly, live, nextIndex,
                 onChange, nextBackoff]() mutable {
                    if (snapshotDestroyed(snapshot) ||
                        !live || live->cancelled())
                        return;
                    watchStep(snapshot,
                              serviceName,
                              passingOnly,
                              nextIndex,
                              live,
                              onChange,
                              nextBackoff);
                });
        },
        timeout);
}

EtcdClient::EtcdClient(EtcdConfig config, HttpClientPtr client)
    : config_(std::move(config)), client_(std::move(client))
{
    endpointValid_ =
        parseEndpoint(config_.endpoint, clientHost_, pathPrefix_);
    if (!client_ && endpointValid_)
        client_ = HttpClient::newHttpClient(clientHost_);
    auto snapshot = std::make_shared<WatchSnapshot>();
    snapshot->endpointValid = endpointValid_;
    snapshot->pathPrefix = pathPrefix_;
    snapshot->token = config_.token;
    snapshot->timeoutSeconds = config_.timeoutSeconds;
    snapshot->watchPollSeconds = config_.watchPollSeconds;
    snapshot->watchPollIntervalSeconds = config_.watchPollIntervalSeconds;
    snapshot->client = client_;
    watchSnapshot_ = std::move(snapshot);
}

EtcdClient::~EtcdClient()
{
    if (watchSnapshot_)
        watchSnapshot_->destroyed.store(true, std::memory_order_release);
}

void EtcdClient::postJson(
    const std::string &path,
    const JsonValue &body,
    const std::function<void(const DiscoveryResult &, const JsonValue &)>
        &done)
{
    postJsonSnapshot(watchSnapshot_, path, body, done);
}

void EtcdClient::postJsonSnapshot(
    const WatchSnapshotPtr &snapshot,
    const std::string &path,
    const JsonValue &body,
    const std::function<void(const DiscoveryResult &, const JsonValue &)>
        &done)
{
    auto finish = [done](DiscoveryResult result, JsonValue parsed) {
        if (done)
            done(std::move(result), std::move(parsed));
    };
    if (snapshotDestroyed(snapshot) || !snapshot->endpointValid ||
        !snapshot->client)
    {
        DiscoveryResult result;
        result.error = "invalid etcd endpoint";
        finish(std::move(result), JsonValue(JsonValue::Type::Object));
        return;
    }
    auto request = HttpRequest::newHttpRequest();
    request->setMethod(Post);
    request->setPath(snapshot->pathPrefix + path);
    request->setContentTypeString("application/json");
    if (!snapshot->token.empty())
        request->addHeader("authorization", "Bearer " + snapshot->token);
    request->setBody(body.toJsonString());
    snapshot->client->sendRequest(
        request,
        [finish](ReqResult reqResult, const HttpResponsePtr &resp) mutable {
            DiscoveryResult result = resultFromResponse(reqResult, resp);
            JsonValue parsed(JsonValue::Type::Object);
            if (result.ok && !parseJsonBody(resp, parsed))
            {
                result.ok = false;
                result.error = "cannot parse etcd response";
            }
            finish(std::move(result), std::move(parsed));
        },
        snapshot->timeoutSeconds);
}

void EtcdClient::put(const std::string &key,
                     const std::string &value,
                     DiscoveryCallback callback)
{
    auto done = [callback](DiscoveryResult result) mutable {
        if (callback)
            callback(std::move(result));
    };
    if (key.empty())
    {
        DiscoveryResult result;
        result.error = "etcd key must not be empty";
        done(std::move(result));
        return;
    }
    JsonValue body(JsonValue::Type::Object);
    body["key"] = utils::base64Encode(std::string_view(key));
    body["value"] = utils::base64Encode(std::string_view(value));
    postJson("/v3/kv/put", body,
             [done](const DiscoveryResult &result, const JsonValue &) mutable {
                 done(result);
             });
}

void EtcdClient::get(const std::string &key, StringCallback callback)
{
    auto done = [callback](DiscoveryResult result, std::string value) mutable {
        if (callback)
            callback(std::move(result), std::move(value));
    };
    if (key.empty())
    {
        DiscoveryResult result;
        result.error = "etcd key must not be empty";
        done(std::move(result), {});
        return;
    }
    JsonValue body(JsonValue::Type::Object);
    body["key"] = utils::base64Encode(std::string_view(key));
    postJson("/v3/kv/get", body,
             [done](const DiscoveryResult &result,
                    const JsonValue &parsed) mutable {
                 std::string value;
                 DiscoveryResult out = result;
                 if (out.ok && parsed.isObject() &&
                     parsed.isMember("kvs") && parsed["kvs"].isArray() &&
                     !parsed["kvs"].empty() &&
                     parsed["kvs"][0].isObject() &&
                     parsed["kvs"][0].isMember("value") &&
                     parsed["kvs"][0]["value"].isString())
                 {
                     value = utils::base64Decode(
                         parsed["kvs"][0]["value"].asString());
                 }
                 else if (out.ok)
                 {
                     out.ok = false;
                     out.error = "etcd key not found";
                 }
                 done(std::move(out), std::move(value));
             });
}

void EtcdClient::deleteKey(const std::string &key, DiscoveryCallback callback)
{
    auto done = [callback](DiscoveryResult result) mutable {
        if (callback)
            callback(std::move(result));
    };
    if (key.empty())
    {
        DiscoveryResult result;
        result.error = "etcd key must not be empty";
        done(std::move(result));
        return;
    }
    JsonValue body(JsonValue::Type::Object);
    body["key"] = utils::base64Encode(std::string_view(key));
    postJson("/v3/kv/deleterange", body,
             [done](const DiscoveryResult &result, const JsonValue &) mutable {
                 done(result);
             });
}

WatchHandlePtr EtcdClient::watchKey(
    const std::string &key,
    std::function<void(const DiscoveryResult &,
                       const std::string &,
                       int64_t)> onChange)
{
    auto handle = std::make_shared<WatchHandle>();
    handle->active_.store(true, std::memory_order_release);
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(config_.watchPollSeconds));
    watchStep(watchSnapshot_,
              key,
              handle,
              -1,
              deadline,
              std::move(onChange),
              0.0);
    return handle;
}

void EtcdClient::watchStep(
    const WatchSnapshotPtr &snapshot,
    const std::string &key,
    const WatchHandlePtr &handle,
    int64_t knownRevision,
    const std::chrono::steady_clock::time_point &deadline,
    const std::function<void(const DiscoveryResult &,
                             const std::string &,
                             int64_t)> &onChange,
    double backoffSeconds)
{
    if (snapshotDestroyed(snapshot) || !handle || handle->cancelled())
        return;
    JsonValue body(JsonValue::Type::Object);
    body["key"] = utils::base64Encode(std::string_view(key));
    postJsonSnapshot(
        snapshot,
        "/v3/kv/get",
        body,
        [snapshot, key, handle, knownRevision, deadline, onChange,
         backoffSeconds](const DiscoveryResult &result,
                         const JsonValue &parsed) mutable {
            if (!handle)
                return;
            if (snapshotDestroyed(snapshot) || handle->cancelled())
            {
                if (snapshotDestroyed(snapshot))
                    handle->active_.store(false,
                                          std::memory_order_release);
                return;
            }
            const bool first = knownRevision < 0;
            std::string value;
            int64_t revision = knownRevision;
            bool found = false;
            if (parsed.isObject() && parsed.isMember("kvs") &&
                parsed["kvs"].isArray() && !parsed["kvs"].empty() &&
                parsed["kvs"][0].isObject())
            {
                found = true;
                const JsonValue &kv = parsed["kvs"][0];
                if (kv.isMember("value") && kv["value"].isString())
                    value = utils::base64Decode(kv["value"].asString());
                if (kv.isMember("mod_revision") &&
                    kv["mod_revision"].isNumeric())
                    revision = kv["mod_revision"].asInt64();
            }
            if (!result.ok)
            {
                if (onChange)
                    onChange(result, {}, revision);
                if (snapshotDestroyed(snapshot) || handle->cancelled())
                {
                    if (snapshotDestroyed(snapshot))
                        handle->active_.store(false,
                                              std::memory_order_release);
                    return;
                }
                const double nextBackoff =
                    nextBackoffSeconds(backoffSeconds);
                auto *loop = snapshot->client
                                 ? snapshot->client->getLoop()
                                 : nullptr;
                if (!loop)
                {
                    handle->active_.store(false,
                                          std::memory_order_release);
                    return;
                }
                loop->runAfter(
                    jitteredBackoffSeconds(nextBackoff),
                    [snapshot, key, handle, deadline, onChange,
                     nextBackoff]() mutable {
                        if (snapshotDestroyed(snapshot) ||
                            !handle || handle->cancelled())
                            return;
                        watchStep(snapshot,
                                  key,
                                  handle,
                                  -1,
                                  deadline,
                                  onChange,
                                  nextBackoff);
                    });
                return;
            }
            const bool changed =
                found && (first || revision != knownRevision);
            if (changed && onChange)
            {
                DiscoveryResult ok;
                ok.ok = true;
                onChange(ok, value, revision);
            }
            if (snapshotDestroyed(snapshot) || handle->cancelled())
            {
                if (snapshotDestroyed(snapshot))
                    handle->active_.store(false,
                                          std::memory_order_release);
                return;
            }
            auto effectiveDeadline = deadline;
            if (std::chrono::steady_clock::now() >= deadline)
            {
                const double windowSeconds =
                    snapshot->watchPollSeconds > 0.0
                        ? snapshot->watchPollSeconds
                        : 30.0;
                effectiveDeadline =
                    std::chrono::steady_clock::now() +
                    std::chrono::duration_cast<
                        std::chrono::steady_clock::duration>(
                        std::chrono::duration<double>(windowSeconds));
            }
            const int64_t nextKnown =
                changed ? revision : knownRevision;
            auto *loop = snapshot->client ? snapshot->client->getLoop()
                                          : nullptr;
            if (!loop)
            {
                DiscoveryResult failed;
                failed.error = "no loop for etcd watch polling";
                if (onChange)
                    onChange(failed, value, revision);
                handle->active_.store(false, std::memory_order_release);
                return;
            }
            double interval = snapshot->watchPollIntervalSeconds;
            if (!(interval > 0.0))
                interval = 1.0;
            loop->runAfter(interval,
                           [snapshot, key, handle, nextKnown,
                            effectiveDeadline,
                            onChange]() mutable {
                               if (snapshotDestroyed(snapshot) ||
                                   !handle || handle->cancelled())
                                   return;
                               watchStep(snapshot,
                                         key,
                                         handle,
                                         nextKnown,
                                         effectiveDeadline,
                                         onChange,
                                         0.0);
                           });
        });
}

void ServiceRegistryCache::put(const std::string &service,
                               std::vector<ServiceInstance> instances,
                               std::chrono::milliseconds ttl)
{
    std::lock_guard<std::mutex> lock(mutex_);
    Entry entry;
    entry.instances =
        std::make_shared<const std::vector<ServiceInstance>>(
            std::move(instances));
    entry.expiresAt = std::chrono::steady_clock::now() + ttl;
    entry.stale = false;
    entries_[service] = std::move(entry);
}

bool ServiceRegistryCache::erase(const std::string &service)
{
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.erase(service) > 0;
}

void ServiceRegistryCache::clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

std::optional<std::vector<ServiceInstance>> ServiceRegistryCache::get(
    const std::string &service,
    bool includeStale) const
{
    auto snapshot = getSnapshot(service, includeStale);
    if (!snapshot)
        return std::nullopt;
    return *snapshot;
}

std::shared_ptr<const std::vector<ServiceInstance>>
ServiceRegistryCache::getSnapshot(const std::string &service,
                                  bool includeStale) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(service);
    if (it == entries_.end())
        return nullptr;
    const bool expired =
        std::chrono::steady_clock::now() >= it->second.expiresAt;
    if (expired && !includeStale)
    {
        entries_.erase(it);
        return nullptr;
    }
    if ((expired || it->second.stale) && !includeStale)
        return nullptr;
    return it->second.instances;
}

std::vector<std::string> ServiceRegistryCache::services() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    out.reserve(entries_.size());
    for (const auto &kv : entries_)
        out.push_back(kv.first);
    std::sort(out.begin(), out.end());
    return out;
}

size_t ServiceRegistryCache::size() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

std::string ServiceRegistryCache::lastError() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return lastError_;
}

void ServiceRegistryCache::setLastError(std::string error)
{
    std::lock_guard<std::mutex> lock(mutex_);
    lastError_ = std::move(error);
    if (!error.empty())
    {
        for (auto &kv : entries_)
            kv.second.stale = true;
    }
}

DiscoveryAutoRefresher::DiscoveryAutoRefresher(
    ConsulClient &client,
    ServiceRegistryCache &cache,
    std::vector<std::string> services,
    std::chrono::milliseconds interval,
    std::chrono::milliseconds ttl)
    : client_(client),
      cache_(cache),
      services_(std::move(services)),
      interval_(interval),
      ttl_(ttl)
{
    if (interval_ <= std::chrono::milliseconds::zero())
        interval_ = std::chrono::milliseconds(1000);
    if (ttl_ <= std::chrono::milliseconds::zero())
        ttl_ = std::chrono::milliseconds(30000);
}

DiscoveryAutoRefresher::~DiscoveryAutoRefresher()
{
    stop();
}

void DiscoveryAutoRefresher::start(ultrantor::EventLoop *loop)
{
    if (!loop || services_.empty())
        return;
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true,
                                          std::memory_order_acq_rel))
        return;
    loop_ = loop;
    refreshOnce();
    scheduleNext();
}

void DiscoveryAutoRefresher::stop()
{
    bool expected = true;
    if (!running_.compare_exchange_strong(expected, false,
                                          std::memory_order_acq_rel))
        return;
    if (loop_ && timerId_ != 0)
        loop_->invalidateTimer(timerId_);
    timerId_ = 0;
}

bool DiscoveryAutoRefresher::running() const
{
    return running_.load(std::memory_order_acquire);
}

void DiscoveryAutoRefresher::scheduleNext()
{
    if (!running_ || !loop_)
        return;
    std::weak_ptr<DiscoveryAutoRefresher> weakSelf = shared_from_this();
    const double seconds =
        std::chrono::duration<double>(interval_).count();
    timerId_ = loop_->runAfter(seconds, [weakSelf]() {
        if (auto self = weakSelf.lock())
        {
            if (!self->running())
                return;
            self->refreshOnce();
            self->scheduleNext();
        }
    });
}

void DiscoveryAutoRefresher::refreshOnce()
{
    bool expected = false;
    if (!refreshInFlight_.compare_exchange_strong(expected, true,
                                                  std::memory_order_acq_rel))
        return;
    if (services_.empty())
    {
        refreshInFlight_.store(false, std::memory_order_release);
        return;
    }
    struct RoundState
    {
        std::mutex mutex;
        size_t remaining{0};
        std::string firstError;
    };
    auto state = std::make_shared<RoundState>();
    state->remaining = services_.size();
    std::shared_ptr<DiscoveryAutoRefresher> self;
    try
    {
        self = shared_from_this();
    }
    catch (const std::bad_weak_ptr &)
    {
        self = nullptr;
    }
    for (const auto &service : services_)
    {
        client_.instances(
            service,
            true,
            [this, self, state, service](const DiscoveryResult &result,
                                         const std::vector<ServiceInstance>
                                             &instances) mutable {
                bool last = false;
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (result.ok)
                    {
                        cache_.put(service, instances, ttl_);
                    }
                    else if (state->firstError.empty())
                    {
                        state->firstError = result.error;
                    }
                    if (state->remaining > 0)
                        --state->remaining;
                    last = state->remaining == 0;
                }
                if (last)
                {
                    cache_.setLastError(state->firstError);
                    refreshInFlight_.store(false,
                                            std::memory_order_release);
                }
            });
    }
}

}
}
