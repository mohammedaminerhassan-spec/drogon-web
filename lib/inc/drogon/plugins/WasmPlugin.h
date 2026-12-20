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
#include <unordered_map>
#include <vector>

namespace drogon
{
class HttpClient;
namespace plugin
{

class WasmPlugin : public Plugin<WasmPlugin>,
                   public std::enable_shared_from_this<WasmPlugin>
{
  public:
    WasmPlugin();
    ~WasmPlugin() override;

    void initAndStart(const JsonValue &config) override;
    void shutdown() override;

    std::string runtimeName() const;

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
    std::size_t kvBytes_{0};
    // Per-origin HTTP client cache for the guest drogon_http_get
    // host function, so repeated fetches to the same origin reuse
    // connections instead of building a fresh client each time.
    std::mutex fetchClientsMutex_;
    std::unordered_map<std::string, std::shared_ptr<drogon::HttpClient>>
        fetchClients_;
};

}
}