#pragma once

#include "menu_dx_base.h"
#include <d3d12.h>
#include <dlssnr/DlssNr_GpuLifetime.h>

class Menu_Dx12 : public MenuDxBase
{
  private:
    bool _dx12Init = false;
    ID3D12Device* _device = nullptr;
    DXGI_FORMAT _format = DXGI_FORMAT_UNKNOWN;

    // Old resources
    ID3D12Resource* _renderTargetResource[2] = { nullptr, nullptr };
    ID3D12DescriptorHeap* _rtvDescHeap = nullptr;
    ID3D12DescriptorHeap* _srvDescHeap = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE _renderTargetDescriptor[2] = {};

    bool CreateRenderTarget(const D3D12_RESOURCE_DESC& InDesc);

  public:
    // Shared legacy backend: retirement requires both GPU completion and the
    // application's recording being reset/discarded (it may otherwise be replayed).
    static DlssNr::GpuLifetime& Lifetime();
    static bool RecordGpuUse(ID3D12GraphicsCommandList* commands) noexcept;
    static DlssNr::GpuSubmission BeginGpuSubmission(UINT count, ID3D12CommandList* const* lists) noexcept;
    static void ResetGpuRecording(ID3D12CommandList* commands) noexcept;
    static bool GpuIdle() noexcept;
    bool Fits(ID3D12Device* device, DXGI_FORMAT format) const;
    bool Render(ID3D12GraphicsCommandList* pCmdList, ID3D12Resource* outTexture);

    Menu_Dx12(HWND handle, ID3D12Device* pDevice);

    ~Menu_Dx12();
};
