#include "pch.h"
#include <hooks/FgGpuTimeSource.h>
#include "wrapped_swapchain.h"
#include <dlssnr/DlssNr.h>
#include <dlssnr/DlssNr_StreamlinePicture.h>
#include <hooks/DxgiSwapchainSizing.h>

#include <Util.h>
#include <Config.h>

#include <nvapi/fakenvapi.h>
#include <hooks/Reflex_Hooks.h>
#include <hooks/D3D12_Hooks.h>
#include <framegen/smoothmotion/NVSmooth30Loader.h>

#include <menu/menu_overlay_dx.h>

#include <misc/FrameLimit.h>
#include <misc/FrameLimitPolicy.h>

#include <d3d11.h>
#include <d3d12.h>
#include <misc/IdentifyGpu.h>
#include <hooks/Xell_Hooks.h>

#include <magic_enum.hpp>

#ifdef LOW_LATENCY_INPUTS
#include <low_latency/input/input_antilag2.h>
#endif

#ifdef DXGI_DEBUG_ENABLED
#include <magic_enum.hpp>
#include <dxgidebug.h>

#pragma comment(lib, "dxguid.lib")

#ifdef ENABLE_DEBUG_LAYER_DX12
#include <d3d12sdklayers.h>
#endif
#endif

#pragma intrinsic(_ReturnAddress)

// Used RenderDoc's wrapped object as referance
// https://github.com/baldurk/renderdoc/blob/v1.x/renderdoc/driver/dxgi/dxgi_wrapped.cpp

static int scCount = 0;
static UINT64 _frameCounter = 0;
static double _lastFrameTime = 0;
static bool _dx11Device = false;
static bool _dx12Device = false;
static std::mutex presentDeviceMutex;
struct PresentQueuePublication
{
    const WrappedIDXGISwapChain4* owner = nullptr;
    ID3D12CommandQueue* queue = nullptr;
};
static PresentQueuePublication publishedPresentQueue;

const GUID IID_IUnwrappedDXGISwapChain = {
    0xe8a33b4a, 0x1405, 0x424c, { 0xae, 0x88, 0xd, 0x3e, 0x9d, 0x46, 0xc9, 0x14 }
};

static ID3D12Fence* resizeFence = nullptr;
static UINT64 resizeFenceValue = 0;
static HANDLE resizeFenceEvent = nullptr;

static void UpdateOutputColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace)
{
    auto& state = State::Instance();

    OutputColorSpace info {};
    info.dxgiColorSpace = colorSpace;

    switch (colorSpace)
    {
        // ------------------------------------------------------------
        // SDR / Rec.709
        // ------------------------------------------------------------

    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
        info.transfer = ColorTransfer::SRGB;
        info.primaries = ColorPrimaries::Rec709;
        info.range = ColorRange::Full;
        info.model = ColorModel::RGB;
        info.valid = true;

        break;

    case DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709:
        info.transfer = ColorTransfer::SRGB;
        info.primaries = ColorPrimaries::Rec709;
        info.range = ColorRange::Studio;
        info.model = ColorModel::RGB;
        info.valid = true;

        break;

        // ------------------------------------------------------------
        // scRGB / linear Rec.709
        // ------------------------------------------------------------

    case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
        info.transfer = ColorTransfer::Linear;
        info.primaries = ColorPrimaries::Rec709;
        info.range = ColorRange::Full;
        info.model = ColorModel::RGB;
        info.valid = true;

        break;

        // ------------------------------------------------------------
        // HDR10 / PQ / Rec.2020
        // ------------------------------------------------------------

    case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
        info.transfer = ColorTransfer::PQ;
        info.primaries = ColorPrimaries::Rec2020;
        info.range = ColorRange::Full;
        info.model = ColorModel::RGB;
        info.valid = true;

        break;

    case DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020:
        info.transfer = ColorTransfer::PQ;
        info.primaries = ColorPrimaries::Rec2020;
        info.range = ColorRange::Studio;
        info.model = ColorModel::RGB;
        info.valid = true;

        break;

    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020:
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020:
        info.transfer = ColorTransfer::PQ;
        info.primaries = ColorPrimaries::Rec2020;
        info.range = ColorRange::Studio;
        info.model = ColorModel::YCbCr;
        info.valid = true;

        break;

        // ------------------------------------------------------------
        // HLG / Rec.2020
        // ------------------------------------------------------------

    case DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020:
        info.transfer = ColorTransfer::HLG;
        info.primaries = ColorPrimaries::Rec2020;
        info.range = ColorRange::Full;
        info.model = ColorModel::YCbCr;
        info.valid = true;

        break;

    case DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020:
        info.transfer = ColorTransfer::HLG;
        info.primaries = ColorPrimaries::Rec2020;
        info.range = ColorRange::Studio;
        info.model = ColorModel::YCbCr;
        info.valid = true;

        break;

        // ------------------------------------------------------------
        // Unknown / unsupported
        // ------------------------------------------------------------

    default:
        info.transfer = ColorTransfer::Unknown;
        info.primaries = ColorPrimaries::Unknown;
        info.range = ColorRange::Unknown;
        info.model = ColorModel::Unknown;
        info.valid = false;

        break;
    }

    state.outputColorSpace = info;

    LOG_INFO("Output color space updated: DXGI: {}, Transfer: {}, Primaries: {}, Range: {}, Model: {}, Valid: {}",
             magic_enum::enum_name(info.dxgiColorSpace), magic_enum::enum_name(info.transfer),
             magic_enum::enum_name(info.primaries), magic_enum::enum_name(info.range),
             magic_enum::enum_name(info.model), info.valid);
}

static void WaitForGPUIdle(IUnknown* object)
{
    if (State::Instance().currentD3D12Device == nullptr || object == nullptr)
        return;

    ID3D12CommandQueue* queue = nullptr;

    if (object->QueryInterface(IID_PPV_ARGS(&queue)) == S_OK)
    {
        LOG_DEBUG("Command queue obtained for GPU idle wait");
        queue->Release();
    }

    if (queue != nullptr && resizeFence != nullptr && resizeFenceEvent != nullptr)
    {
        if (State::Instance().currentD3D12Device != nullptr)
        {
            if (resizeFence != nullptr)
            {
                resizeFence->Release();
                resizeFence = nullptr;
            }

            if (resizeFenceEvent != nullptr)
            {
                CloseHandle(resizeFenceEvent);
                resizeFenceEvent = nullptr;
            }

            State::Instance().currentD3D12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&resizeFence));
            resizeFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        }

        LOG_DEBUG("Waiting for GPU to finish before resizing buffers");

        resizeFenceValue++;
        queue->Signal(resizeFence, resizeFenceValue);

        if (resizeFence->GetCompletedValue() < resizeFenceValue)
        {
            resizeFence->SetEventOnCompletion(resizeFenceValue, resizeFenceEvent);
            // Max 5 sec
            auto waitResult = WaitForSingleObject(resizeFenceEvent, 5000);
            LOG_DEBUG("WaitForSingleObject result: {:X}", waitResult);
        }
    }
}

#ifdef DXGI_DEBUG_ENABLED
void ReportDXGILiveObjects()
{
    IDXGIDebug1* dxgiDebug = nullptr;

    if (SUCCEEDED(DXGIGetDebugInterface1(0, IID_PPV_ARGS(&dxgiDebug))))
    {
        dxgiDebug->ReportLiveObjects(DXGI_DEBUG_ALL, DXGI_DEBUG_RLO_ALL);
        dxgiDebug->Release();
    }
}

void ReadDxgiInfoQueue()
{
    IDXGIInfoQueue* dxgiInfoQueue = nullptr;
    if (DXGIGetDebugInterface1(0, IID_PPV_ARGS(&dxgiInfoQueue)) == S_OK)
    {
        UINT64 msgCount = dxgiInfoQueue->GetNumStoredMessages(DXGI_DEBUG_ALL);
        for (UINT64 i = 0; i < msgCount; ++i)
        {
            SIZE_T msgLen = 0;
            dxgiInfoQueue->GetMessage(DXGI_DEBUG_ALL, i, nullptr, &msgLen);
            std::vector<char> buf(msgLen);
            auto* msg = reinterpret_cast<DXGI_INFO_QUEUE_MESSAGE*>(buf.data());
            dxgiInfoQueue->GetMessage(DXGI_DEBUG_ALL, i, msg, &msgLen);

            auto description = std::string(msg->pDescription, msg->DescriptionByteLength);
            LOG_DEBUG("DXGI Debug Message: Category: {}, Severity: {}, ID: {}, Description: {}",
                      magic_enum::enum_name(msg->Category), magic_enum::enum_name(msg->Severity), msg->ID, description);
        }
    }
}

#ifdef ENABLE_DEBUG_LAYER_DX12
void ReportD3D12LiveObjects(ID3D12Device* device)
{
    ID3D12DebugDevice* debugDevice = nullptr;

    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&debugDevice))))
    {
        debugDevice->ReportLiveDeviceObjects(D3D12_RLDO_DETAIL | D3D12_RLDO_IGNORE_INTERNAL);
        debugDevice->Release();
    }
}
#endif
#endif

HRESULT WrappedIDXGISwapChain4::LocalPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                                             const DXGI_PRESENT_PARAMETERS* pPresentParameters, IUnknown* pDevice,
                                             HWND hWnd, bool isUWP, uint64_t dx11Frame)
{
    if (State::Instance().isShuttingDown)
    {
        if (pPresentParameters == nullptr)
            return pSwapChain->Present(SyncInterval, Flags);
        else
            return ((IDXGISwapChain1*) pSwapChain)->Present1(SyncInterval, Flags, pPresentParameters);
    }

    LOG_DEBUG("{}", _frameCounter);

    HRESULT presentResult;

    auto willPresent = (Flags & DXGI_PRESENT_TEST) == 0;

    if (willPresent)
    {
        double ftDelta = 0.0;

        auto now = Util::MillisecondsNow();

        if (_lastFrameTime != 0)
            ftDelta = now - _lastFrameTime;

        _lastFrameTime = now;
        State::Instance().presentFrameTime = ftDelta;

        if (State::Instance().currentFG == nullptr)
            State::Instance().lastFGFrameTime = ftDelta;

        LOG_DEBUG("SyncInterval: {}, Flags: {:X}, Frametime: {:0.3f} ms", SyncInterval, Flags, ftDelta);

        // Update swapchain info evey frame
        if (pSwapChain->GetDesc(&State::Instance().currentSwapchainDesc) != S_OK)
            LOG_WARN("Can't get swapchain desc!");
    }

    ID3D11Device* device = nullptr;
    ID3D12Device* device12 = nullptr;
    ID3D12CommandQueue* cq = nullptr;

    bool isD3D11 = false;

    // try to obtain directx objects and find the path
    if (pDevice->QueryInterface(IID_PPV_ARGS(&device)) == S_OK)
    {
        isD3D11 = true;
        device->Release();

        if (!_dx11Device)
            LOG_DEBUG("D3D11Device captured");

        _dx11Device = true;
        State::Instance().swapchainApi = DX11;
        State::Instance().currentD3D11Device = device;
    }
    else if (pDevice->QueryInterface(IID_PPV_ARGS(&cq)) == S_OK)
    {
        cq->Release();

        if (!_dx12Device)
            LOG_DEBUG("D3D12CommandQueue captured");

        ID3D12CommandQueue* realQueue = nullptr;
        if (Util::CheckForRealObject(__FUNCTION__, cq, (IUnknown**) &realQueue))
            cq = realQueue;

        State::Instance().swapchainApi = DX12;

        TryPublishPresentQueue(pDevice, cq);

        if (cq->GetDevice(IID_PPV_ARGS(&device12)) == S_OK)
        {
            device12->Release();

            if (!_dx12Device)
                LOG_DEBUG("D3D12Device captured");

            _dx12Device = true;

            State::Instance().currentD3D12Device = device12;
            D3D12Hooks::HookDevice(device12);
        }
    }

    auto fg = State::Instance().currentFG;
    // Cap ownership follows the FG session, not this present's generated/base classification.
    ReflexHooks::update(fg != nullptr && fg->IsGenerating() && !fg->IsPassthrough(), false);

    XellHooks::update();

    // Upscaler GPU time computation
    if (willPresent && (fg == nullptr || !fg->IsActive() || fg->IsPaused()))
    {
        std::optional<double> upscalerTimeOpt {};
        State::Instance().WithCurrentFeature([&](IFeature* currentFeature)
        {
            if (!currentFeature)
                return;

            // One read, with the object the feature expects: a native D3D12 feature on a Dx11wDx12 swapchain
            // (Metro Redux) must never get the D3D11 context.
            namespace gts = FgGpuTimeSource;
            ID3D11Device* d3d11Device = device;
            if (d3d11Device == nullptr && State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12)
                d3d11Device = State::Instance().currentD3D11Device;

            const auto kind = gts::Classify(currentFeature->Api() == API::DX11, currentFeature->Api() == API::DX12,
                                            currentFeature->IsWithDx12());
            const auto source = gts::Resolve(kind, d3d11Device != nullptr, cq != nullptr);

            if (source == gts::Source::D3D12Queue)
            {
                if (upscalerTimeOpt = currentFeature->ReadUpscalerTime(cq); upscalerTimeOpt.has_value())
                    currentFeature->ReadDetailedGpuTimes(cq, State::Instance().detailedGpuTimes);
            }
            else if (source == gts::Source::D3D11Context)
            {
                ID3D11DeviceContext* context = nullptr;
                d3d11Device->GetImmediateContext(&context);

                if (context && (upscalerTimeOpt = currentFeature->ReadUpscalerTime(context)))
                    currentFeature->ReadDetailedGpuTimes(context, State::Instance().detailedGpuTimes);

                if (context)
                    context->Release();
            }
        });

        if (upscalerTimeOpt.has_value())
        {
            auto upscalerTime = upscalerTimeOpt.value();
            // filter out possibly wrong measured high values
            if (upscalerTime < 100.0)
            {
                State::Instance().frameTimeMutex.lock();
                State::Instance().upscaleTimes.push_back(upscalerTime);
                State::Instance().upscaleTimes.pop_front();
                State::Instance().frameTimeMutex.unlock();
            }
        }
    }

    // Fallback when FGPresent is not hooked for V-sync
    if (willPresent && Config::Instance()->ForceVsync.has_value() && !State::Instance().externalFrameGeneration)
    {
        LOG_DEBUG("ForceVsync: {}, VsyncInterval: {}, SCAllowTearing: {}, realExclusiveFullscreen: {}",
                  Config::Instance()->ForceVsync.value(), Config::Instance()->VsyncInterval.value_or_default(),
                  State::Instance().SCAllowTearing, State::Instance().realExclusiveFullscreen);

        if (!Config::Instance()->ForceVsync.value())
        {
            SyncInterval = 0;

            if (State::Instance().SCAllowTearing && !State::Instance().realExclusiveFullscreen)
            {
                LOG_DEBUG("Adding DXGI_PRESENT_ALLOW_TEARING");
                Flags |= DXGI_PRESENT_ALLOW_TEARING;
            }
        }
        else
        {
            // Remove allow tearing
            SyncInterval = Config::Instance()->VsyncInterval.value_or_default();

            if (SyncInterval < 1)
                SyncInterval = 1;

            LOG_DEBUG("Removing DXGI_PRESENT_ALLOW_TEARING");
            Flags &= ~DXGI_PRESENT_ALLOW_TEARING;
        }
        LOG_DEBUG("Final SyncInterval: {}", SyncInterval);
    }

    // DXVK check, it's here because of upscaler time calculations
    if (IdentifyGpu::getPrimaryGpu().usesDxvk)
    {
        if (pPresentParameters == nullptr)
            presentResult = pSwapChain->Present(SyncInterval, Flags);
        else
            presentResult = ((IDXGISwapChain1*) pSwapChain)->Present1(SyncInterval, Flags, pPresentParameters);

        if (presentResult == S_OK)
        {
            // DXVK returns below before the native path advances the NR epoch.
            // Count a completed Present; retain the deferred NR evaluation guard.
            if (willPresent)
            {
                _frameCounter++;
                State::Instance().swapchainFrameCount = _frameCounter;
                State::Instance().frameCount = _frameCounter;
            }

            LOG_TRACE("3 {}", (UINT) presentResult);
        }
        else if (presentResult == DXGI_ERROR_DEVICE_REMOVED)
        {
            if (isD3D11)
            {
                if (State::Instance().currentD3D11Device != nullptr)
                    Util::GetDeviceRemovedReason(State::Instance().currentD3D11Device);
            }
            else
            {
                if (State::Instance().currentD3D12Device != nullptr)
                    Util::GetDeviceRemovedReason(State::Instance().currentD3D12Device);
            }
        }
        else
        {
            LOG_ERROR("3 {:X}", (UINT) presentResult);
        }

        return presentResult;
    }

    if (willPresent)
    {
        // Tick feature to let it know if it's frozen
        State::Instance().TickCurrentFeatureMenu();

        const bool externalFgActive =
            State::Instance().externalFrameGeneration || State::Instance().activeFgNvngx != FGNvngxReplacement::None ||
            State::Instance().activeFgOutput == FGOutput::DLSSG || State::Instance().activeFgInput == FGInput::DLSSG ||
            State::Instance().dlssgDetectedInterpolationCount > 1;
        if (!externalFgActive)
        {
            if (cq && (fg == nullptr || !fg->IsActive() || fg->IsPaused()))
                DlssNr::ApplyToFinishedPicture(pSwapChain, cq);
            else if (isD3D11 && dx11Frame)
                DlssNr::ApplyToFinishedPictureDx11(pSwapChain, dx11Frame, hWnd);
        }

        // Draw overlay
        MenuOverlayDx::Present(pSwapChain, SyncInterval, Flags, pPresentParameters, pDevice, hWnd, isUWP);

#ifdef LOW_LATENCY_INPUTS
        if (State::Instance().activeFgOutput == FGOutput::FSRFG)
        {
            auto fgIsActive = fg != nullptr && fg->IsGenerating() && !fg->IsPassthrough();
            InputAntiLag2::injectAl2Context(pSwapChain, fgIsActive);
        }
#else
        if (State::Instance().activeFgOutput == FGOutput::FSRFG || State::Instance().activeFgOutput == FGOutput::XeFG)
        {
            LOG_DEBUG("Calling fakenvapi");

            static UINT64 fgPresentFrame = 0;
            auto fgIsActive = fg != nullptr && fg->IsGenerating() && !fg->IsPassthrough();

            if (State::Instance().fgPresentIsCalled)
            {
                State::Instance().fgPresentIsCalled = false;
                fgPresentFrame = _frameCounter;
            }

            auto isInterpolated = fgIsActive && (_frameCounter - fgPresentFrame) > 0;

            fakenvapi::reportFGPresent(pSwapChain, fgIsActive, isInterpolated);
        }
#endif

        _frameCounter++;
        State::Instance().swapchainFrameCount = _frameCounter;
        State::Instance().frameCount = _frameCounter;

        if (State::Instance().currentFG == nullptr)
            State::Instance().scChanged = false;
    }

    LOG_DEBUG("Calling original present");

    // swapchain present
    if (pPresentParameters == nullptr)
        presentResult = pSwapChain->Present(SyncInterval, Flags);
    else
        presentResult = ((IDXGISwapChain1*) pSwapChain)->Present1(SyncInterval, Flags, pPresentParameters);

    if (presentResult == S_OK)
    {
        LOG_DEBUG("Original present result: {:X}", (UINT) presentResult);
    }
    else
    {
        LOG_ERROR("Original present result: {:X}", (UINT) presentResult);

        if (presentResult == DXGI_ERROR_DEVICE_REMOVED && State::Instance().currentD3D12Device != nullptr)
            Util::GetDeviceRemovedReason(State::Instance().currentD3D12Device);
    }

    return presentResult;
}

WrappedIDXGISwapChain4::WrappedIDXGISwapChain4(IDXGISwapChain* real, IUnknown* pDevice, HWND hWnd, UINT flags,
                                               bool isUWP, bool isComposition)
    : _real(real), _device(pDevice), _handle(hWnd), _refcount(1), _uwp(isUWP), _composition(isComposition)
{
    if (!isUWP && !isComposition)
        DlssNr::StreamlinePicture::RegisterCreatedQueue(real, pDevice, hWnd);
    _id = ++scCount;
    _lastFlags = flags;

    _real->QueryInterface(IID_PPV_ARGS(&_real1));
    if (_real1 != nullptr)
        _real1->Release();

    _real->QueryInterface(IID_PPV_ARGS(&_real2));
    if (_real2 != nullptr)
        _real2->Release();

    _real->QueryInterface(IID_PPV_ARGS(&_real3));
    if (_real3 != nullptr)
        _real3->Release();

    _real->QueryInterface(IID_PPV_ARGS(&_real4));
    if (_real4 != nullptr)
        _real4->Release();

    _real->AddRef();
    auto refCount = _real->Release();

    CheckForHdrOutput();

    HMODULE hNvPresent = GetModuleHandleW(L"NvPresent64.dll");
    if (hNvPresent != nullptr && _real != nullptr)
    {
        const auto isAddressInModule = [](void* address, HMODULE hModule) -> bool
        {
            if (address == nullptr || hModule == nullptr)
                return false;

            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hModule);
            if (dos->e_magic == IMAGE_DOS_SIGNATURE)
            {
                const auto* nt =
                    reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const BYTE*>(hModule) + dos->e_lfanew);
                if (nt->Signature == IMAGE_NT_SIGNATURE)
                {
                    uintptr_t addr = reinterpret_cast<uintptr_t>(address);
                    uintptr_t start = reinterpret_cast<uintptr_t>(hModule);
                    uintptr_t end = start + nt->OptionalHeader.SizeOfImage;
                    if (addr >= start && addr < end)
                        return true;
                }
            }

            HMODULE addrMod = nullptr;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(address), &addrMod))
            {
                return addrMod == hModule;
            }

            return false;
        };

        void** vtable = *reinterpret_cast<void***>(_real);
        bool attached = false;
        if (vtable != nullptr)
        {
            if (isAddressInModule(vtable[0], hNvPresent) || isAddressInModule(vtable[8], hNvPresent) ||
                isAddressInModule(vtable[22], hNvPresent))
            {
                attached = true;
            }
            else
            {
                // Check candidate pointer at offset +0x18 (common for interposers wrapping underlying swapchain)
                const auto* bytes = reinterpret_cast<const std::byte*>(_real);
                void* candidate = nullptr;
                std::memcpy(&candidate, bytes + 0x18, sizeof(candidate));
                if (candidate != nullptr && candidate != _real)
                {
                    void** candVtable = *reinterpret_cast<void***>(candidate);
                    if (candVtable != nullptr &&
                        (isAddressInModule(candVtable[0], hNvPresent) || isAddressInModule(candVtable[8], hNvPresent) ||
                         isAddressInModule(candVtable[22], hNvPresent)))
                    {
                        attached = true;
                    }
                }
            }
        }
        if (attached || !NVSmooth30Loader::GetStatus().SwapchainAttached)
        {
            NVSmooth30Loader::SetSwapchainAttached(attached);
        }
        LOG_INFO("NVSmooth30: Swapchain attachment verified = {}", attached);
    }

    LOG_INFO("{} created, real: {:X}, refCount: {}", _id, (UINT64) real, refCount);
}

WrappedIDXGISwapChain4::~WrappedIDXGISwapChain4() {}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::QueryInterface(REFIID riid, void** ppvObject)
{
    LOG_TRACE("Caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));

    if (riid == __uuidof(IDXGISwapChain))
    {
        AddRef();
        *ppvObject = (IDXGISwapChain*) this;
        return S_OK;
    }
    else if (riid == __uuidof(IDXGISwapChain1))
    {
        if (_real1)
        {
            AddRef();
            *ppvObject = (IDXGISwapChain1*) this;
            return S_OK;
        }
        else
        {
            return E_NOINTERFACE;
        }
    }
    else if (riid == __uuidof(IDXGISwapChain2))
    {
        if (_real2)
        {
            AddRef();
            *ppvObject = (IDXGISwapChain2*) this;
            return S_OK;
        }
        else
        {
            return E_NOINTERFACE;
        }
    }
    else if (riid == __uuidof(IDXGISwapChain3))
    {
        if (_real3)
        {
            AddRef();
            *ppvObject = (IDXGISwapChain3*) this;
            return S_OK;
        }
        else
        {
            return E_NOINTERFACE;
        }
    }
    else if (riid == __uuidof(IDXGISwapChain4))
    {
        if (_real4)
        {
            AddRef();
            *ppvObject = (IDXGISwapChain4*) this;
            return S_OK;
        }
        else
        {
            return E_NOINTERFACE;
        }
    }
    else if (riid == __uuidof(WrappedIDXGISwapChain4))
    {
        AddRef();
        *ppvObject = this;
        return S_OK;
    }
    else if (riid == __uuidof(IUnknown))
    {
        AddRef();
        *ppvObject = (IUnknown*) this;
        return S_OK;
    }
    else if (riid == __uuidof(IDXGIObject))
    {
        AddRef();
        *ppvObject = (IDXGIObject*) this;
        return S_OK;
    }
    else if (riid == __uuidof(IDXGIDeviceSubObject))
    {
        AddRef();
        *ppvObject = (IDXGIDeviceSubObject*) this;
        return S_OK;
    }

    if (_real != nullptr)
        return _real->QueryInterface(riid, ppvObject);

    *ppvObject = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE WrappedIDXGISwapChain4::AddRef()
{
    InterlockedIncrement(&_refcount);
    LOG_TRACE("Count: {}, caller: {}", _refcount, Util::WhoIsTheCaller(_ReturnAddress()));
    return _refcount;
}

ULONG STDMETHODCALLTYPE WrappedIDXGISwapChain4::Release()
{
    ULONG ret = InterlockedDecrement(&_refcount);

    LOG_TRACE("Count: {}, caller: {}", _refcount, Util::WhoIsTheCaller(_ReturnAddress()));

    if (ret == 0)
    {
#ifdef USE_LOCAL_MUTEX
        OwnedLockGuard lock(_localMutex, 999);
#endif

        if (_handle != nullptr)
            MenuOverlayDx::CleanupRenderTarget(true, _handle, _real);

        auto& state = State::Instance();
        DlssNr::InvalidateDx11FinishedPresentation();
        ForgetPublishedPresentQueue();

        if (state.currentSwapchain == this)
            state.currentSwapchain = nullptr;

        if (state.currentWrappedSwapchain == this)
            state.currentWrappedSwapchain = nullptr;

        if (state.currentRealSwapchain == this)
            state.currentRealSwapchain = nullptr;

        auto fg = State::Instance().currentFG;
        if (fg != nullptr && _handle != nullptr && fg->Hwnd() == _handle && fg->Mutex.getOwner() != 1 &&
            fg->SwapchainContext() != nullptr)
        {
            fg->Deactivate();
            fg->ReleaseSwapchain(_handle);

            if (State::Instance().currentFGSwapchain != nullptr)
                State::Instance().currentFGSwapchain = nullptr;
        }

        auto refCount = _real->Release();

        // Disabled for now, cause issues with some games
        /*
        IDXGISwapChain* skSC = nullptr;
        if (_real->QueryInterface(IID_IUnwrappedDXGISwapChain, (void**) &skSC) == S_OK && skSC != nullptr)
        {
            skSC->Release();
            LOG_DEBUG("Found SK swapchain, skip releasing of main swapchain");
        }
        else
        {
            // Release real swapchain, otherwise it can cause issues when re-creating swapchain with same handle
            while (refCount > 0)
            {
                LOG_DEBUG("Waiting for real swapchain to be released, refCount: {}", refCount);
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                refCount = _real->Release();
            }
        }
        */

        LOG_DEBUG("Real swapchain released, refCount: {}", refCount);

    }

    if (ret == 0)
        delete this;

    return ret;
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetPrivateData(REFGUID Name, UINT DataSize, const void* pData)
{
    return _real->SetPrivateData(Name, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown)
{
    return _real->SetPrivateDataInterface(Name, pUnknown);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData)
{
    return _real->GetPrivateData(Name, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetParent(REFIID riid, void** ppParent)
{
    return _real->GetParent(riid, ppParent);
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetDevice(REFIID riid, void** ppDevice)
{
    return _real->GetDevice(riid, ppDevice);
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::Present(UINT SyncInterval, UINT Flags)
{
    if (_real == nullptr)
        return DXGI_ERROR_DEVICE_REMOVED;

#ifdef USE_LOCAL_MUTEX
    OwnedLockGuard lock(_localMutex, 4);
#endif

    if (_composition && !IsCompositionWindow(_handle))
        _handle = FindCompositionWindow();
    if (_composition && _handle == nullptr)
    {
        if ((Flags & DXGI_PRESENT_TEST) == 0 && IsCurrentSwapchain())
            DlssNr::TakeDx11FinishedPicture(this, nullptr, nullptr);
        return _real->Present(SyncInterval, Flags);
    }

    HRESULT result;

    if ((Flags & DXGI_PRESENT_TEST) == 0)
    {
        const auto device = PresentDevice();
        const auto frame =
            IsCurrentSwapchain() && State::Instance().swapchainInteropApi == SwapchainInteropApi::None
                ? DlssNr::TakeDx11FinishedPicture(this, device.Get(), !_composition && !_uwp ? _handle : nullptr)
                : 0;
        if (device == nullptr)
            return _real->Present(SyncInterval, Flags);

        result = LocalPresent(_real, SyncInterval, Flags, nullptr, device.Get(), _handle, _uwp, frame);

        // When Reflex can't be used to limit, sleep in present
        if (!State::Instance().reflexLimitsFps && State::Instance().activeFgOutput == FGOutput::NoFG &&
            FrameLimitPolicy::AppliesInMode(State::Instance().externalFrameGeneration) &&
            !IdentifyGpu::getPrimaryGpu().usesDxvk && !XellHooks::canLimit())
            FrameLimit::sleep(false);
    }
    else
    {
        result = _real->Present(SyncInterval, Flags);
    }

    return result;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface)
{
    auto result = _real->GetBuffer(Buffer, riid, ppSurface);
    return result;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget)
{
    LOG_DEBUG("Fullscreen: {}, pTarget: {:X}, Caller: {}", Fullscreen, (size_t) pTarget,
              Util::WhoIsTheCaller(_ReturnAddress()));

    HRESULT result = S_OK;

    bool ffxLock = false;

    {
#ifdef USE_LOCAL_MUTEX
        // dlssg calls this from present it seems
        // don't try to get a mutex when present owns it while dlssg mod is enabled
        const uint32_t currentOwner = _localMutex.getOwner();
        const bool presentOwnsLock = (currentOwner == 4 || currentOwner == 5);
        if (!presentOwnsLock)
        {
            OwnedLockGuard lock(_localMutex, 3);
        }
#endif
        if (Config::Instance()->FGUseMutexForSwapchain.value_or_default())
        {

            if (State::Instance().currentFG != nullptr && State::Instance().currentFG->IsActive() &&
                State::Instance().currentFG->Mutex.getOwner() != 3)
            {
                LOG_TRACE("Waiting ffxMutex 3, current: {}", State::Instance().currentFG->Mutex.getOwner());
                State::Instance().currentFG->Mutex.lock(3);
                ffxLock = true;
                LOG_TRACE("Accuired ffxMutex: {}", State::Instance().currentFG->Mutex.getOwner());
            }
            else
            {
                LOG_TRACE("Skipping ffxMutex, owner is already 3");
            }
        }

        result = _real->SetFullscreenState(Fullscreen, pTarget);
        if (result == S_OK && IsCurrentSwapchain())
            State::Instance().realExclusiveFullscreen = Fullscreen;

        if (result != S_OK)
            LOG_ERROR("result: {:X}", (UINT) result);
        else
            LOG_DEBUG("result: {:X}", result);
    }

    if (ffxLock)
    {
        LOG_TRACE("Releasing ffxMutex: {}", State::Instance().currentFG->Mutex.getOwner());
        State::Instance().currentFG->Mutex.unlockThis(3);
    }

    return result;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
    return _real->GetFullscreenState(pFullscreen, ppTarget);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) { return _real->GetDesc(pDesc); }

bool WrappedIDXGISwapChain4::IsCurrentSwapchain() const
{
    const auto& state = State::Instance();
    return state.currentSwapchain == this ||
           (state.currentWrappedSwapchain == this &&
            (state.currentSwapchain == nullptr || state.currentSwapchain == _real));
}

ComPtr<IUnknown> WrappedIDXGISwapChain4::PresentDevice()
{
    std::scoped_lock lock(presentDeviceMutex);
    return _device;
}

void WrappedIDXGISwapChain4::TryPublishPresentQueue(IUnknown* expectedDevice, ID3D12CommandQueue* queue)
{
    std::scoped_lock lock(presentDeviceMutex);
    auto& state = State::Instance();
    if (queue == nullptr || _device.Get() != expectedDevice || !IsCurrentSwapchain() || state.currentCommandQueue != nullptr)
        return;

    state.currentCommandQueue = queue;
    publishedPresentQueue = { this, queue };
}

void WrappedIDXGISwapChain4::PublishFactoryPresentQueue(ID3D12CommandQueue* queue, const WrappedIDXGISwapChain4* owner)
{
    std::scoped_lock lock(presentDeviceMutex);
    if (owner != nullptr && (queue == nullptr || owner->_device.Get() != queue || !owner->IsCurrentSwapchain()))
        return;

    // A legacy publisher may reuse the previous owner's queue without adopting that owner.
    publishedPresentQueue = { owner, owner != nullptr ? queue : nullptr };
    State::Instance().currentCommandQueue = queue;
}

void WrappedIDXGISwapChain4::ForgetPublishedPresentQueue()
{
    std::scoped_lock lock(presentDeviceMutex);
    auto& state = State::Instance();
    if ((publishedPresentQueue.owner == this && state.currentCommandQueue == publishedPresentQueue.queue) ||
        (IsCurrentSwapchain() && state.currentCommandQueue == _device.Get()))
        state.currentCommandQueue = nullptr;
    if (publishedPresentQueue.owner == this)
        publishedPresentQueue = {};
}

void WrappedIDXGISwapChain4::ReplacePresentQueue(ID3D12CommandQueue* queue)
{
    ComPtr<IUnknown> next(queue);
    ComPtr<IUnknown> previous;
    {
        std::scoped_lock lock(presentDeviceMutex);
        auto& state = State::Instance();
        if (IsCurrentSwapchain())
        {
            state.currentCommandQueue = queue;
            publishedPresentQueue = { queue != nullptr ? this : nullptr, queue };
        }
        else if (publishedPresentQueue.owner == this && _device.Get() != queue)
        {
            if (state.currentCommandQueue == publishedPresentQueue.queue)
                state.currentCommandQueue = nullptr;
            publishedPresentQueue = {};
        }

        previous = std::move(_device);
        _device = std::move(next);
    }
    // A proxy can call into DXGI when its final reference goes away.
}

void WrappedIDXGISwapChain4::AdjustResizeForVsync(UINT& bufferCount, UINT& flags, bool mayChangeBufferCount)
{
    const auto& state = State::Instance();
    if (_composition || !IsCurrentSwapchain() || !Config::Instance()->OverrideVsync.value_or_default() ||
        state.SCExclusiveFullscreen || state.currentFG != nullptr || state.externalFrameGeneration)
        return;

    DXGI_SWAP_CHAIN_DESC desc {};
    if (FAILED(_real->GetDesc(&desc)))
        return;

    // DXGI keeps the original tearing capability and a zero count keeps the current buffers.
    flags = (flags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) | (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
    if (mayChangeBufferCount && bufferCount == 1 &&
        (desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD || desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL))
        bufferCount = 2;
}

void WrappedIDXGISwapChain4::RefreshResizeState(UINT bufferCount, UINT width, UINT height, UINT flags)
{
    if (!IsCurrentSwapchain())
        return;

    auto& state = State::Instance();
    DXGI_SWAP_CHAIN_DESC desc {};
    const bool hasDesc = SUCCEEDED(_real->GetDesc(&desc));
    if (hasDesc)
    {
        bufferCount = desc.BufferCount;
        width = desc.BufferDesc.Width;
        height = desc.BufferDesc.Height;
        flags = desc.Flags;
    }
    else if (bufferCount == 0 && _real1 != nullptr)
    {
        DXGI_SWAP_CHAIN_DESC1 desc1 {};
        if (SUCCEEDED(_real1->GetDesc1(&desc1)))
        {
            bufferCount = desc1.BufferCount;
            width = desc1.Width;
            height = desc1.Height;
            flags = desc1.Flags;
        }
    }

    std::vector<IUnknown*> buffers;
    for (UINT i = 0; i < bufferCount; ++i)
    {
        IUnknown* buffer = nullptr;
        if (_real->GetBuffer(i, IID_PPV_ARGS(&buffer)) == S_OK)
        {
            buffers.push_back(buffer);
            buffer->Release();
        }
    }

    // Layered DXGI calls can select another swapchain while retrieving the new descriptors.
    if (!IsCurrentSwapchain())
        return;

    if (hasDesc)
        state.currentSwapchainDesc = desc;

    state.SCAllowTearing = (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
    if (state.currentFeature == nullptr)
    {
        if (width != 0)
            state.screenWidth = static_cast<float>(width);
        if (height != 0)
            state.screenHeight = static_cast<float>(height);
        state.lastMipBias = 100.0f;
        state.lastMipBiasMax = -100.0f;
    }
    state.scBuffers = std::move(buffers);

    if (Config::Instance()->FGEnabled.value_or_default())
    {
        state.fgResetCapturedResources = true;
        state.fgOnlyUseCapturedResources = false;
        state.fgChanged = true;
    }
    state.scChanged = true;

    // Reapply the configured HDR color space after DXGI recreates the game back buffers.
    auto config = Config::Instance();
    if (_real3 != nullptr && config->ForceHDR.value_or_default() && !config->SkipColorSpace.value_or_default())
    {
        const auto colorSpace = config->UseHDR10.value_or_default() ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                                                                  : DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        UINT support = 0;
        const auto supportResult = _real3->CheckColorSpaceSupport(colorSpace, &support);
        if (FAILED(supportResult))
            LOG_ERROR("CheckColorSpaceSupport error: {:X}", (UINT) supportResult);
        else if (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)
        {
            const auto colorResult = _real3->SetColorSpace1(colorSpace);
            if (SUCCEEDED(colorResult))
                DlssNr::FinishedPictureColorSpace(_real3, colorSpace);
            else
                LOG_ERROR("SetColorSpace1 error: {:X}", (UINT) colorResult);
        }
    }
    if (IsCurrentSwapchain())
        CheckForHdrOutput();
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height,
                                                                DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    if (State::Instance().currentWrappedSwapchain == this)
        DlssNr::InvalidateDx11FinishedPresentation();
    if (!DlssNr::WaitForFinishedPicture())
        return DXGI_ERROR_WAS_STILL_DRAWING;
    LOG_DEBUG("");

#ifdef USE_LOCAL_MUTEX
    // dlssg calls this from present it seems
    // don't try to get a mutex when present owns it while dlssg mod is enabled
    const uint32_t currentOwner = _localMutex.getOwner();
    const bool presentOwnsLock = (currentOwner == 4 || currentOwner == 5);
    if (!presentOwnsLock)
    {
        OwnedLockGuard lock(_localMutex, 1);
    }
#endif

    auto& state = State::Instance();
    std::optional<OwnedLockGuard> fgLock;
    auto* fg = IsCurrentSwapchain() ? state.currentFG : nullptr;
    if (fg != nullptr && Config::Instance()->FGUseMutexForSwapchain.value_or_default())
        fgLock.emplace(fg->Mutex, 3);

    if (_handle != nullptr)
        MenuOverlayDx::CleanupRenderTarget(true, _handle, _real, IsCurrentSwapchain());

    AdjustResizeForVsync(BufferCount, SwapChainFlags, true);

    LOG_DEBUG("BufferCount: {}, Width: {}, Height: {}, NewFormat: {}, SwapChainFlags: {:X}", BufferCount, Width, Height,
              (UINT) NewFormat, SwapChainFlags);
    WaitForGPUIdle(PresentDevice().Get());

#ifdef DXGI_DEBUG_ENABLED
    ReportDXGILiveObjects();

#ifdef ENABLE_DEBUG_LAYER_DX12
    ReportD3D12LiveObjects(State::Instance().currentD3D12Device);
#endif
#endif

    HRESULT result;
    if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
    {
        ScopedSkipHeapCapture skipHeapCapture {};
        result = _real->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }
    else
    {
        result = _real->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }

    if (SUCCEEDED(result))
    {
        _lastFlags = SwapChainFlags;
        RefreshResizeState(BufferCount, Width, Height, SwapChainFlags);
    }
    if (result == DXGI_ERROR_DEVICE_REMOVED && state.currentD3D12Device != nullptr)
        Util::GetDeviceRemovedReason(state.currentD3D12Device);

#ifdef DXGI_DEBUG_ENABLED
    if (result != S_OK)
        ReadDxgiInfoQueue();
#endif

    LOG_DEBUG("result: {:X}", (UINT) result);
    return result;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters)
{
    return _real->ResizeTarget(pNewTargetParameters);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetContainingOutput(IDXGIOutput** ppOutput)
{
    return _real->GetContainingOutput(ppOutput);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats)
{
    return _real->GetFrameStatistics(pStats);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetLastPresentCount(UINT* pLastPresentCount)
{
    return _real->GetLastPresentCount(pLastPresentCount);
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc)
{
    return _real1->GetDesc1(pDesc);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
    return _real1->GetFullscreenDesc(pDesc);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetHwnd(HWND* pHwnd) { return _real1->GetHwnd(pHwnd); }

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetCoreWindow(REFIID refiid, void** ppUnk)
{
    return _real1->GetCoreWindow(refiid, ppUnk);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::Present1(UINT SyncInterval, UINT Flags,
                                                           const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    if (_real1 == nullptr)
        return DXGI_ERROR_DEVICE_REMOVED;

#ifdef USE_LOCAL_MUTEX
    OwnedLockGuard lock(_localMutex, 5);
#endif

    if (_composition && !IsCompositionWindow(_handle))
        _handle = FindCompositionWindow();
    if (_composition && _handle == nullptr)
    {
        if ((Flags & DXGI_PRESENT_TEST) == 0 && IsCurrentSwapchain())
            DlssNr::TakeDx11FinishedPicture(this, nullptr, nullptr);
        return _real1->Present1(SyncInterval, Flags, pPresentParameters);
    }

    HRESULT result;

    if ((Flags & DXGI_PRESENT_TEST) == 0)
    {
        const auto device = PresentDevice();
        // A partial Present1 can retain the old surface outside its dirty region.
        const bool wholePicture =
            !pPresentParameters || (!pPresentParameters->DirtyRectsCount && !pPresentParameters->pScrollRect &&
                                    !pPresentParameters->pScrollOffset);
        const auto frame = IsCurrentSwapchain() && State::Instance().swapchainInteropApi == SwapchainInteropApi::None
                               ? DlssNr::TakeDx11FinishedPicture(
                                     this, device.Get(), wholePicture && !_composition && !_uwp ? _handle : nullptr)
                               : 0;
        if (device == nullptr)
            return _real1->Present1(SyncInterval, Flags, pPresentParameters);

        result = LocalPresent(_real1, SyncInterval, Flags, pPresentParameters, device.Get(), _handle, _uwp, frame);

        // When Reflex can't be used to limit, sleep in present
        if (!State::Instance().reflexLimitsFps && State::Instance().activeFgOutput == FGOutput::NoFG &&
            FrameLimitPolicy::AppliesInMode(State::Instance().externalFrameGeneration) &&
            !IdentifyGpu::getPrimaryGpu().usesDxvk && !XellHooks::canLimit())
            FrameLimit::sleep(false);
    }
    else
    {
        result = _real1->Present1(SyncInterval, Flags, pPresentParameters);
    }

    return result;
}

BOOL STDMETHODCALLTYPE WrappedIDXGISwapChain4::IsTemporaryMonoSupported(void)
{
    return _real1->IsTemporaryMonoSupported();
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput)
{
    return _real1->GetRestrictToOutput(ppRestrictToOutput);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetBackgroundColor(const DXGI_RGBA* pColor)
{
    return _real1->SetBackgroundColor(pColor);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetBackgroundColor(DXGI_RGBA* pColor)
{
    return _real1->GetBackgroundColor(pColor);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetRotation(DXGI_MODE_ROTATION Rotation)
{
    return _real1->SetRotation(Rotation);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetRotation(DXGI_MODE_ROTATION* pRotation)
{
    return _real1->GetRotation(pRotation);
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetSourceSize(UINT Width, UINT Height)
{
    return _real2->SetSourceSize(Width, Height);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetSourceSize(UINT* pWidth, UINT* pHeight)
{
    return _real2->GetSourceSize(pWidth, pHeight);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetMaximumFrameLatency(UINT MaxLatency)
{
    return _real2->SetMaximumFrameLatency(MaxLatency);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetMaximumFrameLatency(UINT* pMaxLatency)
{
    return _real2->GetMaximumFrameLatency(pMaxLatency);
}

HANDLE STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetFrameLatencyWaitableObject(void)
{
    return _real2->GetFrameLatencyWaitableObject();
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real2->SetMatrixTransform(pMatrix);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real2->GetMatrixTransform(pMatrix);
}

UINT STDMETHODCALLTYPE WrappedIDXGISwapChain4::GetCurrentBackBufferIndex(void)
{
    auto index = _real3->GetCurrentBackBufferIndex();
    // LOG_TRACE("index: {}", index);
    return index;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                                         UINT* pColorSpaceSupport)
{
    return _real3->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport);
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace)
{
    auto result = _real3->SetColorSpace1(ColorSpace);

    if (SUCCEEDED(result))
    {
        UpdateOutputColorSpace(ColorSpace);
        DlssNr::FinishedPictureColorSpace(_real3, ColorSpace);

        CheckForHdrOutput();

        LOG_INFO("Output HDR Active: {}", State::Instance().hdrOutputActive);

        // What one unit of the buffer means, which is the question the white point is really asking.
        //
        // Two of these encodings are absolute. PQ (ST.2084) puts 1.0 at 10,000 nits by definition, and
        // scRGB -- linear, Rec.709 primaries -- puts 1.0 at 80 nits. In either the divisor this pass
        // wants is arithmetic rather than a guess or a reading: paper white in nits over the unit. The
        // rest are relative and say nothing about scale.
        //
        // Logged rather than used, for now. Whether a game that reports one of these actually honours it
        // is the thing worth knowing before anything is built on it.
        const char* meaning = "relative -- no scale to be had";
        const char* name = "other";

        switch (ColorSpace)
        {
        case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
            name = "PQ / ST.2084 (HDR10)";
            meaning = "absolute: 1.0 = 10000 nits, so 203-nit paper white = 0.0203";
            break;
        case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
            name = "scRGB (linear, Rec.709)";
            meaning = "absolute: 1.0 = 80 nits, so 203-nit paper white = 2.5375";
            break;
        case DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020:
            name = "HLG";
            break;
        case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:
            name = "Rec.2020, gamma 2.2";
            break;
        case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
            name = "sRGB (SDR)";
            break;
        default:
            break;
        }

        LOG_INFO("DLSS-NR: swapchain colour space {} -- {} ({})", (int) ColorSpace, name, meaning);

        MenuOverlayDx::ApplyThemeStyle();
    }

    return result;
}

HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height,
                                                                 DXGI_FORMAT Format, UINT SwapChainFlags,
                                                                 const UINT* pCreationNodeMask,
                                                                 IUnknown* const* ppPresentQueue)
{
    if (State::Instance().currentWrappedSwapchain == this)
        DlssNr::InvalidateDx11FinishedPresentation();
    if (!DlssNr::WaitForFinishedPicture())
        return DXGI_ERROR_WAS_STILL_DRAWING;
    LOG_DEBUG("");

#ifdef USE_LOCAL_MUTEX
    // dlssg calls this from present it seems
    // don't try to get a mutex when present owns it while dlssg mod is enabled
    const uint32_t currentOwner = _localMutex.getOwner();
    const bool presentOwnsLock = (currentOwner == 4 || currentOwner == 5);
    if (!presentOwnsLock)
    {
        OwnedLockGuard lock(_localMutex, 2);
    }
#endif

    auto& state = State::Instance();
    std::optional<OwnedLockGuard> fgLock;
    auto* fg = IsCurrentSwapchain() ? state.currentFG : nullptr;
    if (fg != nullptr && state.activeFgOutput == FGOutput::FSRFG &&
        Config::Instance()->FGUseMutexForSwapchain.value_or_default())
        fgLock.emplace(fg->Mutex, 3);

    if (_handle != nullptr)
        MenuOverlayDx::CleanupRenderTarget(true, _handle, _real, IsCurrentSwapchain());

    // The arrays belong to the caller and contain one entry per requested buffer.
    AdjustResizeForVsync(BufferCount, SwapChainFlags, pCreationNodeMask == nullptr && ppPresentQueue == nullptr);

    LOG_DEBUG("BufferCount: {}, Width: {}, Height: {}, NewFormat: {}, SwapChainFlags: {:X}", BufferCount, Width, Height,
              (UINT) Format, SwapChainFlags);

    // Existing back buffers and overlay work still use the queue bound before the resize.
    WaitForGPUIdle(PresentDevice().Get());

    bool legacyResize = false;
    const bool usesOptiFg = state.activeFgOutput == FGOutput::FSRFG || state.activeFgOutput == FGOutput::XeFG;
    if (usesOptiFg && fg != nullptr)
    {
        ComPtr<IDXGISwapChain> skSwapchain;
        legacyResize = _real->QueryInterface(IID_IUnwrappedDXGISwapChain, (void**) skSwapchain.GetAddressOf()) == S_OK &&
                       skSwapchain != nullptr;
        if (legacyResize)
            LOG_DEBUG("Found SK swapchain, using ResizeBuffers instead of ResizeBuffers1");

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

#ifdef DXGI_DEBUG_ENABLED
    ReportDXGILiveObjects();

#ifdef ENABLE_DEBUG_LAYER_DX12
    ReportD3D12LiveObjects(State::Instance().currentD3D12Device);
#endif
#endif

    const auto resize = [&]
    {
        if (legacyResize)
            return _real3->ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);
        return _real3->ResizeBuffers1(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask,
                                      ppPresentQueue);
    };

    HRESULT result;
    if (Config::Instance()->FGDontUseSwapchainBuffers.value_or_default())
    {
        ScopedSkipHeapCapture skipHeapCapture {};
        result = resize();
    }
    else
    {
        result = resize();
    }

    if (SUCCEEDED(result))
    {
        _lastFlags = SwapChainFlags;
        if (!legacyResize && ppPresentQueue != nullptr && (BufferCount != 0 || pCreationNodeMask != nullptr))
        {
            UINT queueCount = BufferCount;
            if (queueCount == 0)
            {
                // A zero-count resize can still rebind queues for the retained buffers.
                DXGI_SWAP_CHAIN_DESC1 desc1 {};
                DXGI_SWAP_CHAIN_DESC desc {};
                if (SUCCEEDED(_real3->GetDesc1(&desc1)))
                    queueCount = desc1.BufferCount;
                else if (SUCCEEDED(_real->GetDesc(&desc)))
                    queueCount = desc.BufferCount;
            }

            // This path tracks a single presentation queue. Leave rotating per-buffer queues to DXGI.
            ComPtr<ID3D12CommandQueue> resizeQueue;
            ComPtr<IUnknown> identity;
            for (UINT i = 0; i < queueCount; ++i)
            {
                auto* queueObject = ppPresentQueue[i];
                if (queueObject == nullptr)
                {
                    resizeQueue.Reset();
                    break;
                }

                // Match creation's Streamline unwrapping, then acquire the typed queue through COM.
                IUnknown* realQueue = nullptr;
                if (Util::CheckForRealObject(__FUNCTION__, queueObject, &realQueue) && realQueue != nullptr)
                    queueObject = realQueue;

                ComPtr<ID3D12CommandQueue> queue;
                ComPtr<IUnknown> objectIdentity;
                if (FAILED(queueObject->QueryInterface(IID_PPV_ARGS(&queue))) || queue == nullptr ||
                    FAILED(queue->QueryInterface(IID_PPV_ARGS(&objectIdentity))) || objectIdentity == nullptr ||
                    (identity != nullptr && identity.Get() != objectIdentity.Get()))
                {
                    resizeQueue.Reset();
                    break;
                }
                if (resizeQueue == nullptr)
                {
                    resizeQueue = std::move(queue);
                    identity = std::move(objectIdentity);
                }
            }

            // A successful resize can drop DXGI's last reference to the old queue. In the
            // rotating/unknown case, preserve native Present and suspend OptiScaler's queue work here.
            ReplacePresentQueue(resizeQueue.Get());
        }

        RefreshResizeState(BufferCount, Width, Height, SwapChainFlags);
    }
    if (result == DXGI_ERROR_DEVICE_REMOVED && state.currentD3D12Device != nullptr)
        Util::GetDeviceRemovedReason(state.currentD3D12Device);

#ifdef DXGI_DEBUG_ENABLED
    if (result != S_OK)
        ReadDxgiInfoQueue();
#endif

    LOG_DEBUG("result: {:X}", (UINT) result);
    return result;
}

//
HRESULT STDMETHODCALLTYPE WrappedIDXGISwapChain4::SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size,
                                                                 void* pMetaData)
{
    return _real4->SetHDRMetaData(Type, Size, pMetaData);
}
