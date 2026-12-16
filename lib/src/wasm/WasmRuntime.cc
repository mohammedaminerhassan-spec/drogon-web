#include <drogon/wasm/WasmRuntime.h>

#include <array>
#include <utility>

#if defined(DROGON_WASM_WITH_WASMTIME)
#include <wasmtime.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#endif

namespace drogon
{
namespace wasm
{
namespace
{

WasmStatus notSupported(const char *runtimeName, const char *operation)
{
    WasmStatus status;
    status.error = WasmError::FeatureNotSupported;
    status.message = std::string(runtimeName) +
                     " runtime: no WebAssembly engine is linked in "
                     "this build, so operation '" +
                     operation + "' is unavailable";
    return status;
}

// Used by the Wasmtime-backed runtime; the NullWasmRuntime-only build
// (DROGON_USE_WASMTIME=OFF, what CI compiles) never calls it.
[[maybe_unused]] WasmStatus makeStatus(WasmError error, std::string message)
{
    WasmStatus status;
    status.error = error;
    status.message = std::move(message);
    return status;
}

}

bool hasWasmMagic(std::string_view moduleBytes)
{
    static constexpr std::array<unsigned char, 4> kMagic = {0x00, 0x61,
                                                            0x73, 0x6d};
    if (moduleBytes.size() < kMagic.size())
        return false;
    for (size_t i = 0; i < kMagic.size(); ++i)
    {
        if (static_cast<unsigned char>(moduleBytes[i]) != kMagic[i])
            return false;
    }
    return true;
}

WasmStatus NullWasmRuntime::loadModule(std::string_view moduleBytes,
                                       const WasmLimits &limits,
                                       WasmCapability capabilities,
                                       WasmHostCallbacks callbacks,
                                       ModuleId &moduleIdOut)
{
    (void)limits;
    (void)capabilities;
    (void)callbacks;
    moduleIdOut = 0;
    if (!hasWasmMagic(moduleBytes))
    {
        WasmStatus status;
        status.error = WasmError::InvalidModule;
        status.message =
            "module bytes do not start with the wasm magic prefix";
        return status;
    }
    return notSupported("null", "load");
}

WasmStatus NullWasmRuntime::invoke(ModuleId moduleId,
                                   std::string_view exportName,
                                   const JsonValue &args,
                                   JsonValue &resultOut)
{
    (void)moduleId;
    (void)exportName;
    (void)args;
    resultOut = JsonValue();
    return notSupported("null", "invoke");
}

WasmStatus NullWasmRuntime::unload(ModuleId moduleId)
{
    (void)moduleId;
    return notSupported("null", "unload");
}

#if defined(DROGON_WASM_WITH_WAMR)
WasmStatus WamrWasmRuntime::loadModule(std::string_view moduleBytes,
                                       const WasmLimits &limits,
                                       WasmCapability capabilities,
                                       WasmHostCallbacks callbacks,
                                       ModuleId &moduleIdOut)
{
    (void)limits;
    (void)capabilities;
    (void)callbacks;
    moduleIdOut = 0;
    if (!hasWasmMagic(moduleBytes))
    {
        WasmStatus status;
        status.error = WasmError::InvalidModule;
        status.message =
            "module bytes do not start with the wasm magic prefix";
        return status;
    }
    return notSupported("wamr-seam", "load");
}

WasmStatus WamrWasmRuntime::invoke(ModuleId moduleId,
                                   std::string_view exportName,
                                   const JsonValue &args,
                                   JsonValue &resultOut)
{
    (void)moduleId;
    (void)exportName;
    (void)args;
    resultOut = JsonValue();
    return notSupported("wamr-seam", "invoke");
}

WasmStatus WamrWasmRuntime::unload(ModuleId moduleId)
{
    (void)moduleId;
    return notSupported("wamr-seam", "unload");
}
#endif

#if defined(DROGON_WASM_WITH_WASMTIME)
namespace
{
struct WasmtimeModuleState
{
    wasmtime_module_t *module{nullptr};
    wasmtime_linker_t *linker{nullptr};
    wasmtime_instance_t instance{};
    WasmHostCallbacks callbacks;
    WasmCapability capabilities{WasmCapability::None};
    WasmLimits limits;
    // Base offset of the host string-argument scratch region in guest
    // memory (recorded on first use, reused every invoke so string
    // arguments stop growing guest memory monotonically).
    uint64_t scratchBase{0};
    bool scratchBaseSet{false};
    // Set when the guest grows its linear memory during an invoke. The
    // scratch region is anchored to the memory size at the first
    // invoke; once the guest grows, memory at/above that anchor can
    // hold guest data, so later host string writes fail closed instead
    // of corrupting guest state across invokes. See MemoryScratch.
    bool guestGrewMemory{false};
};

void deleteModuleStateResources(WasmtimeModuleState *state)
{
    if (state == nullptr)
        return;
    if (state->linker != nullptr)
    {
        wasmtime_linker_delete(state->linker);
        state->linker = nullptr;
    }
    if (state->module != nullptr)
    {
        wasmtime_module_delete(state->module);
        state->module = nullptr;
    }
}

std::string wasmtimeErrorMessage(wasmtime_error_t *error)
{
    if (error == nullptr)
        return "unknown wasmtime error";
    wasm_name_t message{};
    wasmtime_error_message(error, &message);
    std::string text;
    if (message.data != nullptr && message.size > 0)
        text.assign(message.data, message.size);
    wasm_name_delete(&message);
    return text;
}

std::string wasmtimeTrapMessage(wasm_trap_t *trap)
{
    if (trap == nullptr)
        return "wasm trap";
    wasm_message_t message{};
    wasm_trap_message(trap, &message);
    std::string text;
    if (message.data != nullptr && message.size > 0)
        text.assign(message.data, message.size);
    wasm_name_delete(&message);
    if (text.empty())
        text = "wasm trap";
    return text;
}

wasm_trap_t *makeTrap(const std::string &message)
{
    wasm_trap_t *trap = wasmtime_trap_new(message.data(), message.size());
    if (trap == nullptr)
        trap = wasmtime_trap_new("host trap", 9);
    return trap;
}

bool validateMemory32(wasmtime_context_t *context,
                      const wasmtime_memory_t *memory,
                      std::string &errorOut)
{
    wasm_memorytype_t *type = wasmtime_memory_type(context, memory);
    bool is64 = false;
    if (type != nullptr)
    {
        is64 = wasmtime_memorytype_is64(type);
        wasm_memorytype_delete(type);
    }
    if (is64)
    {
        errorOut =
            "memory64 exports are not supported by the drogon string "
            "ABI, which uses i32 offsets";
        return false;
    }
    return true;
}

bool callerMemory(wasmtime_caller_t *caller,
                  wasmtime_context_t *&contextOut,
                  wasmtime_memory_t &memoryOut,
                  std::string &errorOut)
{
    contextOut = wasmtime_caller_context(caller);
    if (contextOut == nullptr)
    {
        errorOut = "host call has no wasmtime context";
        return false;
    }
    wasmtime_extern_t item{};
    if (!wasmtime_caller_export_get(caller, "memory", 6, &item))
    {
        errorOut =
            "guest instance does not export linear memory named "
            "memory, which the drogon string ABI requires";
        return false;
    }
    if (item.kind != WASMTIME_EXTERN_MEMORY)
    {
        wasmtime_extern_delete(&item);
        errorOut = "export named memory is not a linear memory";
        return false;
    }
    memoryOut = item.of.memory;
    wasmtime_extern_delete(&item);
    return validateMemory32(contextOut, &memoryOut, errorOut);
}

// Current size (bytes) of the instance's exported linear memory, or
// false if the instance has no usable 32-bit memory export. Used to
// attribute memory growth to the guest (the size can only change while
// guest code runs, i.e. between the pre-call and post-call samples).
bool currentGuestMemorySize(wasmtime_context_t *context,
                            wasmtime_instance_t *instance,
                            size_t &sizeOut)
{
    wasmtime_extern_t item{};
    if (!wasmtime_instance_export_get(context, instance, "memory", 6,
                                      &item))
        return false;
    if (item.kind != WASMTIME_EXTERN_MEMORY)
    {
        wasmtime_extern_delete(&item);
        return false;
    }
    wasmtime_memory_t memory = item.of.memory;
    sizeOut = wasmtime_memory_data_size(context, &memory);
    wasmtime_extern_delete(&item);
    return true;
}

bool checkRange(uint64_t size, int32_t ptrValue, int32_t lenValue,
                std::string &errorOut)
{
    const uint64_t offset = static_cast<uint32_t>(ptrValue);
    const uint64_t length = static_cast<uint32_t>(lenValue);
    if (offset > size || length > size - offset)
    {
        errorOut =
            "guest memory range is out of bounds for the exported "
            "linear memory";
        return false;
    }
    return true;
}

bool readGuestString(wasmtime_caller_t *caller,
                     int32_t ptrValue,
                     int32_t lenValue,
                     std::string &valueOut,
                     std::string &errorOut)
{
    wasmtime_context_t *context = nullptr;
    wasmtime_memory_t memory{};
    if (!callerMemory(caller, context, memory, errorOut))
        return false;
    const uint64_t offset = static_cast<uint32_t>(ptrValue);
    const uint64_t length = static_cast<uint32_t>(lenValue);
    const size_t size = wasmtime_memory_data_size(context, &memory);
    if (!checkRange(size, ptrValue, lenValue, errorOut))
        return false;
    valueOut.clear();
    if (length == 0)
        return true;
    uint8_t *data = wasmtime_memory_data(context, &memory);
    if (data == nullptr)
    {
        errorOut = "guest linear memory has no accessible data";
        return false;
    }
    valueOut.assign(reinterpret_cast<const char *>(data + offset),
                    static_cast<size_t>(length));
    return true;
}

bool writeGuestBytes(wasmtime_caller_t *caller,
                     int32_t ptrValue,
                     std::string_view bytes,
                     std::string &errorOut)
{
    wasmtime_context_t *context = nullptr;
    wasmtime_memory_t memory{};
    if (!callerMemory(caller, context, memory, errorOut))
        return false;
    if (bytes.empty())
        return true;
    if (bytes.size() > static_cast<size_t>((std::numeric_limits<int32_t>::max)()))
    {
        errorOut = "guest result is too large for an i32 length";
        return false;
    }
    const size_t size = wasmtime_memory_data_size(context, &memory);
    if (!checkRange(size, ptrValue, static_cast<int32_t>(bytes.size()),
                    errorOut))
        return false;
    uint8_t *data = wasmtime_memory_data(context, &memory);
    if (data == nullptr)
    {
        errorOut = "guest linear memory has no accessible data";
        return false;
    }
    std::memcpy(data + static_cast<uint32_t>(ptrValue), bytes.data(),
                bytes.size());
    return true;
}

wasm_trap_t *hostLogCallback(void *env,
                             wasmtime_caller_t *caller,
                             const wasmtime_val_t *args,
                             size_t nargs,
                             wasmtime_val_t *results,
                             size_t nresults)
{
    (void)results;
    auto *state = static_cast<WasmtimeModuleState *>(env);
    if (state == nullptr || caller == nullptr || args == nullptr ||
        nargs != 2 || nresults != 0)
        return makeTrap("drogon_log: invalid host call shape");
    if (!state->callbacks.log)
        return makeTrap("drogon_log: log callback is unavailable");
    std::string line;
    std::string error;
    if (!readGuestString(caller, args[0].of.i32, args[1].of.i32, line,
                         error))
        return makeTrap("drogon_log: " + error);
    try
    {
        state->callbacks.log(line);
    }
    catch (...)
    {
        return makeTrap("drogon_log: host log callback threw");
    }
    return nullptr;
}

wasm_trap_t *hostHttpGetCallback(void *env,
                                 wasmtime_caller_t *caller,
                                 const wasmtime_val_t *args,
                                 size_t nargs,
                                 wasmtime_val_t *results,
                                 size_t nresults)
{
    auto *state = static_cast<WasmtimeModuleState *>(env);
    if (state == nullptr || caller == nullptr || args == nullptr ||
        results == nullptr || nargs != 4 || nresults != 1)
        return makeTrap("drogon_http_get: invalid host call shape");
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = -1;
    if (!state->callbacks.httpGet)
        return nullptr;
    std::string url;
    std::string error;
    if (!readGuestString(caller, args[0].of.i32, args[1].of.i32, url,
                         error))
        return makeTrap("drogon_http_get: " + error);
    std::optional<std::string> response;
    try
    {
        response = state->callbacks.httpGet(url);
    }
    catch (...)
    {
        return makeTrap("drogon_http_get: host callback threw");
    }
    if (!response.has_value())
        return nullptr;
    const int32_t capacity = args[3].of.i32;
    if (capacity < 0 ||
        response->size() >
            static_cast<size_t>(static_cast<uint32_t>(capacity)))
    {
        results[0].of.i32 = -2;
        return nullptr;
    }
    if (!writeGuestBytes(caller, args[2].of.i32, *response, error))
        return makeTrap("drogon_http_get: " + error);
    results[0].of.i32 = static_cast<int32_t>(response->size());
    return nullptr;
}

wasm_trap_t *hostKvGetCallback(void *env,
                               wasmtime_caller_t *caller,
                               const wasmtime_val_t *args,
                               size_t nargs,
                               wasmtime_val_t *results,
                               size_t nresults)
{
    auto *state = static_cast<WasmtimeModuleState *>(env);
    if (state == nullptr || caller == nullptr || args == nullptr ||
        results == nullptr || nargs != 4 || nresults != 1)
        return makeTrap("drogon_kv_get: invalid host call shape");
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = -1;
    if (!state->callbacks.kvGet)
        return nullptr;
    std::string key;
    std::string error;
    if (!readGuestString(caller, args[0].of.i32, args[1].of.i32, key,
                         error))
        return makeTrap("drogon_kv_get: " + error);
    std::optional<std::string> value;
    try
    {
        value = state->callbacks.kvGet(key);
    }
    catch (...)
    {
        return makeTrap("drogon_kv_get: host callback threw");
    }
    if (!value.has_value())
        return nullptr;
    const int32_t capacity = args[3].of.i32;
    if (capacity < 0 ||
        value->size() > static_cast<size_t>(static_cast<uint32_t>(capacity)))
    {
        results[0].of.i32 = -2;
        return nullptr;
    }
    if (!writeGuestBytes(caller, args[2].of.i32, *value, error))
        return makeTrap("drogon_kv_get: " + error);
    results[0].of.i32 = static_cast<int32_t>(value->size());
    return nullptr;
}

wasm_trap_t *hostKvPutCallback(void *env,
                               wasmtime_caller_t *caller,
                               const wasmtime_val_t *args,
                               size_t nargs,
                               wasmtime_val_t *results,
                               size_t nresults)
{
    auto *state = static_cast<WasmtimeModuleState *>(env);
    if (state == nullptr || caller == nullptr || args == nullptr ||
        results == nullptr || nargs != 4 || nresults != 1)
        return makeTrap("drogon_kv_put: invalid host call shape");
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = 0;
    if (!state->callbacks.kvPut)
        return nullptr;
    std::string key;
    std::string value;
    std::string error;
    if (!readGuestString(caller, args[0].of.i32, args[1].of.i32, key,
                         error))
        return makeTrap("drogon_kv_put: " + error);
    if (!readGuestString(caller, args[2].of.i32, args[3].of.i32, value,
                         error))
        return makeTrap("drogon_kv_put: " + error);
    bool stored = false;
    try
    {
        stored = state->callbacks.kvPut(key, value);
    }
    catch (...)
    {
        return makeTrap("drogon_kv_put: host callback threw");
    }
    results[0].of.i32 = stored ? 1 : 0;
    return nullptr;
}

wasm_trap_t *hostClockCallback(void *env,
                               wasmtime_caller_t *caller,
                               const wasmtime_val_t *args,
                               size_t nargs,
                               wasmtime_val_t *results,
                               size_t nresults)
{
    (void)caller;
    (void)args;
    auto *state = static_cast<WasmtimeModuleState *>(env);
    if (state == nullptr || results == nullptr || nargs != 0 ||
        nresults != 1)
        return makeTrap("drogon_clock_unix_ms: invalid host call shape");
    results[0].kind = WASMTIME_I64;
    if (!state->callbacks.clockUnixMs)
        return makeTrap("drogon_clock_unix_ms: clock callback is "
                        "unavailable");
    int64_t nowMs = 0;
    try
    {
        nowMs = state->callbacks.clockUnixMs();
    }
    catch (...)
    {
        return makeTrap("drogon_clock_unix_ms: host callback threw");
    }
    results[0].of.i64 = nowMs;
    return nullptr;
}

wasm_functype_t *makeFuncType(const std::vector<wasm_valkind_t> &params,
                              const std::vector<wasm_valkind_t> &results)
{
    std::vector<wasm_valtype_t *> paramTypes;
    paramTypes.reserve(params.size());
    for (wasm_valkind_t kind : params)
    {
        wasm_valtype_t *type = wasm_valtype_new(kind);
        if (type == nullptr)
        {
            for (wasm_valtype_t *owned : paramTypes)
                wasm_valtype_delete(owned);
            return nullptr;
        }
        paramTypes.push_back(type);
    }
    std::vector<wasm_valtype_t *> resultTypes;
    resultTypes.reserve(results.size());
    for (wasm_valkind_t kind : results)
    {
        wasm_valtype_t *type = wasm_valtype_new(kind);
        if (type == nullptr)
        {
            for (wasm_valtype_t *owned : paramTypes)
                wasm_valtype_delete(owned);
            for (wasm_valtype_t *owned : resultTypes)
                wasm_valtype_delete(owned);
            return nullptr;
        }
        resultTypes.push_back(type);
    }
    wasm_valtype_vec_t paramVec{};
    wasm_valtype_vec_t resultVec{};
    if (paramTypes.empty())
        wasm_valtype_vec_new_empty(&paramVec);
    else
        wasm_valtype_vec_new(&paramVec, paramTypes.size(),
                             paramTypes.data());
    if (resultTypes.empty())
        wasm_valtype_vec_new_empty(&resultVec);
    else
        wasm_valtype_vec_new(&resultVec, resultTypes.size(),
                             resultTypes.data());
    return wasm_functype_new(&paramVec, &resultVec);
}

WasmStatus defineHostFunc(wasmtime_linker_t *linker,
                          const char *name,
                          std::vector<wasm_valkind_t> params,
                          std::vector<wasm_valkind_t> results,
                          wasmtime_func_callback_t callback,
                          WasmtimeModuleState *state)
{
    wasm_functype_t *type = makeFuncType(params, results);
    if (type == nullptr)
    {
        return makeStatus(
            WasmError::HostError,
            std::string("failed to construct functype for drogon.") +
                name);
    }
    wasmtime_error_t *error = wasmtime_linker_define_func(
        linker, "drogon", 6, name, std::strlen(name), type, callback,
        state, nullptr);
    wasm_functype_delete(type);
    if (error != nullptr)
    {
        std::string message = wasmtimeErrorMessage(error);
        wasmtime_error_delete(error);
        return makeStatus(WasmError::HostError,
                          std::string("failed to define drogon.") + name +
                              ": " + message);
    }
    WasmStatus status;
    return status;
}
// Default resource bounds applied when WasmLimits leaves a field at 0.
// Previously maxInstructions defaulted to 1e12 (minutes of CPU per
// invoke) and timeoutMs defaulted to "no epoch timeout", so a single
// hostile module could pin the calling thread for a very long time.
// These defaults bound each invoke to a sane amount of work; callers
// that need more (or unbounded) set WasmLimits explicitly.
//
// kDefaultMaxInstructions: ~1e8 wasm instructions (~0.1s of typical
// wasmtime throughput). kDefaultTimeoutMs: wall-clock backstop per
// invoke. kEpochTickMs: granularity of the shared epoch ticker that
// drives the timeout (the effective timeout is rounded up to the next
// tick).
constexpr uint64_t kDefaultMaxInstructions = 100000000ULL;
constexpr uint32_t kDefaultTimeoutMs = 50;
constexpr uint64_t kEpochTickMs = 10;

bool jsonAsInt64(const JsonValue &value, int64_t &out)
{
    if (value.isBool())
    {
        out = value.asBool() ? 1 : 0;
        return true;
    }
    if (value.isInt64())
    {
        out = value.asInt64();
        return true;
    }
    if (value.isDouble())
    {
        const double number = value.asDouble();
        if (!std::isfinite(number) || std::trunc(number) != number)
            return false;
        if (number < static_cast<double>((std::numeric_limits<int64_t>::min)()) ||
            number > static_cast<double>((std::numeric_limits<int64_t>::max)()))
            return false;
        out = static_cast<int64_t>(number);
        return true;
    }
    return false;
}
struct MemoryScratch
{
    wasmtime_context_t *context{nullptr};
    WasmtimeModuleState *state{nullptr};
    wasmtime_memory_t memory{};
    bool located{false};
    bool cursorReady{false};
    uint64_t cursor{0};

    bool locate(std::string &errorOut)
    {
        if (located)
            return true;
        wasmtime_extern_t item{};
        if (!wasmtime_instance_export_get(context, &state->instance,
                                          "memory", 6, &item))
        {
            errorOut =
                "string arguments require an exported linear memory "
                "named memory";
            return false;
        }
        if (item.kind != WASMTIME_EXTERN_MEMORY)
        {
            wasmtime_extern_delete(&item);
            errorOut = "export named memory is not a linear memory";
            return false;
        }
        memory = item.of.memory;
        wasmtime_extern_delete(&item);
        if (!validateMemory32(context, &memory, errorOut))
            return false;
        located = true;
        return true;
    }

    bool writeString(std::string_view bytes,
                     int32_t &ptrOut,
                     std::string &errorOut)
    {
        if (!locate(errorOut))
            return false;
        if (!cursorReady)
        {
            // The scratch region is anchored to a fixed offset in
            // guest memory. If the guest grew its linear memory since
            // the anchor was taken (invoke() samples the size around
            // the call and sets this flag), the anchored region can
            // now hold guest data, so re-anchor above the current end
            // of memory instead of writing over it. The post-call
            // sample re-arms the flag if the guest grows again.
            if (state->guestGrewMemory)
            {
                state->scratchBase =
                    wasmtime_memory_data_size(context, &memory);
                state->guestGrewMemory = false;
            }
            if (!state->scratchBaseSet)
            {
                state->scratchBase =
                    wasmtime_memory_data_size(context, &memory);
                state->scratchBaseSet = true;
            }
            cursor = state->scratchBase;
            cursorReady = true;
        }
        size_t size = wasmtime_memory_data_size(context, &memory);
        if (cursor > size ||
            bytes.size() > static_cast<size_t>((std::numeric_limits<uint64_t>::max)()) - cursor)
        {
            errorOut = "string argument does not fit in guest memory";
            return false;
        }
        if (cursor + bytes.size() > size)
        {
            uint64_t pageSize =
                wasmtime_memory_page_size(context, &memory);
            if (pageSize == 0)
                pageSize = 65536;
            const uint64_t needed = cursor + bytes.size() - size;
            const uint64_t pages = (needed + pageSize - 1) / pageSize;
            uint64_t previousPages = 0;
            wasmtime_error_t *error = wasmtime_memory_grow(
                context, &memory, pages, &previousPages);
            if (error != nullptr)
            {
                std::string message = wasmtimeErrorMessage(error);
                wasmtime_error_delete(error);
                errorOut =
                    "failed to grow guest memory for a string "
                    "argument: " +
                    message;
                return false;
            }
            size = wasmtime_memory_data_size(context, &memory);
        }
        if (cursor + bytes.size() > size)
        {
            errorOut = "string argument does not fit in guest memory";
            return false;
        }
        if (cursor >
            static_cast<uint64_t>((std::numeric_limits<int32_t>::max)()))
        {
            errorOut =
                "string argument offset exceeds the i32 ABI range";
            return false;
        }
        if (!bytes.empty())
        {
            uint8_t *data = wasmtime_memory_data(context, &memory);
            if (data == nullptr)
            {
                errorOut = "guest linear memory has no accessible data";
                return false;
            }
            std::memcpy(data + cursor, bytes.data(), bytes.size());
        }
        ptrOut = static_cast<int32_t>(cursor);
        cursor += bytes.size();
        return true;
    }
};

int64_t limiterMemoryBytes(const WasmLimits &limits)
{
    if (limits.maxMemoryBytes == 0)
        return -1;
    if (limits.maxMemoryBytes >
        static_cast<size_t>((std::numeric_limits<int64_t>::max)()))
        return (std::numeric_limits<int64_t>::max)();
    return static_cast<int64_t>(limits.maxMemoryBytes);
}

}

struct WasmtimeWasmRuntime::Impl
{
    std::mutex mutex;
    wasm_engine_t *engine{nullptr};
    wasmtime_store_t *store{nullptr};
    wasmtime_context_t *context{nullptr};
    std::string initError;
    uint64_t nextId{1};
    std::unordered_map<uint64_t, std::unique_ptr<WasmtimeModuleState>>
        modules;

    // Shared epoch ticker. A single reusable thread advances the
    // engine epoch every kEpochTickMs for the runtime's lifetime, so
    // each invoke can set an epoch deadline *relative* to the current
    // tick count. This replaces the old per-invoke EpochWatchdog
    // thread (one std::thread per invoke) and fixes the absolute
    // deadline accumulating across invokes (which made every invoke
    // after the first timed-out one trap immediately). epochTicks
    // mirrors the engine epoch, which wasmtime starts at 0; the
    // relative deadlines below rely on that alignment.
    std::atomic<uint64_t> epochTicks{0};
    std::atomic<bool> tickerStop{false};
    std::thread epochTicker;

    Impl()
    {
        wasm_config_t *config = wasm_config_new();
        if (config == nullptr)
        {
            initError = "wasmtime failed to create a wasm config";
            return;
        }
        wasmtime_config_consume_fuel_set(config, true);
        wasmtime_config_epoch_interruption_set(config, true);
        wasmtime_config_wasm_multi_value_set(config, true);
#if defined(WASMTIME_FEATURE_GC)
        wasmtime_config_wasm_reference_types_set(config, true);
#endif
        engine = wasm_engine_new_with_config(config);
        if (engine == nullptr)
        {
            initError = "wasmtime failed to create a wasm engine";
            return;
        }
        store = wasmtime_store_new(engine, nullptr, nullptr);
        if (store == nullptr)
        {
            initError = "wasmtime failed to create a store";
            return;
        }
        context = wasmtime_store_context(store);
        if (context == nullptr)
        {
            initError = "wasmtime failed to obtain the store context";
            return;
        }
        wasmtime_context_set_epoch_deadline(
            context, static_cast<uint64_t>(1) << 62);
        wasmtime_store_limiter(store, -1, -1, -1, -1, -1);
        epochTicker = std::thread([this]() {
            while (!tickerStop.load(std::memory_order_acquire))
            {
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(kEpochTickMs));
                if (tickerStop.load(std::memory_order_acquire))
                    break;
                wasmtime_engine_increment_epoch(engine);
                epochTicks.fetch_add(1, std::memory_order_release);
            }
        });
    }

    Impl(const Impl &) = delete;
    Impl &operator=(const Impl &) = delete;

    ~Impl()
    {
        // Stop the ticker before tearing the engine down: it touches
        // engine on every tick.
        tickerStop.store(true, std::memory_order_release);
        if (epochTicker.joinable())
            epochTicker.join();
        for (auto &entry : modules)
            deleteModuleStateResources(entry.second.get());
        modules.clear();
        if (store != nullptr)
        {
            wasmtime_store_delete(store);
            store = nullptr;
            context = nullptr;
        }
        if (engine != nullptr)
        {
            wasm_engine_delete(engine);
            engine = nullptr;
        }
    }

    bool ready() const
    {
        return engine != nullptr && store != nullptr && context != nullptr;
    }
};

WasmtimeWasmRuntime::WasmtimeWasmRuntime()
    : impl_(std::make_unique<Impl>())
{
}

WasmtimeWasmRuntime::~WasmtimeWasmRuntime() = default;

WasmStatus WasmtimeWasmRuntime::loadModule(std::string_view moduleBytes,
                                           const WasmLimits &limits,
                                           WasmCapability capabilities,
                                           WasmHostCallbacks callbacks,
                                           ModuleId &moduleIdOut)
{
    moduleIdOut = 0;
    if (impl_ == nullptr || !impl_->ready())
    {
        const std::string detail =
            impl_ != nullptr ? impl_->initError : "runtime has no state";
        return makeStatus(WasmError::HostError,
                          "wasmtime runtime is not initialized: " +
                              detail);
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!hasWasmMagic(moduleBytes))
    {
        return makeStatus(
            WasmError::InvalidModule,
            "module bytes do not start with the wasm magic prefix");
    }

    auto state = std::make_unique<WasmtimeModuleState>();
    state->callbacks = std::move(callbacks);
    state->capabilities = capabilities;
    state->limits = limits;
    state->linker = wasmtime_linker_new(impl_->engine);
    if (state->linker == nullptr)
    {
        return makeStatus(WasmError::HostError,
                          "wasmtime failed to create a linker");
    }

    WasmStatus defineStatus;
    if (hasCapability(capabilities, WasmCapability::Log) &&
        state->callbacks.log)
    {
        defineStatus = defineHostFunc(state->linker, "drogon_log",
                                      {WASM_I32, WASM_I32}, {},
                                      &hostLogCallback, state.get());
    }
    if (defineStatus.ok() &&
        hasCapability(capabilities, WasmCapability::HttpGet) &&
        state->callbacks.httpGet)
    {
        defineStatus =
            defineHostFunc(state->linker, "drogon_http_get",
                           {WASM_I32, WASM_I32, WASM_I32, WASM_I32},
                           {WASM_I32}, &hostHttpGetCallback, state.get());
    }
    if (defineStatus.ok() &&
        hasCapability(capabilities, WasmCapability::KvRead) &&
        state->callbacks.kvGet)
    {
        defineStatus =
            defineHostFunc(state->linker, "drogon_kv_get",
                           {WASM_I32, WASM_I32, WASM_I32, WASM_I32},
                           {WASM_I32}, &hostKvGetCallback, state.get());
    }
    if (defineStatus.ok() &&
        hasCapability(capabilities, WasmCapability::KvPut) &&
        state->callbacks.kvPut)
    {
        defineStatus =
            defineHostFunc(state->linker, "drogon_kv_put",
                           {WASM_I32, WASM_I32, WASM_I32, WASM_I32},
                           {WASM_I32}, &hostKvPutCallback, state.get());
    }
    if (defineStatus.ok() &&
        hasCapability(capabilities, WasmCapability::Clock) &&
        state->callbacks.clockUnixMs)
    {
        defineStatus = defineHostFunc(state->linker,
                                      "drogon_clock_unix_ms", {}, {WASM_I64},
                                      &hostClockCallback, state.get());
    }
    if (!defineStatus.ok())
    {
        deleteModuleStateResources(state.get());
        return defineStatus;
    }

    wasmtime_module_t *module = nullptr;
    wasmtime_error_t *error = wasmtime_module_new(
        impl_->engine,
        reinterpret_cast<const uint8_t *>(moduleBytes.data()),
        moduleBytes.size(), &module);
    if (error != nullptr)
    {
        std::string message = wasmtimeErrorMessage(error);
        wasmtime_error_delete(error);
        deleteModuleStateResources(state.get());
        return makeStatus(WasmError::InvalidModule,
                          "wasmtime_module_new failed: " + message);
    }
    state->module = module;

    wasm_trap_t *trap = nullptr;
    error = wasmtime_linker_instantiate(state->linker, impl_->context,
                                        state->module, &state->instance,
                                        &trap);
    if (error != nullptr)
    {
        std::string message = wasmtimeErrorMessage(error);
        wasmtime_error_delete(error);
        deleteModuleStateResources(state.get());
        return makeStatus(
            WasmError::InvalidModule,
            "wasmtime_linker_instantiate failed, usually because a "
            "guest import has no permitted host definition: " +
                message);
    }
    if (trap != nullptr)
    {
        std::string message = wasmtimeTrapMessage(trap);
        wasm_trap_delete(trap);
        deleteModuleStateResources(state.get());
        return makeStatus(WasmError::Trap,
                          "module start function trapped: " + message);
    }

    wasmtime_store_limiter(impl_->store, limiterMemoryBytes(limits), -1,
                           -1, -1, -1);

    uint64_t moduleId = impl_->nextId;
    if (moduleId == 0)
        moduleId = 1;
    ++impl_->nextId;
    if (impl_->nextId == 0)
        impl_->nextId = 1;
    impl_->modules.emplace(moduleId, std::move(state));
    moduleIdOut = moduleId;
    WasmStatus status;
    return status;
}

WasmStatus WasmtimeWasmRuntime::invoke(ModuleId moduleId,
                                       std::string_view exportName,
                                       const JsonValue &args,
                                       JsonValue &resultOut)
{
    resultOut = JsonValue();
    if (impl_ == nullptr || !impl_->ready())
    {
        const std::string detail =
            impl_ != nullptr ? impl_->initError : "runtime has no state";
        return makeStatus(WasmError::HostError,
                          "wasmtime runtime is not initialized: " +
                              detail);
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto found = impl_->modules.find(moduleId);
    if (found == impl_->modules.end())
    {
        return makeStatus(WasmError::NotFound,
                          "unknown wasmtime module id " +
                              std::to_string(moduleId));
    }
    WasmtimeModuleState *state = found->second.get();
    if (exportName.empty())
    {
        return makeStatus(WasmError::NotFound,
                          "export name is empty");
    }

    wasmtime_extern_t item{};
    if (!wasmtime_instance_export_get(impl_->context, &state->instance,
                                      exportName.data(), exportName.size(),
                                      &item))
    {
        return makeStatus(WasmError::NotFound,
                          "guest instance has no export named " +
                              std::string(exportName));
    }
    if (item.kind != WASMTIME_EXTERN_FUNC)
    {
        wasmtime_extern_delete(&item);
        return makeStatus(WasmError::HostError,
                          "export named " + std::string(exportName) +
                              " is not a function");
    }
    wasmtime_func_t func = item.of.func;
    wasmtime_extern_delete(&item);

    wasm_functype_t *funcType =
        wasmtime_func_type(impl_->context, &func);
    if (funcType == nullptr)
    {
        return makeStatus(WasmError::HostError,
                          "failed to obtain the type of export " +
                              std::string(exportName));
    }
    std::vector<wasm_valkind_t> paramKinds;
    std::vector<wasm_valkind_t> resultKinds;
    if (const wasm_valtype_vec_t *params =
            wasm_functype_params(funcType))
    {
        paramKinds.reserve(params->size);
        for (size_t i = 0; i < params->size; ++i)
            paramKinds.push_back(wasm_valtype_kind(params->data[i]));
    }
    if (const wasm_valtype_vec_t *results =
            wasm_functype_results(funcType))
    {
        resultKinds.reserve(results->size);
        for (size_t i = 0; i < results->size; ++i)
            resultKinds.push_back(wasm_valtype_kind(results->data[i]));
    }
    wasm_functype_delete(funcType);

    std::vector<JsonValue> argValues;
    if (args.isNull())
    {
        argValues.clear();
    }
    else if (args.isArray())
    {
        argValues = args.elements();
    }
    else
    {
        return makeStatus(
            WasmError::HostError,
            "invoke args must be null or an array of scalar values");
    }

    std::vector<wasmtime_val_t> callArgs;
    callArgs.reserve(paramKinds.size());
    MemoryScratch scratch;
    scratch.context = impl_->context;
    scratch.state = state;
    size_t paramIndex = 0;
    for (const JsonValue &arg : argValues)
    {
        if (arg.isString())
        {
            const std::string_view text = arg.asStringView();
            if (paramIndex + 1 >= paramKinds.size() ||
                paramKinds[paramIndex] != WASM_I32 ||
                paramKinds[paramIndex + 1] != WASM_I32)
            {
                return makeStatus(
                    WasmError::HostError,
                    "string argument does not match an (i32 ptr, i32 "
                    "len) parameter pair at position " +
                        std::to_string(paramIndex));
            }
            if (text.size() >
                static_cast<size_t>((std::numeric_limits<int32_t>::max)()))
            {
                return makeStatus(
                    WasmError::HostError,
                    "string argument is too large for an i32 length");
            }
            int32_t ptrValue = 0;
            std::string error;
            if (!scratch.writeString(text, ptrValue, error))
                return makeStatus(WasmError::HostError, error);
            wasmtime_val_t ptrVal{};
            ptrVal.kind = WASMTIME_I32;
            ptrVal.of.i32 = ptrValue;
            wasmtime_val_t lenVal{};
            lenVal.kind = WASMTIME_I32;
            lenVal.of.i32 = static_cast<int32_t>(text.size());
            callArgs.push_back(ptrVal);
            callArgs.push_back(lenVal);
            paramIndex += 2;
            continue;
        }
        if (paramIndex >= paramKinds.size())
        {
            return makeStatus(
                WasmError::HostError,
                "too many invoke arguments for export " +
                    std::string(exportName));
        }
        const wasm_valkind_t kind = paramKinds[paramIndex];
        wasmtime_val_t val{};
        int64_t signedValue = 0;
        double doubleValue = 0.0;
        if (kind == WASM_I32)
        {
            if (!jsonAsInt64(arg, signedValue) ||
                signedValue < (std::numeric_limits<int32_t>::min)() ||
                signedValue > (std::numeric_limits<int32_t>::max)())
            {
                return makeStatus(
                    WasmError::HostError,
                    "argument at position " +
                        std::to_string(paramIndex) +
                        " is not an integer that fits i32");
            }
            val.kind = WASMTIME_I32;
            val.of.i32 = static_cast<int32_t>(signedValue);
        }
        else if (kind == WASM_I64)
        {
            if (!jsonAsInt64(arg, signedValue))
            {
                return makeStatus(
                    WasmError::HostError,
                    "argument at position " +
                        std::to_string(paramIndex) +
                        " is not an integer that fits i64");
            }
            val.kind = WASMTIME_I64;
            val.of.i64 = signedValue;
        }
        else if (kind == WASM_F32)
        {
            if (arg.isBool())
                doubleValue = arg.asBool() ? 1.0 : 0.0;
            else if (arg.isNumeric())
                doubleValue = arg.asDouble();
            else
            {
                return makeStatus(
                    WasmError::HostError,
                    "argument at position " +
                        std::to_string(paramIndex) +
                        " is not a number for f32");
            }
            val.kind = WASMTIME_F32;
            val.of.f32 = static_cast<float>(doubleValue);
        }
        else if (kind == WASM_F64)
        {
            if (arg.isBool())
                doubleValue = arg.asBool() ? 1.0 : 0.0;
            else if (arg.isNumeric())
                doubleValue = arg.asDouble();
            else
            {
                return makeStatus(
                    WasmError::HostError,
                    "argument at position " +
                        std::to_string(paramIndex) +
                        " is not a number for f64");
            }
            val.kind = WASMTIME_F64;
            val.of.f64 = doubleValue;
        }
        else if (kind == WASM_EXTERNREF)
        {
#if defined(WASMTIME_FEATURE_GC)
            if (!arg.isNull())
            {
                return makeStatus(
                    WasmError::HostError,
                    "non null values cannot be marshaled to an "
                    "externref parameter");
            }
            val.kind = WASMTIME_EXTERNREF;
            wasmtime_externref_set_null(&val.of.externref);
#else
            (void)arg;
            return makeStatus(
                WasmError::HostError,
                "externref parameters are not supported by this "
                "wasmtime build");
#endif
        }
        else if (kind == WASM_FUNCREF)
        {
            if (!arg.isNull())
            {
                return makeStatus(
                    WasmError::HostError,
                    "non null values cannot be marshaled to a "
                    "funcref parameter");
            }
            val.kind = WASMTIME_FUNCREF;
            wasmtime_funcref_set_null(&val.of.funcref);
        }
        else
        {
            return makeStatus(
                WasmError::HostError,
                "unsupported wasm parameter kind at position " +
                    std::to_string(paramIndex));
        }
        callArgs.push_back(val);
        ++paramIndex;
    }
    if (paramIndex != paramKinds.size())
    {
        return makeStatus(
            WasmError::HostError,
            "invoke argument count mismatch for export " +
                std::string(exportName) + ": supplied " +
                std::to_string(paramIndex) + " wasm values for " +
                std::to_string(paramKinds.size()) + " parameters");
    }

    wasmtime_store_limiter(impl_->store,
                           limiterMemoryBytes(state->limits), -1, -1, -1,
                           -1);
    // Sane non-zero default: previously maxInstructions==0 fell back
    // to 1e12 instructions (minutes of CPU), letting a hostile module
    // pin the calling thread. Callers that need more set the field.
    const uint64_t fuel = state->limits.maxInstructions > 0
                              ? state->limits.maxInstructions
                              : kDefaultMaxInstructions;
    wasmtime_error_t *fuelError =
        wasmtime_context_set_fuel(impl_->context, fuel);
    if (fuelError != nullptr)
    {
        std::string message = wasmtimeErrorMessage(fuelError);
        wasmtime_error_delete(fuelError);
        return makeStatus(WasmError::HostError,
                          "failed to set wasmtime fuel: " + message);
    }
    // Epoch interruption bounds wall-clock time. timeoutMs==0 now means
    // the sane kDefaultTimeoutMs backstop (not "unbounded"). The
    // deadline is set *relative* to the shared ticker's current tick so
    // it does not accumulate across invokes (the old absolute deadline
    // of 1 trapped every invoke after the first timed-out one). The
    // effective timeout rounds up to the next kEpochTickMs tick.
    const uint32_t effectiveTimeoutMs =
        state->limits.timeoutMs > 0 ? state->limits.timeoutMs
                                    : kDefaultTimeoutMs;
    const uint64_t epochTicksNeeded =
        (static_cast<uint64_t>(effectiveTimeoutMs) + kEpochTickMs - 1) /
        kEpochTickMs;
    const uint64_t epochBase =
        impl_->epochTicks.load(std::memory_order_acquire);
    wasmtime_context_set_epoch_deadline(impl_->context,
                                        epochBase + epochTicksNeeded);

    // Sample the guest memory size immediately before the call. The
    // host only grows memory during argument marshaling (above), so
    // any increase observed after the call is attributable to the
    // guest. This lets a later invoke re-anchor the string-argument
    // scratch region instead of writing over guest data the guest
    // placed via memory.grow (which would corrupt guest state).
    size_t memorySizeBeforeCall = 0;
    const bool haveMemorySampleBeforeCall =
        currentGuestMemorySize(impl_->context, &state->instance,
                               memorySizeBeforeCall);

    std::vector<wasmtime_val_t> callResults(resultKinds.size());
    wasm_trap_t *trap = nullptr;
    wasmtime_error_t *callError = wasmtime_func_call(
        impl_->context, &func,
        callArgs.empty() ? nullptr : callArgs.data(), callArgs.size(),
        callResults.empty() ? nullptr : callResults.data(),
        callResults.size(), &trap);

    if (haveMemorySampleBeforeCall)
    {
        size_t memorySizeAfterCall = 0;
        if (currentGuestMemorySize(impl_->context, &state->instance,
                                   memorySizeAfterCall) &&
            memorySizeAfterCall > memorySizeBeforeCall)
            state->guestGrewMemory = true;
    }

    auto unrootResults = [&callResults]() {
#if defined(WASMTIME_FEATURE_GC)
        for (wasmtime_val_t &value : callResults)
        {
            if (value.kind == WASMTIME_EXTERNREF ||
                value.kind == WASMTIME_ANYREF ||
                value.kind == WASMTIME_EXNREF)
                wasmtime_val_unroot(&value);
        }
#else
        (void)callResults;
#endif
    };

    if (callError != nullptr)
    {
        std::string message = wasmtimeErrorMessage(callError);
        wasmtime_error_delete(callError);
        unrootResults();
        return makeStatus(WasmError::HostError,
                          "wasmtime_func_call failed: " + message);
    }
    if (trap != nullptr)
    {
        std::string message = wasmtimeTrapMessage(trap);
        wasm_trap_delete(trap);
        unrootResults();
        return makeStatus(WasmError::Trap, message);
    }

    for (size_t i = 0; i < callResults.size(); ++i)
    {
        const wasmtime_val_t &value = callResults[i];
        if (value.kind != WASMTIME_I32 && value.kind != WASMTIME_I64 &&
            value.kind != WASMTIME_F32 && value.kind != WASMTIME_F64 &&
            value.kind != WASMTIME_FUNCREF
#if defined(WASMTIME_FEATURE_GC)
            && value.kind != WASMTIME_EXTERNREF &&
            value.kind != WASMTIME_ANYREF && value.kind != WASMTIME_EXNREF
#endif
        )
        {
            unrootResults();
            return makeStatus(
                WasmError::HostError,
                "unsupported wasm result kind at position " +
                    std::to_string(i));
        }
    }

    auto convertResult = [](const wasmtime_val_t &value) {
        JsonValue converted;
        if (value.kind == WASMTIME_I32)
            converted = JsonValue(static_cast<int64_t>(value.of.i32));
        else if (value.kind == WASMTIME_I64)
            converted = JsonValue(value.of.i64);
        else if (value.kind == WASMTIME_F32)
            converted = JsonValue(static_cast<double>(value.of.f32));
        else if (value.kind == WASMTIME_F64)
            converted = JsonValue(value.of.f64);
        else
            converted = JsonValue();
        return converted;
    };

    JsonValue converted;
    if (callResults.empty())
    {
        converted = JsonValue();
    }
    else if (callResults.size() == 1)
    {
#if defined(WASMTIME_FEATURE_GC)
        if (callResults[0].kind == WASMTIME_EXTERNREF &&
            !wasmtime_externref_is_null(&callResults[0].of.externref))
        {
            unrootResults();
            return makeStatus(
                WasmError::HostError,
                "non null externref result cannot be marshaled to "
                "JsonValue");
        }
        if (callResults[0].kind == WASMTIME_ANYREF ||
            callResults[0].kind == WASMTIME_EXNREF)
        {
            unrootResults();
            return makeStatus(
                WasmError::HostError,
                "reference result cannot be marshaled to JsonValue");
        }
#endif
        if (callResults[0].kind == WASMTIME_FUNCREF &&
            !wasmtime_funcref_is_null(&callResults[0].of.funcref))
        {
            unrootResults();
            return makeStatus(
                WasmError::HostError,
                "non null funcref result cannot be marshaled to "
                "JsonValue");
        }
        converted = convertResult(callResults[0]);
    }
    else
    {
        JsonValue array(JsonValue::Type::Array);
        for (const wasmtime_val_t &value : callResults)
        {
#if defined(WASMTIME_FEATURE_GC)
            if (value.kind == WASMTIME_EXTERNREF &&
                !wasmtime_externref_is_null(&value.of.externref))
            {
                unrootResults();
                return makeStatus(
                    WasmError::HostError,
                    "non null externref result cannot be marshaled "
                    "to JsonValue");
            }
            if (value.kind == WASMTIME_ANYREF ||
                value.kind == WASMTIME_EXNREF)
            {
                unrootResults();
                return makeStatus(
                    WasmError::HostError,
                    "reference result cannot be marshaled to "
                    "JsonValue");
            }
#endif
            if (value.kind == WASMTIME_FUNCREF &&
                !wasmtime_funcref_is_null(&value.of.funcref))
            {
                unrootResults();
                return makeStatus(
                    WasmError::HostError,
                    "non null funcref result cannot be marshaled to "
                    "JsonValue");
            }
            array.append(convertResult(value));
        }
        converted = std::move(array);
    }
    unrootResults();
    resultOut = std::move(converted);
    WasmStatus status;
    return status;
}

WasmStatus WasmtimeWasmRuntime::unload(ModuleId moduleId)
{
    if (impl_ == nullptr)
    {
        return makeStatus(WasmError::NotFound,
                          "unknown wasmtime module id " +
                              std::to_string(moduleId));
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto found = impl_->modules.find(moduleId);
    if (found == impl_->modules.end())
    {
        return makeStatus(WasmError::NotFound,
                          "unknown wasmtime module id " +
                              std::to_string(moduleId));
    }
    // KNOWN LIMITATION (store-memory retention): every module is
    // instantiated into one shared wasmtime store/context. unload()
    // releases the module + linker, but wasmtime keeps the instance's
    // guest-memory allocations attached to the shared store until the
    // store itself is destroyed (runtime teardown). Heavy load/unload
    // churn therefore retains store memory. The clean fix is a
    // per-module wasmtime_store_t (deleted here, freeing the instance),
    // which is a larger refactor of the invoke/load path; it is
    // intentionally not done here to avoid an untested rewrite of the
    // engine-interaction path. Until then, prefer unloading modules
    // sparingly, or recreate the runtime to reclaim store memory.
    deleteModuleStateResources(found->second.get());
    impl_->modules.erase(found);
    WasmStatus status;
    return status;
}
#endif

std::unique_ptr<IWasmRuntime> createDefaultWasmRuntime()
{
#if defined(DROGON_WASM_WITH_WASMTIME)
    return std::make_unique<WasmtimeWasmRuntime>();
#else
    return std::make_unique<NullWasmRuntime>();
#endif
}

}
}
