#include "pch.h"
#include "menu_overlay_base.h"
#include "menu_overlay_dx.h"

#include <Util.h>
#include <Logger.h>
#include <Config.h>

#include <imgui/imgui_impl_dx11.h>
#include <imgui/imgui_impl_dx12.h>
#include <imgui/imgui_impl_win32.h>
#include <wrl/client.h>

#include <mutex>

// menu
static int const NUM_BACK_BUFFERS = 16; // DXGI_MAX_SWAP_CHAIN_BUFFERS
static int const SRV_HEAP_SIZE = 64;
static bool _dx11Device = false;
static bool _dx12Device = false;

// for dx11
static ID3D11Device* g_pd3dDevice = nullptr;
static ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
static ID3D11RenderTargetView* g_pd3dRenderTarget = nullptr;

// for dx12; ImGui borrows the device and queue until its renderer shuts down.
// Release these explicitly so COM does not run during process exit.
static ID3D12Device* g_pd3dDeviceParam = nullptr;
static ID3D12DescriptorHeap* g_pd3dRtvDescHeap = nullptr;
static ID3D12DescriptorHeap* g_pd3dSrvDescHeap = nullptr;
static DescriptorHeapAllocator g_pd3dSrvDescHeapAlloc;
static ID3D12CommandQueue* g_pd3dCommandQueue = nullptr;
static ID3D12GraphicsCommandList* g_pd3dCommandList = nullptr;
static ID3D12CommandAllocator* g_commandAllocators[NUM_BACK_BUFFERS] = {};
static ID3D12Resource* g_mainRenderTargetResource[NUM_BACK_BUFFERS] = {};
static D3D12_CPU_DESCRIPTOR_HANDLE g_mainRenderTargetDescriptor[NUM_BACK_BUFFERS] = {};

// The owning wrapper calls cleanup before releasing or resizing the chain.
// Keep comparison tokens only: owning the swapchain here could prevent that cleanup.
static HWND g_overlayWindow = nullptr;
static IDXGISwapChain* g_overlaySwapchain = nullptr;
static IUnknown* g_overlaySwapchainIdentity = nullptr;
static ID3D12Fence* g_abandonedOverlayFence = nullptr;
static bool g_abandonedOverlayFenceFailed = false;

static std::mutex g_overlayMutex;
static thread_local bool g_insideOverlay = false;

struct OverlayCallScope
{
    OverlayCallScope() { g_insideOverlay = true; }
    ~OverlayCallScope() { g_insideOverlay = false; }
};

// status
static bool _isInited = false;
static bool _d3d12Captured = false;

// for showing
static bool _showRenderImGuiDebugOnce = true;

static Microsoft::WRL::ComPtr<ID3D12CommandQueue> ResolveOverlayQueue(IUnknown* object)
{
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    if (object->QueryInterface(IID_PPV_ARGS(queue.GetAddressOf())) != S_OK || !queue)
        return {};

    constexpr IID streamlineProxy { 0xADEC44E2, 0x61F0, 0x45C3, { 0xAD, 0x9F, 0x1B, 0x37, 0x37, 0x92, 0x84, 0xFF } };
    Microsoft::WRL::ComPtr<IUnknown> original;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> nativeQueue;
    if (queue->QueryInterface(streamlineProxy, reinterpret_cast<void**>(original.GetAddressOf())) == S_OK && original &&
        original.As(&nativeQueue) == S_OK && nativeQueue)
        return nativeQueue;

    return queue;
}

static Microsoft::WRL::ComPtr<IUnknown> OverlayIdentity(IUnknown* object)
{
    Microsoft::WRL::ComPtr<IUnknown> identity;
    if (object->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf())) == S_OK)
        return identity;
    return {};
}

static bool SameComObject(IUnknown* first, IUnknown* second)
{
    if (first == second)
        return true;
    if (!first || !second)
        return false;

    const auto firstIdentity = OverlayIdentity(first);
    return firstIdentity && firstIdentity.Get() == OverlayIdentity(second).Get();
}

static bool MatchesOverlaySwapchain(IDXGISwapChain* swapchain)
{
    return swapchain == g_overlaySwapchain ||
           (g_overlaySwapchainIdentity != nullptr && OverlayIdentity(swapchain).Get() == g_overlaySwapchainIdentity);
}

static void ClearOverlayOwner()
{
    g_overlayWindow = nullptr;
    g_overlaySwapchain = nullptr;
    g_overlaySwapchainIdentity = nullptr;
}

static int GetCorrectDXGIFormat(int eCurrentFormat)
{
    switch (eCurrentFormat)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    return eCurrentFormat;
}

static void CreateRenderTargetDx12(ID3D12Device* device, IDXGISwapChain* pSwapChain)
{
    LOG_FUNC();

    DXGI_SWAP_CHAIN_DESC sd;
    HRESULT hr = pSwapChain->GetDesc(&sd);

    if (hr != S_OK)
    {
        LOG_ERROR("pSwapChain->GetDesc: {0:X}", (unsigned long) hr);
        return;
    }

    if (sd.BufferCount == 0 || sd.BufferCount > NUM_BACK_BUFFERS)
    {
        LOG_ERROR("Swapchain has {} buffers, menu supports 1 to {}", sd.BufferCount, NUM_BACK_BUFFERS);
        return;
    }

    for (UINT i = 0; i < sd.BufferCount; ++i)
    {
        ID3D12Resource* pBackBuffer = nullptr;
        auto result = pSwapChain->GetBuffer(i, IID_PPV_ARGS(&pBackBuffer));

        if (result != S_OK)
        {
            LOG_ERROR("pSwapChain->GetBuffer: {:X}", (unsigned long) result);
            return;
        }

        if (pBackBuffer != nullptr)
        {
            D3D12_RENDER_TARGET_VIEW_DESC desc = {};
            desc.Format = static_cast<DXGI_FORMAT>(GetCorrectDXGIFormat(sd.BufferDesc.Format));
            desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;

            device->CreateRenderTargetView(pBackBuffer, &desc, g_mainRenderTargetDescriptor[i]);
            g_mainRenderTargetResource[i] = pBackBuffer;
        }
    }

    LOG_INFO("done!");
}

static void CleanupRenderTargetDx12(bool clearQueue)
{
    if (!_isInited || !_dx12Device || State::Instance().isShuttingDown)
        return;

    for (UINT i = 0; i < NUM_BACK_BUFFERS; ++i)
    {
        SAFE_RELEASE(g_mainRenderTargetResource[i]);
    }

    LOG_TRACE("clearQueue: {}", clearQueue);

    if (clearQueue)
    {
        if (MenuOverlayBase::IsInited() && ImGui::GetIO().BackendRendererUserData)
            ImGui_ImplDX12_Shutdown(false);

        SAFE_RELEASE(g_pd3dRtvDescHeap);
        SAFE_RELEASE(g_pd3dSrvDescHeap);

        for (UINT i = 0; i < NUM_BACK_BUFFERS; ++i)
        {
            SAFE_RELEASE(g_commandAllocators[i]);
        }

        SAFE_RELEASE(g_pd3dCommandList);

        SAFE_RELEASE(g_pd3dCommandQueue);
        SAFE_RELEASE(g_pd3dDeviceParam);
        SAFE_RELEASE(g_abandonedOverlayFence);
        g_abandonedOverlayFenceFailed = false;
        ClearOverlayOwner();

        g_pd3dSrvDescHeapAlloc.Destroy();

        _dx12Device = false;
        _isInited = false;
    }
}

static void CreateRenderTargetDx11(IDXGISwapChain* pSwapChain)
{
    ID3D11Texture2D* pBackBuffer = NULL;
    pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));

    if (pBackBuffer)
    {
        DXGI_SWAP_CHAIN_DESC sd;
        pSwapChain->GetDesc(&sd);

        D3D11_RENDER_TARGET_VIEW_DESC desc = {};
        desc.Format = static_cast<DXGI_FORMAT>(GetCorrectDXGIFormat(sd.BufferDesc.Format));
        desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;

        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, &desc, &g_pd3dRenderTarget);
        pBackBuffer->Release();
    }
}

static void CleanupRenderTargetDx11(bool shutDown)
{
    if (!_isInited || !_dx11Device || State::Instance().isShuttingDown)
        return;

    if (!shutDown)
        LOG_FUNC();

    SAFE_RELEASE(g_pd3dRenderTarget);

    if (MenuOverlayBase::IsInited() && ImGui::GetIO().BackendRendererUserData)
        ImGui_ImplDX11_Shutdown(false);

    g_pd3dDevice = nullptr;
    g_pd3dDeviceContext = nullptr;
    ClearOverlayOwner();
    _dx11Device = false;
    _isInited = false;
}

static bool ReleaseAbandonedOverlay()
{
    if (State::Instance().isShuttingDown)
        return false;

    const bool deviceRemoved = g_pd3dDeviceParam != nullptr && FAILED(g_pd3dDeviceParam->GetDeviceRemovedReason());
    const bool windowDestroyed = g_abandonedOverlayFence != nullptr || g_abandonedOverlayFenceFailed ||
                                 (g_overlayWindow != nullptr && !IsWindow(g_overlayWindow));
    if (!deviceRemoved && !windowDestroyed)
        return false;

    if (_dx11Device)
    {
        CleanupRenderTargetDx11(false);
        return true;
    }

    if (!deviceRemoved && g_pd3dCommandQueue != nullptr)
    {
        // A dead HWND proves owner loss, not GPU completion. Signal only on
        // handoff and keep the old binding until a later Present sees completion.
        if (g_abandonedOverlayFenceFailed)
            return false;
        if (g_abandonedOverlayFence == nullptr)
        {
            Microsoft::WRL::ComPtr<ID3D12Fence> fence;
            if (FAILED(g_pd3dDeviceParam->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) ||
                !fence || FAILED(g_pd3dCommandQueue->Signal(fence.Get(), 1)))
            {
                g_abandonedOverlayFenceFailed = true;
                return false;
            }
            g_abandonedOverlayFence = fence.Detach();
        }
        if (g_abandonedOverlayFence->GetCompletedValue() < 1)
            return false;
    }

    CleanupRenderTargetDx12(true);
    return true;
}

static void RenderImGui_DX11(IDXGISwapChain* pSwapChain)
{
    bool drawMenu = false;

    do
    {
        if (!MenuOverlayBase::IsInited())
            break;

        // Draw only when menu activated
        // if (!MenuOverlayBase::IsVisible())
        //    break;

        if (!_dx11Device || g_pd3dDevice == nullptr)
            break;

        drawMenu = true;

    } while (false);

    if (!drawMenu)
    {
        MenuOverlayBase::HideMenu();
        return;
    }

    LOG_FUNC();

    ImGuiIO& io = ImGui::GetIO();
    (void) io;

    if (io.BackendRendererUserData == nullptr)
    {
        if (pSwapChain->GetDevice(IID_PPV_ARGS(&g_pd3dDevice)) == S_OK)
        {
            g_pd3dDevice->Release();
            g_pd3dDevice->GetImmediateContext(&g_pd3dDeviceContext);
            g_pd3dDeviceContext->Release();
            ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);
        }
    }

    if (_isInited)
    {
        if (!g_pd3dRenderTarget)
            CreateRenderTargetDx11(pSwapChain);

        if (ImGui::GetCurrentContext() && g_pd3dRenderTarget)
        {
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();

            if (MenuOverlayBase::RenderMenu())
            {
                ImGui::Render();

                g_pd3dDeviceContext->OMSetRenderTargets(1, &g_pd3dRenderTarget, NULL);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            }
        }
    }
}

static void RenderImGui_DX12(IDXGISwapChain* pSwapChainPlain, ID3D12CommandQueue* commandQueue, ID3D12Device* device)
{
    bool drawMenu = false;
    IDXGISwapChain3* pSwapChain = nullptr;

    do
    {
        if (pSwapChainPlain->QueryInterface(IID_PPV_ARGS(&pSwapChain)) != S_OK || pSwapChain == nullptr)
            return;

        if (!MenuOverlayBase::IsInited())
            break;

        // Draw only when menu activated
        // if (!MenuOverlayBase::IsVisible())
        //    break;

        if (!_dx12Device)
            break;

        drawMenu = true;

    } while (false);

    if (!drawMenu)
    {
        MenuOverlayBase::HideMenu();
        auto releaseResult = pSwapChain->Release();
        return;
    }

    LOG_FUNC();

    ImGuiIO& io = ImGui::GetIO();
    (void) io;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;

    // Generate ImGui resources
    if (!io.BackendRendererUserData)
    {
        LOG_DEBUG("ImGui::GetIO().BackendRendererUserData == nullptr");

        HRESULT result;

        {
            D3D12_DESCRIPTOR_HEAP_DESC desc = {};
            desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            desc.NumDescriptors = NUM_BACK_BUFFERS;
            desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            desc.NodeMask = 1;

            {
                ScopedSkipHeapCapture skipHeapCapture {};
                result = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&g_pd3dRtvDescHeap));
            }

            if (result != S_OK)
            {
                LOG_ERROR("CreateDescriptorHeap(g_pd3dRtvDescHeap): {0:X}", (unsigned long) result);
                MenuOverlayBase::HideMenu();
                CleanupRenderTargetDx12(true);
                pSwapChain->Release();
                return;
            }

            SIZE_T rtvDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = g_pd3dRtvDescHeap->GetCPUDescriptorHandleForHeapStart();

            for (UINT i = 0; i < NUM_BACK_BUFFERS; ++i)
            {
                g_mainRenderTargetDescriptor[i] = rtvHandle;
                rtvHandle.ptr += rtvDescriptorSize;
            }
        }

        {
            D3D12_DESCRIPTOR_HEAP_DESC desc = {};
            desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            desc.NumDescriptors = SRV_HEAP_SIZE;
            desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

            {
                ScopedSkipHeapCapture skipHeapCapture {};
                result = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&g_pd3dSrvDescHeap));
            }

            if (result != S_OK)
            {
                LOG_ERROR("CreateDescriptorHeap(g_pd3dSrvDescHeap): {0:X}", (unsigned long) result);
                MenuOverlayBase::HideMenu();
                CleanupRenderTargetDx12(true);
                pSwapChain->Release();
                return;
            }

            g_pd3dSrvDescHeapAlloc.Create(device, g_pd3dSrvDescHeap);
        }

        for (UINT i = 0; i < NUM_BACK_BUFFERS; ++i)
        {
            result =
                device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_commandAllocators[i]));

            if (result != S_OK)
            {
                LOG_ERROR("CreateCommandAllocator[{0}]: {1:X}", i, (unsigned long) result);
                MenuOverlayBase::HideMenu();
                CleanupRenderTargetDx12(true);
                pSwapChain->Release();
                return;
            }
        }

        result = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_commandAllocators[0], NULL,
                                           IID_PPV_ARGS(&g_pd3dCommandList));
        if (result != S_OK)
        {
            LOG_ERROR("CreateCommandList: {0:X}", (unsigned long) result);
            MenuOverlayBase::HideMenu();
            CleanupRenderTargetDx12(true);
            pSwapChain->Release();
            return;
        }

        result = g_pd3dCommandList->Close();
        if (result != S_OK)
        {
            LOG_ERROR("g_pd3dCommandList->Close: {0:X}", (unsigned long) result);
            MenuOverlayBase::HideMenu();
            CleanupRenderTargetDx12(false);
            pSwapChain->Release();
            return;
        }

        DXGI_SWAP_CHAIN_DESC scDesc;
        pSwapChain->GetDesc(&scDesc);

        ImGui_ImplDX12_InitInfo initInfo {};
        initInfo.Device = device;
        initInfo.CommandQueue = commandQueue;
        initInfo.NumFramesInFlight = NUM_BACK_BUFFERS;
        initInfo.RTVFormat = scDesc.BufferDesc.Format;
        initInfo.DSVFormat = DXGI_FORMAT_UNKNOWN;
        initInfo.SrvDescriptorHeap = g_pd3dSrvDescHeap;
        initInfo.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* out_cpu_handle,
                                           D3D12_GPU_DESCRIPTOR_HANDLE* out_gpu_handle)
        { return g_pd3dSrvDescHeapAlloc.Alloc(out_cpu_handle, out_gpu_handle); };
        initInfo.SrvDescriptorFreeFn =
            [](ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle, D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle)
        { return g_pd3dSrvDescHeapAlloc.Free(cpu_handle, gpu_handle); };

        if (!ImGui_ImplDX12_Init(&initInfo))
            CleanupRenderTargetDx12(true);

        pSwapChain->Release();
        return;
    }

    if (_isInited)
    {
        // Generate render targets
        if (!g_mainRenderTargetResource[0])
        {
            CreateRenderTargetDx12(device, pSwapChain);
            pSwapChain->Release();
            return;
        }

        // If everything is ready render the frame
        if (ImGui::GetCurrentContext() && g_mainRenderTargetResource[0])
        {
            _showRenderImGuiDebugOnce = true;

            ImGui_ImplDX12_NewFrame();

            const auto targetDesc = g_mainRenderTargetResource[0]->GetDesc();
            if (MenuOverlayBase::RenderMenu(
                    { static_cast<float>(targetDesc.Width), static_cast<float>(targetDesc.Height) }))
            {
                ImGui::Render();

                UINT backBufferIdx = pSwapChain->GetCurrentBackBufferIndex();
                if (backBufferIdx >= NUM_BACK_BUFFERS || !g_mainRenderTargetResource[backBufferIdx] ||
                    !g_commandAllocators[backBufferIdx])
                {
                    pSwapChain->Release();
                    return;
                }
                ID3D12CommandAllocator* commandAllocator = g_commandAllocators[backBufferIdx];

                auto result = commandAllocator->Reset();
                if (result != S_OK)
                {
                    LOG_ERROR("commandAllocator->Reset: {0:X}", (unsigned long) result);
                    CleanupRenderTargetDx12(false);
                    pSwapChain->Release();
                    return;
                }

                D3D12_RESOURCE_BARRIER barrier = {};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                barrier.Transition.pResource = g_mainRenderTargetResource[backBufferIdx];
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;

                result = g_pd3dCommandList->Reset(commandAllocator, nullptr);
                if (result != S_OK)
                {
                    LOG_ERROR("g_pd3dCommandList->Reset: {0:X}", (unsigned long) result);
                    pSwapChain->Release();
                    return;
                }

                g_pd3dCommandList->ResourceBarrier(1, &barrier);
                g_pd3dCommandList->OMSetRenderTargets(1, &g_mainRenderTargetDescriptor[backBufferIdx], FALSE, NULL);
                g_pd3dCommandList->SetDescriptorHeaps(1, &g_pd3dSrvDescHeap);

                ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_pd3dCommandList);

                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                g_pd3dCommandList->ResourceBarrier(1, &barrier);

                result = g_pd3dCommandList->Close();
                if (result != S_OK)
                {
                    LOG_ERROR("g_pd3dCommandList->Close: {0:X}", (unsigned long) result);
                    CleanupRenderTargetDx12(true);
                    pSwapChain->Release();
                    return;
                }

                ID3D12CommandList* ppCommandLists[] = { g_pd3dCommandList };
                commandQueue->ExecuteCommandLists(1, ppCommandLists);
            }
        }
        else
        {
            if (_showRenderImGuiDebugOnce)
                LOG_INFO("!(ImGui::GetCurrentContext() && g_mainRenderTargetResource[0])");

            MenuOverlayBase::HideMenu();
            _showRenderImGuiDebugOnce = false;
        }
    }

    pSwapChain->Release();
}

ID3D12GraphicsCommandList* MenuOverlayDx::MenuCommandList() { return g_pd3dCommandList; }

void MenuOverlayDx::CleanupRenderTarget(bool clearQueue, HWND hWnd, IDXGISwapChain* swapchain, bool releaseOwnedFg)
{
    // A native/third-party callback within overlay work must not take the
    // same gate again or retire the state the outer call is still using.
    if (g_insideOverlay)
        return;

    LOG_FUNC();
    auto fg = State::Instance().currentFG;
    // Provider ownership is independent of the overlay: the menu can be disabled or target another window.
    const bool ownsFg = hWnd == nullptr || (fg != nullptr && fg->Hwnd() == hWnd);
    if (releaseOwnedFg && ownsFg && fg != nullptr && fg->FrameGenerationContext() != nullptr && fg->IsActive())
    {
        State::Instance().fgChanged = true;
        fg->UpdateTarget();
        fg->Deactivate();
    }

    std::scoped_lock lock(g_overlayMutex);
    OverlayCallScope overlayCall;

    // Only an explicit global request or the menu's own window can retire its render targets.
    if (hWnd != nullptr && (g_overlayWindow != hWnd || swapchain == nullptr || !MatchesOverlaySwapchain(swapchain)))
        return;

    if (g_abandonedOverlayFence != nullptr || g_abandonedOverlayFenceFailed)
    {
        // The wrapper can dispose now, so its addresses can be reused. Keep
        // only the device, queue and resources behind the retirement fence.
        g_overlaySwapchain = nullptr;
        g_overlaySwapchainIdentity = nullptr;
        ReleaseAbandonedOverlay();
        return;
    }

    if (_dx11Device)
        CleanupRenderTargetDx11(false);
    else
        CleanupRenderTargetDx12(clearQueue);
}

void MenuOverlayDx::Present(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                            const DXGI_PRESENT_PARAMETERS* pPresentParameters, IUnknown* pDevice, HWND hWnd, bool isUWP)
{
    if (g_insideOverlay)
        return;

    if (!Config::Instance()->OverlayMenu.value_or_default())
    {
        MenuOverlayBase::Present();
        return;
    }

    LOG_DEBUG("");

    if (pDevice == nullptr || pSwapChain == nullptr || hWnd == nullptr || State::Instance().isShuttingDown)
        return;

    // Serialize admission, renderer state and the last possible submission.
    // Other swapchain presents may skip the overlay instead of waiting.
    std::unique_lock lock(g_overlayMutex, std::try_to_lock);
    if (!lock.owns_lock())
        return;
    OverlayCallScope overlayCall;

    Microsoft::WRL::ComPtr<ID3D12CommandQueue> commandQueue;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D12Device> device12;

    const bool isDx11 = pDevice->QueryInterface(IID_PPV_ARGS(device.GetAddressOf())) == S_OK && device;
    if (!isDx11)
    {
        commandQueue = ResolveOverlayQueue(pDevice);
        if (!commandQueue || commandQueue->GetDevice(IID_PPV_ARGS(device12.GetAddressOf())) != S_OK || !device12)
            return;
    }

    if (_isInited)
    {
        const bool sameApiBinding =
            isDx11 == _dx11Device && (isDx11 || (SameComObject(commandQueue.Get(), g_pd3dCommandQueue) &&
                                                 SameComObject(device12.Get(), g_pd3dDeviceParam)));
        const bool matches = g_overlayWindow == hWnd && sameApiBinding && MatchesOverlaySwapchain(pSwapChain);
        // The fence covers previously submitted overlay work. Never enqueue
        // another draw on an owner already scheduled for retirement.
        if (matches ? (g_abandonedOverlayFence != nullptr || g_abandonedOverlayFenceFailed)
                    : (!IsWindow(hWnd) || !ReleaseAbandonedOverlay()))
            return;
    }

    if (!_isInited)
    {
        const auto identity = OverlayIdentity(pSwapChain);
        if (!identity)
            return;

        if (!MenuOverlayBase::IsInited() || MenuOverlayBase::Handle() != hWnd)
        {
            if (MenuOverlayBase::IsInited())
                MenuOverlayBase::Shutdown();
            MenuOverlayBase::Init(hWnd, isUWP);
        }

        g_overlayWindow = hWnd;
        g_overlaySwapchain = pSwapChain;
        g_overlaySwapchainIdentity = identity.Get();
        _dx11Device = isDx11;
        _dx12Device = !isDx11;
        _isInited = true;
        if (isDx11)
        {
            g_pd3dDevice = device.Get();
            CreateRenderTargetDx11(pSwapChain);
            MenuOverlayBase::Dx11Ready();
        }
        else
        {
            g_pd3dCommandQueue = commandQueue.Detach();
            g_pd3dDeviceParam = device12.Detach();
            MenuOverlayBase::Dx12Ready();
        }
    }

    {
        ScopedSkipHeapCapture skipHeapCapture {};

        // Render menu
        if (isDx11)
            RenderImGui_DX11(pSwapChain);
        else
            RenderImGui_DX12(pSwapChain, g_pd3dCommandQueue, g_pd3dDeviceParam);
    }
}

void MenuOverlayDx::ApplyThemeStyle() { MenuOverlayBase::ApplyThemeStyle(); }
