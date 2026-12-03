#include "pch.h"
#include "DlssNr_GameNrRuntime.h"
#include "DlssNr_CompatibilityRuntime.h"
#include "DlssNr_GameNr.h"
#include <Config.h>
#include <Logger.h>
#include <d3d12.h>
#include <dxgi.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace DlssNr::GameNr
{
namespace
{
struct Entry
{
    std::shared_ptr<CompatibilityRuntime> runtime;
    EvaluateFunction evaluate = nullptr;
    ReleaseFunction release = nullptr;
    std::mutex calls;
    bool released = false;
};
std::mutex mutex;
std::unordered_map<const NVSDK_NGX_Handle*, std::shared_ptr<Entry>> live;
std::atomic<size_t> liveCount { 0 };
std::unordered_set<uint64_t> refusedAdapters;
uint64_t AdapterKey(LUID luid)
{
    return (static_cast<uint64_t>(static_cast<uint32_t>(luid.HighPart)) << 32) | luid.LowPart;
}
bool DriverRefused(ID3D12Device* device)
{
    const auto key = AdapterKey(device->GetAdapterLuid());
    std::lock_guard lock(mutex);
    return refusedAdapters.contains(key);
}
// Keep model modules/device initialization alive across game toggles, including failed creates.
std::vector<std::shared_ptr<CompatibilityRuntime>> retained;

template <class T> std::optional<T> Read(const NVSDK_NGX_Parameter* params, const char* key)
{
    T value {};
    return params && params->Get(key, &value) == NVSDK_NGX_Result_Success ? std::optional<T>(value) : std::nullopt;
}
std::string Text(std::optional<unsigned int> value) { return value ? std::to_string(*value) : "unset"; }
std::string Text(std::optional<float> value) { return value ? std::format("{:.2f}", *value) : "unset"; }
void LogGameSettings(const NVSDK_NGX_Parameter* params)
{
    const auto preset = Read<unsigned int>(params, "DLSSNR.Hint.Render.Preset");
    LOG_INFO("DLSS-NR (game): requested settings: Preset={} -> {}, Style={}, Intensity={}, LocalStructure={}, "
             "LocalTone={}, SkinStructure={}, AutoMask={}, Size={}x{}",
             Text(preset), ModelName(preset), Text(Read<unsigned int>(params, "DLSSNR.Style")),
             Text(Read<float>(params, "DLSSNR.Intensity")), Text(Read<float>(params, "DLSSNR.LocalStructureStrength")),
             Text(Read<float>(params, "DLSSNR.LocalToneStrength")),
             Text(Read<float>(params, "DLSSNR.SkinStructureStrength")),
             Text(Read<unsigned int>(params, "DLSSNR.UseAutoMask")), Text(Read<unsigned int>(params, "DLSSNR.Width")),
             Text(Read<unsigned int>(params, "DLSSNR.Height")));
}
void RetainLocked(const std::shared_ptr<CompatibilityRuntime>& runtime)
{
    if (runtime && std::find(retained.begin(), retained.end(), runtime) == retained.end())
        retained.push_back(runtime);
}
void Register(NVSDK_NGX_Handle* handle, std::shared_ptr<Entry> entry, const NVSDK_NGX_Parameter* params)
{
    {
        std::lock_guard lock(mutex);
        live[handle] = std::move(entry);
        liveCount.store(live.size(), std::memory_order_release);
    }
    LogGameSettings(params);
    // Session-only override survives config/profile reloads, but never changes the saved NR setting.
    Config::Instance()->DlssNrEnabled.set_volatile_value(false);
}
std::shared_ptr<Entry> Find(const NVSDK_NGX_Handle* handle)
{
    std::lock_guard lock(mutex);
    const auto it = live.find(handle);
    return it == live.end() ? nullptr : it->second;
}
} // namespace

void RegisterDriver(NVSDK_NGX_Handle* handle, EvaluateFunction evaluate, ReleaseFunction release,
                    const NVSDK_NGX_Parameter* params)
{
    if (!handle)
        return;
    auto entry = std::make_shared<Entry>();
    entry->evaluate = evaluate;
    entry->release = release;
    Register(handle, std::move(entry), params);
}

NVSDK_NGX_Result CreateDirect(ID3D12GraphicsCommandList* commands, NVSDK_NGX_Parameter* params,
                              NVSDK_NGX_Handle** handle)
{
    if (!commands || !handle)
        return NVSDK_NGX_Result_Fail;
    *handle = nullptr;
    if (DriverGate::Blocked())
        return NVSDK_NGX_Result_FAIL_OutOfDate;
    ID3D12Device* device = nullptr;
    if (FAILED(commands->GetDevice(IID_PPV_ARGS(&device))) || !device)
        return NVSDK_NGX_Result_Fail;
    if (DriverRefused(device))
    {
        device->Release();
        return NVSDK_NGX_Result_FAIL_OutOfDate;
    }
    auto runtime = CompatibilityRuntime::TryOpen(device);
    device->Release();
    if (!runtime)
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    const auto result = runtime->Create(commands, params, handle);
    {
        std::lock_guard lock(mutex);
        RetainLocked(runtime);
    }
    LOG_INFO("DLSS-NR (game): direct CreateFeature result=0x{:08X}", (unsigned int) result);
    if (result != NVSDK_NGX_Result_Success || !*handle)
        return result == NVSDK_NGX_Result_Success ? NVSDK_NGX_Result_Fail : result;
    auto entry = std::make_shared<Entry>();
    entry->runtime = std::move(runtime);
    Register(*handle, std::move(entry), params);
    return result;
}

bool Owns(const NVSDK_NGX_Handle* handle) { return handle && Find(handle) != nullptr; }
bool Active() { return liveCount.load(std::memory_order_acquire) != 0; }

NVSDK_NGX_Result Evaluate(ID3D12GraphicsCommandList* commands, const NVSDK_NGX_Handle* handle,
                          NVSDK_NGX_Parameter* params, PFN_NVSDK_NGX_ProgressCallback callback)
{
    const auto entry = Find(handle);
    if (!entry)
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;
    std::lock_guard lock(entry->calls);
    if (entry->released)
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;
    return entry->runtime    ? entry->runtime->Evaluate(commands, handle, params, callback)
           : entry->evaluate ? entry->evaluate(commands, handle, params, callback)
                             : NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

NVSDK_NGX_Result Release(NVSDK_NGX_Handle* handle)
{
    const auto entry = Find(handle);
    if (!entry)
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;
    std::lock_guard calls(entry->calls);
    if (entry->released)
        return NVSDK_NGX_Result_FAIL_FeatureNotFound;
    const auto result = entry->runtime   ? entry->runtime->Release(handle)
                        : entry->release ? entry->release(handle)
                                         : NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    // A failed release is still live. Keep the provider, mutual exclusion and retry route intact.
    if (result == NVSDK_NGX_Result_Success)
    {
        entry->released = true;
        std::lock_guard lock(mutex);
        if (const auto it = live.find(handle); it != live.end() && it->second == entry)
            live.erase(it);
        liveCount.store(live.size(), std::memory_order_release);
    }
    return result;
}

void Preload(ID3D12Device* device)
{
    if (!device || DriverGate::Blocked() || DriverRefused(device))
        return;
    // Retaining a preloaded module prevents a different candidate from opening. Preserve create-time fallback
    // when multiple DLLs are configured: only real model creation can establish which candidate works.
    const auto candidates = CompatibilityRuntime::CandidatePaths();
    if (candidates.size() != 1)
    {
        LOG_INFO("DLSS-NR: skipping optional preload for {} runtime candidates; preserving create-time selection",
                 candidates.size());
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    auto runtime = CompatibilityRuntime::TryOpen(candidates.front(), device);
    if (!runtime)
        return;
    LOG_INFO("DLSS-NR: Preload NR loaded the runtime in {} ms",
             std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    std::lock_guard lock(mutex);
    RetainLocked(runtime);
}

void ObserveDriverRequirements(IDXGIAdapter* adapter, unsigned int result, unsigned int supportBits, bool onWine)
{
    if (onWine || !adapter || !DriverLacksNr(result, supportBits))
        return;
    DXGI_ADAPTER_DESC desc {};
    if (FAILED(adapter->GetDesc(&desc)))
        return; // Never turn a refusal with unknown identity into a process-wide or primary-GPU block.
    std::lock_guard lock(mutex);
    refusedAdapters.insert(AdapterKey(desc.AdapterLuid));
}

void OnSessionShutdown()
{
    std::lock_guard lock(mutex);
    refusedAdapters.clear();
}

bool Shutdown()
{
    std::vector<const NVSDK_NGX_Handle*> features;
    {
        std::lock_guard lock(mutex);
        for (const auto& [handle, entry] : live)
            features.push_back(handle);
    }
    bool success = true;
    for (auto handle : features)
        if (Release(const_cast<NVSDK_NGX_Handle*>(handle)) != NVSDK_NGX_Result_Success)
            success = false;
    decltype(retained) runtimes;
    {
        std::lock_guard lock(mutex);
        if (!success || !live.empty())
            return false;
        runtimes.swap(retained);
    }
    // Provider shutdown/unload occurs outside the registry lock.
    return true;
}
} // namespace DlssNr::GameNr
