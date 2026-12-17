#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/plugins/Plugin.h>
#include <drogon/wasm/WasmRuntime.h>

#include <ultrantor/utils/ConcurrentTaskQueue.h>

#include <atomic>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace drogon
{
namespace plugin
{

// Serves WebAssembly modules over HTTP. Every configured module file is
// loaded once through the default wasm runtime (Wasmtime when the build
// enables DROGON_USE_WASMTIME, otherwise a null runtime whose loads report
// feature_not_supported) and exposed at:
//
//     GET/POST {base_path}/{module}/{export}
//
// Arguments are a JSON array of scalar values (or null): the POST body
// when present, otherwise the "args" query parameter as JSON. The module's
// JSON result is returned as the response body; failures map to 400/403/
// 404/500/501 with a {error, code} JSON body.
//
// Invocations run on a dedicated worker queue ("wasm-plugin") so the event
// loops are never blocked; responses are delivered through the regular
// HttpServer off-thread hop. Per-module host capabilities (log, http_get,
// kv_read, kv_put, clock) and limits (memory, instructions, timeout) come
// from the plugin config; http_get requests pass through the default SSRF
// policy and are refused for blocked/metadata addresses.
//
// Config example:
// {
//   "name": "WasmPlugin",
//   "config": {
//     "base_path": "/wasm",
//     "workers": 2,
//     "modules": [
//       {
//         "name": "greet",
//         "path": "/opt/wasm/greet.wasm",
//         "export": "run",
//         "capabilities": ["log", "clock"],
//         "limits": {"max_memory_bytes": 16777216,
//                    "max_instructions": 100000000,
//                    "timeout_ms": 50}
//       }
//     ]
//   }
// }
class WasmPlugin : public Plugin<WasmPlugin>
{
  public:
    WasmPlugin();
    ~WasmPlugin() override;

    void initAndStart(const JsonValue &config) override;
    void shutdown() override;

    // Name of the underlying runtime ("wasmtime", "null", ...), or empty
    // when no runtime could be created.
    std::string runtimeName() const;

    // Number of modules currently loaded.
    std::size_t moduleCount() const;

  private:
    struct Module
    {
        std::string name;
        std::string exportName;
        wasm::IWasmRuntime::ModuleId moduleId{0};
    };

    void loadModuleFromConfig(const JsonValue &entry);
    void registerModuleRoute(const Module &module);
    static wasm::WasmCapability parseCapabilities(const JsonValue &entry);
    static wasm::WasmLimits parseLimits(const JsonValue &entry);
    std::optional<std::string> fetchUrl(std::string_view url);
    void handleInvoke(const std::string &moduleName,
                      const std::string &exportName,
                      const HttpRequestPtr &req,
                      std::function<void(const HttpResponsePtr &)> &&callback);

    std::unique_ptr<wasm::IWasmRuntime> runtime_;
    std::shared_ptr<ultrantor::ConcurrentTaskQueue> workers_;
    std::string basePath_{"/wasm"};
    mutable std::mutex modulesMutex_;
    std::vector<Module> modules_;
    std::atomic<bool> enabled_{false};
    std::mutex kvMutex_;
    std::map<std::string, std::string> kvStore_;
    // Tracked byte budget of kvStore_ (keys + values), enforced by kv_put.
    std::size_t kvBytes_{0};
};

}  // namespace plugin
}  // namespace drogon