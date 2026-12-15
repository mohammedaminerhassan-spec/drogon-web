#pragma once

#include <drogon/JsonValue.h>
#include <drogon/exports.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace drogon
{
namespace wasm
{
enum class WasmError
{
    Ok,
    FeatureNotSupported,
    InvalidModule,
    CapabilityDenied,
    Trap,
    HostError,
    NotFound,
};

struct WasmStatus
{
    WasmError error{WasmError::Ok};
    std::string message;
    bool ok() const
    {
        return error == WasmError::Ok;
    }
    explicit operator bool() const
    {
        return ok();
    }
};

inline std::string_view toStringView(WasmError error)
{
    switch (error)
    {
        case WasmError::Ok:
            return "ok";
        case WasmError::FeatureNotSupported:
            return "feature_not_supported";
        case WasmError::InvalidModule:
            return "invalid_module";
        case WasmError::CapabilityDenied:
            return "capability_denied";
        case WasmError::Trap:
            return "trap";
        case WasmError::HostError:
            return "host_error";
        case WasmError::NotFound:
            return "not_found";
    }
    return "unknown";
}

enum class WasmCapability : uint32_t
{
    None = 0,
    Log = 1u << 0,
    HttpGet = 1u << 1,
    KvRead = 1u << 2,
    KvPut = 1u << 3,
    Clock = 1u << 4,
};

inline WasmCapability operator|(WasmCapability a, WasmCapability b)
{
    return static_cast<WasmCapability>(static_cast<uint32_t>(a) |
                                       static_cast<uint32_t>(b));
}

inline WasmCapability operator&(WasmCapability a, WasmCapability b)
{
    return static_cast<WasmCapability>(static_cast<uint32_t>(a) &
                                       static_cast<uint32_t>(b));
}

inline bool hasCapability(WasmCapability granted, WasmCapability wanted)
{
    return (granted & wanted) == wanted &&
           wanted != WasmCapability::None;
}

struct WasmLimits
{
    size_t maxMemoryBytes{0};
    uint64_t maxInstructions{0};
    uint32_t timeoutMs{0};
};

struct WasmHostCallbacks
{
    std::function<void(std::string_view line)> log;
    std::function<std::optional<std::string>(std::string_view url)> httpGet;
    std::function<std::optional<std::string>(std::string_view key)> kvGet;
    std::function<bool(std::string_view key, std::string_view value)> kvPut;
    std::function<int64_t()> clockUnixMs;
};

class DROGON_EXPORT IWasmRuntime
{
  public:
    using ModuleId = uint64_t;
    virtual ~IWasmRuntime() = default;
    virtual std::string name() const = 0;
    virtual WasmStatus loadModule(std::string_view moduleBytes,
                                  const WasmLimits &limits,
                                  WasmCapability capabilities,
                                  WasmHostCallbacks callbacks,
                                  ModuleId &moduleIdOut) = 0;
    virtual WasmStatus invoke(ModuleId moduleId,
                              std::string_view exportName,
                              const JsonValue &args,
                              JsonValue &resultOut) = 0;
    virtual WasmStatus unload(ModuleId moduleId) = 0;
};
class DROGON_EXPORT NullWasmRuntime : public IWasmRuntime
{
  public:
    std::string name() const override
    {
        return "null";
    }
    WasmStatus loadModule(std::string_view moduleBytes,
                          const WasmLimits &limits,
                          WasmCapability capabilities,
                          WasmHostCallbacks callbacks,
                          ModuleId &moduleIdOut) override;
    WasmStatus invoke(ModuleId moduleId,
                      std::string_view exportName,
                      const JsonValue &args,
                      JsonValue &resultOut) override;
    WasmStatus unload(ModuleId moduleId) override;
};

#if defined(DROGON_WASM_WITH_WAMR)
class DROGON_EXPORT WamrWasmRuntime : public IWasmRuntime
{
  public:
    std::string name() const override
    {
        return "wamr-seam";
    }
    WasmStatus loadModule(std::string_view moduleBytes,
                          const WasmLimits &limits,
                          WasmCapability capabilities,
                          WasmHostCallbacks callbacks,
                          ModuleId &moduleIdOut) override;
    WasmStatus invoke(ModuleId moduleId,
                      std::string_view exportName,
                      const JsonValue &args,
                      JsonValue &resultOut) override;
    WasmStatus unload(ModuleId moduleId) override;
};
#endif

#if defined(DROGON_WASM_WITH_WASMTIME)
// Thread contract: WasmtimeWasmRuntime serializes all store/module
// access on one internal mutex (single store/context). Calls from
// multiple threads are safe but run one at a time. Host callbacks
// must not re-enter the same runtime instance (that would deadlock).
class DROGON_EXPORT WasmtimeWasmRuntime : public IWasmRuntime
{
  public:
    WasmtimeWasmRuntime();
    ~WasmtimeWasmRuntime() override;
    WasmtimeWasmRuntime(const WasmtimeWasmRuntime &) = delete;
    WasmtimeWasmRuntime &operator=(const WasmtimeWasmRuntime &) = delete;
    std::string name() const override
    {
        return "wasmtime";
    }
    WasmStatus loadModule(std::string_view moduleBytes,
                          const WasmLimits &limits,
                          WasmCapability capabilities,
                          WasmHostCallbacks callbacks,
                          ModuleId &moduleIdOut) override;
    WasmStatus invoke(ModuleId moduleId,
                      std::string_view exportName,
                      const JsonValue &args,
                      JsonValue &resultOut) override;
    WasmStatus unload(ModuleId moduleId) override;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
#endif
DROGON_EXPORT std::unique_ptr<IWasmRuntime> createDefaultWasmRuntime();
DROGON_EXPORT bool hasWasmMagic(std::string_view moduleBytes);

}
}
