#include "pch.h"
#include <dlssnr/DlssNr_OwnNr.h>
#include "DlssNr_StreamlinePicture.h"
#include "DlssNrFeature_Dx12.h"
#include <Config.h>
#include <State.h>
#include <Util.h>
#include <cstring>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <detours/detours.h>

namespace DlssNr::StreamlinePicture
{
namespace
{
using Present = HRESULT (*)(IDXGISwapChain*, UINT, UINT, bool&);
using Present1 = HRESULT (*)(IDXGISwapChain*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*, bool&);
using CreateHwnd = HRESULT (*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                               const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**, bool&);
using Create = HRESULT (*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, bool&);

using Queue = Microsoft::WRL::ComPtr<ID3D12CommandQueue>;
Queue DirectQueue(IUnknown* device)
{
    Queue queue;
    if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&queue))))
        return {};
    ID3D12CommandQueue* real = nullptr;
    if (Util::CheckForRealObject(__FUNCTION__, queue.Get(), (IUnknown**) &real))
        queue = real;
    if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return {};
    return queue;
}

bool ApplicationWindowActive(HWND window)
{
    if (!window || !IsWindow(window) || IsIconic(window))
        return false;
    const auto foreground = GetForegroundWindow();
    if (!foreground)
        return false; // Windows can report no foreground window during deactivation.
    const auto applicationRoot = GetAncestor(window, GA_ROOTOWNER);
    return applicationRoot && GetAncestor(foreground, GA_ROOTOWNER) == applicationRoot;
}

// A declined before-hook cannot see the later DXGI result. This context is
// consumed ONLY by an actual successful creation's returned-chain constructor,
// never by Present or a HWND/device-only guess. Downstream failure can retain
// one queue reference on this thread until the next create or thread exit.
struct DeclinedCreation
{
    Queue queue;
    HWND window = nullptr;
};
thread_local DeclinedCreation declinedCreation;
thread_local unsigned providerCreationDepth = 0;
struct ProviderCreationScope
{
    ProviderCreationScope() { ++providerCreationDepth; }
    ~ProviderCreationScope() { --providerCreationDepth; }
};

void RememberDeclinedCreation(bool outermost, HRESULT result, bool handled, IUnknown* device, HWND window)
{
    if (!outermost)
        return;
    declinedCreation = {};
    if (SUCCEEDED(result) && !handled && window)
        declinedCreation = { DirectQueue(device), window };
}

void RegisterQueue(HRESULT result, bool handled, IUnknown* device, IDXGISwapChain* swapchain)
{
    if (State::Instance().isShuttingDown || providerCreationDepth)
        return;
    // Keep the application's render queue, not DLSSG's asynchronous presentation queue.
    if (FAILED(result) || !handled || !device || !swapchain)
        return;
    if (auto queue = DirectQueue(device))
    {
        if (SUCCEEDED(swapchain->SetPrivateDataInterface(renderQueueKey, queue.Get())))
            LOG_INFO("DLSS-NR: Streamline finished-picture handoff registered on the game render queue");
    }
}

// The game's and OptiScaler's plugins can coexist. Never call one runtime's hooks on the other's buffers.
template <PictureRuntime Runtime> struct Hooks
{
    static constexpr bool Local = Runtime == PictureRuntime::Local;
    inline static Present originalPresent = nullptr;
    inline static Present1 originalPresent1 = nullptr;
    inline static CreateHwnd originalCreateHwnd = nullptr;
    inline static Create originalCreate = nullptr;
    inline static GetIndex getIndex = nullptr;
    inline static GetBuffer getBuffer = nullptr;
    inline static GetFunction boundFunction = nullptr;
    inline static std::mutex bindingMutex;
    inline static std::atomic_uint reportedGaps = 0;

    static void Report(unsigned flag, const char* reason)
    {
        if (!(reportedGaps.fetch_or(flag, std::memory_order_relaxed) & flag))
            LOG_INFO("DLSS-NR finished handoff: {} (runtime {})", reason, static_cast<unsigned>(Runtime));
    }

    static void Apply(IDXGISwapChain* swapchain, UINT flags, bool skip)
    {
        if (State::Instance().isShuttingDown)
            return;
        const auto& cfg = *Config::Instance();
        if (skip || (flags & DXGI_PRESENT_TEST) || !DlssNr::OwnNrEnabled() ||
            !cfg.DlssNrFinishedPicture.value_or_default())
            return;
        // An internal/unregistered chain must not invalidate the active application's history.
        // Query DXGI before taking any NR owner locks or calling the provider's image accessors.
        auto queue = RenderQueue(swapchain);
        if (!queue)
            return;
        HWND window = nullptr;
        Microsoft::WRL::ComPtr<IDXGISwapChain1> hwndChain;
        if (FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&hwndChain))) || FAILED(hwndChain->GetHwnd(&window)))
        {
            DXGI_SWAP_CHAIN_DESC desc {};
            if (SUCCEEDED(swapchain->GetDesc(&desc)))
                window = desc.OutputWindow;
        }
        if (!ApplicationWindowActive(window))
        {
            PauseStreamlinePicture(swapchain);
            return; // Forward Present unchanged; this is not a provider/GPU access-lease guarantee.
        }
        auto picture = Read(swapchain, getIndex, getBuffer);
        if (!picture)
        {
            Report(1, "native provider did not accept this app picture; output not applied");
            return;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> imageDevice, queueDevice;
        if (FAILED(picture->GetDevice(IID_PPV_ARGS(&imageDevice))) ||
            FAILED(queue->GetDevice(IID_PPV_ARGS(&queueDevice))) || imageDevice != queueDevice)
        {
            Report(4, "app picture and render queue have different devices; output not applied");
            return;
        }
        // Focus can change during image acquisition. Recheck before NR recording
        // changes resource/model state; never abandon a partially recorded edit.
        // This snapshot does not revoke or guarantee safety of already queued work.
        if (!ApplicationWindowActive(window))
        {
            PauseStreamlinePicture(swapchain);
            return;
        }
        Report(8, "verified app picture reached; finished composition requested before provider Present");
        ApplyToStreamlinePicture(swapchain, picture.Get(), queue.Get());
    }

    static HRESULT BeforePresent(IDXGISwapChain* swapchain, UINT interval, UINT flags, bool& skip)
    {
        Apply(swapchain, flags, skip);
        return originalPresent(swapchain, interval, flags, skip);
    }
    static HRESULT BeforePresent1(IDXGISwapChain* swapchain, UINT interval, UINT flags,
                                  const DXGI_PRESENT_PARAMETERS* parameters, bool& skip)
    {
        Apply(swapchain, flags, skip);
        return originalPresent1(swapchain, interval, flags, parameters, skip);
    }
    static HRESULT CreateForHwnd(IDXGIFactory2* factory, IUnknown* device, HWND window,
                                 const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
                                 IDXGIOutput* output, IDXGISwapChain1** swapchain, bool& skip)
    {
        const bool outermost = !providerCreationDepth;
        if (outermost)
            declinedCreation = {};
        HRESULT result;
        {
            ProviderCreationScope scope;
            result = originalCreateHwnd(factory, device, window, desc, fullscreen, output, swapchain, skip);
        }
        if constexpr (!Local)
            RememberDeclinedCreation(outermost, result, skip, device, window);
        if (SUCCEEDED(result) && skip && swapchain)
            RegisterQueue(result, skip, device, *swapchain);
        if (FAILED(result))
            Report(128, "provider rejected HWND creation; declined context not retained");
        else
            Report(16, skip ? "provider handled HWND creation"
                            : "provider declined HWND creation; awaiting actual DXGI result");
        return result;
    }
    static HRESULT CreateSwapChain(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                   IDXGISwapChain** swapchain, bool& skip)
    {
        const bool outermost = !providerCreationDepth;
        if (outermost)
            declinedCreation = {};
        HRESULT result;
        {
            ProviderCreationScope scope;
            result = originalCreate(factory, device, desc, swapchain, skip);
        }
        if constexpr (!Local)
            RememberDeclinedCreation(outermost, result, skip, device, desc ? desc->OutputWindow : nullptr);
        if (SUCCEEDED(result) && skip && swapchain)
            RegisterQueue(result, skip, device, *swapchain);
        Report(32, "native legacy creation callback reached");
        return result;
    }

    static void* Wrap(const char* name, GetFunction getFunction)
    {
        if (!name || !getFunction)
            return nullptr;
        const bool present = std::strcmp(name, "slHookPresent") == 0;
        const bool present1 = std::strcmp(name, "slHookPresent1") == 0;
        const bool createHwnd = std::strcmp(name, "slHookCreateSwapChainForHwnd") == 0;
        const bool create = std::strcmp(name, "slHookCreateSwapChain") == 0;
        if (!present && !present1 && !createHwnd && !create)
            return nullptr;
        {
            std::lock_guard lock(bindingMutex);
            if (boundFunction && boundFunction != getFunction)
                return nullptr;
            // The binding and its original callbacks are immutable. Reuse a published callback
            // without querying provider code again (including during recursive export lookup).
            if (present && originalPresent)
                return reinterpret_cast<void*>(&BeforePresent);
            if (present1 && originalPresent1)
                return reinterpret_cast<void*>(&BeforePresent1);
            if (createHwnd && originalCreateHwnd)
                return reinterpret_cast<void*>(&CreateForHwnd);
            if (create && originalCreate)
                return reinterpret_cast<void*>(&CreateSwapChain);
        }
        // Export getters are provider callbacks; they may load modules or reenter observation.
        auto* function = getFunction(name);
        const auto index = reinterpret_cast<GetIndex>(getFunction("slHookGetCurrentBackBufferIndex"));
        const auto buffer = reinterpret_cast<GetBuffer>(getFunction("slHookGetBuffer"));
        if (!function || !index || !buffer || !getFunction("slHookPresent") || !getFunction("slHookPresent1"))
        {
            Report(64, "native picture callback/accessor unavailable; callback not wrapped");
            return nullptr;
        }
        bool newBinding = false;
        void* wrapped = nullptr;
        {
            std::lock_guard lock(bindingMutex);
            if (boundFunction && boundFunction != getFunction)
                return nullptr; // Another runtime won while the callbacks were resolved.
            if (!boundFunction)
            {
                getIndex = index;
                getBuffer = buffer;
                boundFunction = getFunction;
            }
            newBinding = (present && !originalPresent) || (present1 && !originalPresent1) ||
                         (createHwnd && !originalCreateHwnd) || (create && !originalCreate);
            if (present)
            {
                if (!originalPresent)
                    originalPresent = reinterpret_cast<Present>(function);
                wrapped = reinterpret_cast<void*>(&BeforePresent);
            }
            else if (present1)
            {
                if (!originalPresent1)
                    originalPresent1 = reinterpret_cast<Present1>(function);
                wrapped = reinterpret_cast<void*>(&BeforePresent1);
            }
            else if (createHwnd)
            {
                if (!originalCreateHwnd)
                    originalCreateHwnd = reinterpret_cast<CreateHwnd>(function);
                wrapped = reinterpret_cast<void*>(&CreateForHwnd);
            }
            else
            {
                if (!originalCreate)
                    originalCreate = reinterpret_cast<Create>(function);
                wrapped = reinterpret_cast<void*>(&CreateSwapChain);
            }
        }
        if (newBinding)
            LOG_INFO("DLSS-NR: Streamline picture callback wrapped: {} (runtime {})", name,
                     static_cast<unsigned>(Runtime));
        return wrapped;
    }
};

std::mutex nativeExportMutex;
template <PictureRuntime Runtime> struct NativeExport
{
    inline static HMODULE module = nullptr;
    inline static GetFunction entry = nullptr;
    inline static GetFunction original = nullptr;
    inline static std::atomic_bool reportedQuery = false;
    inline static bool reportedOccupied = false;

    static void* Get(const char* name)
    {
        GetFunction function;
        {
            std::lock_guard lock(nativeExportMutex);
            function = original;
        }
        if (!function)
            return nullptr;
        if (!reportedQuery.exchange(true, std::memory_order_relaxed))
            LOG_INFO("DLSS-NR: native plugin getter entered (runtime {}, first query {})",
                     static_cast<unsigned>(Runtime), name ? name : "<null>");
        if (auto* hook = Hooks<Runtime>::Wrap(name, function))
            return hook;
        return function(name); // Options, capabilities and every non-picture export stay with this DLL.
    }

    static bool Bind(HMODULE candidate, GetFunction function, const std::wstring& path)
    {
        // Module retention/release may acquire the Windows loader lock. Keep both outside this leaf mutex.
        HMODULE owner = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(function), &owner))
            return false;
        if (owner != candidate)
        {
            FreeLibrary(owner);
            return false;
        }
        bool bound = false, installed = false, reportOccupied = false;
        LONG result = NO_ERROR;
        {
            std::lock_guard lock(nativeExportMutex);
            if (module)
            {
                bound = module == candidate && entry == function;
                reportOccupied = module != candidate && !reportedOccupied;
                reportedOccupied |= reportOccupied;
            }
            else if (function != NativeExport<PictureRuntime::NativeRoot>::entry &&
                     function != NativeExport<PictureRuntime::NativeOta>::entry)
            {
                original = function;
                result = DetourTransactionBegin();
                if (result == NO_ERROR)
                {
                    result = DetourUpdateThread(GetCurrentThread());
                    if (result == NO_ERROR)
                        result = DetourAttach(reinterpret_cast<PVOID*>(&original), reinterpret_cast<PVOID>(&Get));
                    if (result == NO_ERROR)
                        result = DetourTransactionCommit();
                    else
                        DetourTransactionAbort();
                }
                else if (result != ERROR_INVALID_OPERATION)
                {
                    // Linked Detours4.0.1 owns a failed Begin after its trampoline-protection step.
                    // ERROR_INVALID_OPERATION instead belongs to an enclosing/other transaction: leave it alone.
                    DetourTransactionAbort();
                }
                if (result == NO_ERROR)
                {
                    // Process lifetime: never detach/reuse this slot beneath cached callbacks.
                    module = owner;
                    entry = function;
                    bound = installed = true;
                }
                else
                    original = nullptr;
            }
        }
        if (!installed)
            FreeLibrary(owner);
        if (reportOccupied)
            LOG_WARN("DLSS-NR: additional native plugin copy not wrapped (runtime {}, path {})",
                     static_cast<unsigned>(Runtime), std::filesystem::path(path).string());
        if (result != NO_ERROR)
            LOG_ERROR("DLSS-NR: native picture export attach failed (runtime {}, error {})",
                      static_cast<unsigned>(Runtime), result);
        if (installed)
            LOG_INFO("DLSS-NR: native picture export bound (runtime {}, module {:X}, path {})",
                     static_cast<unsigned>(Runtime), reinterpret_cast<uintptr_t>(owner),
                     std::filesystem::path(path).string());
        return bound;
    }
};
} // namespace

bool HookNativeExport(HMODULE module, GetFunction function)
{
    if (!module || !function || State::Instance().isShuttingDown)
        return false;
    wchar_t modulePath[MAX_PATH] {};
    const auto length = GetModuleFileNameW(module, modulePath, MAX_PATH);
    if (!length || length >= MAX_PATH)
        return false;
    auto path = std::filesystem::path(modulePath).lexically_normal().wstring();
    std::transform(path.begin(), path.end(), path.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    std::replace(path.begin(), path.end(), L'/', L'\\');
    if (std::filesystem::path(path).filename() == L"sl.dlss_g.dll")
        return NativeExport<PictureRuntime::NativeRoot>::Bind(module, function, path);
    if (path.find(L"\\versions\\") != std::wstring::npos && path.find(L"\\sl_dlss_g_") != std::wstring::npos)
        return NativeExport<PictureRuntime::NativeOta>::Bind(module, function, path);
    return false;
}

bool IsNativeExportHooked(HMODULE module)
{
    if (!module)
        return false;
    std::lock_guard lock(nativeExportMutex);
    return module == NativeExport<PictureRuntime::NativeRoot>::module ||
           module == NativeExport<PictureRuntime::NativeOta>::module;
}

void RegisterCreatedQueue(IDXGISwapChain* swapchain, IUnknown* device, HWND window)
{
    if (State::Instance().isShuttingDown || !State::Instance().externalFrameGeneration || providerCreationDepth ||
        !swapchain || !window || declinedCreation.window != window || !declinedCreation.queue)
        return;
    const auto queue = DirectQueue(device);
    if (!queue || queue != declinedCreation.queue)
        return;
    // The chain is the exact successful creation result on this queue. Consume
    // first so re-entrant COM calls cannot bind the same context to another chain.
    declinedCreation = {};
    RegisterQueue(S_OK, true, queue.Get(), swapchain);
}

void* Wrap(const char* name, GetFunction getFunction, PictureRuntime runtime)
{
    switch (runtime)
    {
    case PictureRuntime::NativeRoot:
        return Hooks<PictureRuntime::NativeRoot>::Wrap(name, getFunction);
    case PictureRuntime::NativeOta:
        return Hooks<PictureRuntime::NativeOta>::Wrap(name, getFunction);
    case PictureRuntime::Local:
        if (!State::Instance().gameQuirks[GameQuirk::Kcd2NrBeforeFg] ||
            State::Instance().activeFgNvngx != FGNvngxReplacement::None)
            return nullptr;
        return Hooks<PictureRuntime::Local>::Wrap(name, getFunction);
    }
    return nullptr;
}
} // namespace DlssNr::StreamlinePicture
