#pragma once

#include <d3d12.h>

namespace DlssNr
{
// NR consumes only mip 0, including plane 0 of depth/stencil resources. Other mips belong to the game.
inline void TransitionGuideMip0(ID3D12GraphicsCommandList* commands, ID3D12Resource* resource,
                                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    if (!resource || before == after)
        return;
    D3D12_RESOURCE_BARRIER barrier {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = { resource, 0, before, after };
    commands->ResourceBarrier(1, &barrier);
}

// The clone has the source's base-mip shape. Depth/stencil copies require a null box,
// even when an explicit box would describe that same whole rectangle.
inline void CopyGuideMip0(ID3D12GraphicsCommandList* commands, ID3D12Resource* destination, ID3D12Resource* source)
{
    D3D12_TEXTURE_COPY_LOCATION src {};
    src.pResource = source;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION dst {};
    dst.pResource = destination;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    commands->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}
} // namespace DlssNr
