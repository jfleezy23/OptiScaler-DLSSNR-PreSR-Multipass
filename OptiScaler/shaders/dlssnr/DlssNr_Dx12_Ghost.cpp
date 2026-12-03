#include "pch.h"
#include "DlssNr_Dx12_State.h"
#include <dlssnr/DlssNr_SuperiorGhostPolicy.h>
#include <bit>

void DlssNr_Dx12::State::Enlarger::Ghost::Surface::To(ID3D12GraphicsCommandList* cmd, D3D12_RESOURCE_STATES wanted)
{
    if (state == wanted)
    {
        if (wanted == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        {
            D3D12_RESOURCE_BARRIER barrier {};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = resource.Get();
            cmd->ResourceBarrier(1, &barrier);
        }
        return;
    }
    D3D12_RESOURCE_BARRIER barrier {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = { resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, wanted };
    cmd->ResourceBarrier(1, &barrier);
    state = wanted;
}

ID3D12Resource* DlssNr_Dx12::State::Enlarger::Ghost::Surface::Read(ID3D12GraphicsCommandList* cmd)
{
    To(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return resource.Get();
}

ID3D12Resource* DlssNr_Dx12::State::PrepareSuperiorGhost(ID3D12GraphicsCommandList* cmd, ID3D12Device* device,
                                                         Enlarger& g, ID3D12Resource* depth, ID3D12Resource* motion,
                                                         const DlssNrFrameInfo& frame, const DlssNrConstants& guides,
                                                         bool reset)
{
    using H = Enlarger::Ghost;
    namespace P = DlssNr::SuperiorGhost;
    // Idle alone also admits a closed recording that was never executed. Rebuild speculative
    // resources after discard/replay; the caller proved all old borrowers idle before entering.
    if (g.ghosts && g.ghosts->recorded && (!g.ghosts->singleExecution() || !g.ghosts->closedExecution()))
        g.ghosts.reset();
    if (!g.ghosts)
        g.ghosts = std::make_unique<H>();
    auto& h = *g.ghosts;
    h.prepared = false;
    if (!h.supportChecked)
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support { DXGI_FORMAT_R32G32_UINT };
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))))
        {
            h.initialized = false;
            return nullptr;
        }
        h.supported = (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0 &&
                      (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
        h.supportChecked = true;
    }
    if (!h.supported)
        return nullptr;
    const std::array<uint32_t, 18> shape { guides.GuideWidth,
                                           guides.GuideHeight,
                                           guides.DebugView,
                                           guides.CompareMode,
                                           std::bit_cast<uint32_t>(guides.TransferStrength),
                                           std::bit_cast<uint32_t>(guides.ColourStrength),
                                           guides.CompareSwap,
                                           guides.Transfer,
                                           frame.RenderSubrectWidth,
                                           frame.RenderSubrectHeight,
                                           frame.OutputWidth,
                                           frame.OutputHeight,
                                           uint32_t(frame.MotionVectorsJittered),
                                           std::bit_cast<uint32_t>(frame.MvScaleX),
                                           std::bit_cast<uint32_t>(frame.MvScaleY),
                                           uint32_t(depth->GetDesc().Format),
                                           uint32_t(motion->GetDesc().Format),
                                           uint32_t(frame.DepthInverted) };
    const auto source = frame.SourceSequence ? frame.SourceSequence : sourceSequence;
    const bool previous = P::Consecutive(h.initialized && h.shape == shape, h.source, source, reset, false);
    h.initialized = false; // A partially recorded frame must never become a history source.
    h.next = previous ? h.index ^ 1u : 0u;
    h.shape = shape;
    static const DXGI_FORMAT formats[H::Count] = {
        DXGI_FORMAT_R32_FLOAT,          DXGI_FORMAT_R32G32_FLOAT,       DXGI_FORMAT_R32_UINT,
        DXGI_FORMAT_R16_FLOAT,          DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16_FLOAT,
        DXGI_FORMAT_R32G32_UINT,        DXGI_FORMAT_R32G32_UINT,        DXGI_FORMAT_R16G16B16A16_FLOAT,
        DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT,
        DXGI_FORMAT_R32G32_FLOAT,       DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT
    };
    for (unsigned i = 0; i < H::Count; ++i)
    {
        const bool full = i == H::Depth || i == H::Motion || i == H::Bias || i == H::Feather || i == H::Decoded;
        auto& surface = h.surfaces[i];
        if (!surface.resource)
            surface.resource.Attach(
                CreateScratch(device, formats[i], full ? g.w : (g.w + 3) / 4, full ? g.h : (g.h + 3) / 4));
        if (!surface.resource)
            return nullptr;
    }
    auto read = [&](unsigned i) { return h.surfaces[i].Read(cmd); };
    auto dispatch =
        [&](const DlssNrConstants& c, std::array<ID3D12Resource*, 5> inputs, unsigned target, unsigned keep = UINT_MAX)
    {
        auto& output = h.surfaces[target];
        output.To(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (keep < H::Count)
            h.surfaces[keep].To(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const bool ok =
            shader.DispatchPass(cmd, c, inputs[0], inputs[1], inputs[2], inputs[3], inputs[4], output.resource.Get(),
                                keep < H::Count ? h.surfaces[keep].resource.Get() : nullptr);
        if (ok)
        {
            output.To(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (keep < H::Count)
                h.surfaces[keep].To(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        return ok;
    };
    h.singleExecution = g.lifetime.SingleSubmissionCompletionProbe(cmd);
    h.closedExecution = g.lifetime.StableCompletionProbe(cmd);
    h.recorded = h.recording = true;
    auto c = guides;
    c.Mode = P::Guides;
    if (!dispatch(c, { depth, motion }, H::Depth, H::Motion))
        return nullptr;
    float precision = 0;
    switch (depth->GetDesc().Format)
    {
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
        precision = 1.f / 65535;
        break;
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
        precision = 1.f / 16777215;
        break;
    default:
        break;
    }
    h.depthPrecision = precision;
    c = {};
    P::FieldConstants(c, g.w, g.h, g.depthInverted, previous, precision);
    c.Mode = P::Clear;
    if (!dispatch(c, { read(H::Depth) }, H::Reconstructed))
        return nullptr;
    const unsigned oldState = H::State0 + (previous ? h.index : 1u);
    const unsigned nextState = H::State0 + h.next;
    c.Mode = P::Scatter;
    if (!dispatch(c, { read(H::Depth), read(H::Motion), read(oldState) }, H::Reconstructed, nextState))
        return nullptr;
    c.Mode = P::Age;
    if (!dispatch(c, { read(H::Depth), read(H::Motion), read(oldState), read(H::Reconstructed) }, H::Field, nextState))
        return nullptr;
    c.Mode = P::Reference;
    if (!dispatch(c,
                  { read(nextState), read(H::Raw0 + (previous ? h.index : 1u)),
                    read(H::Reference0 + (previous ? h.index : 1u)), g.input.Get(), read(H::Field) },
                  H::Raw0 + h.next, H::Reference0 + h.next))
        return nullptr;
    c.Mode = P::Dilate;
    if (!dispatch(c, { read(nextState), read(H::Reference0 + h.next) }, H::Field, H::Expanded))
        return nullptr;
    c = {};
    c.Mode = P::Bias;
    c.Width = g.w;
    c.Height = g.h;
    c.WhitePoint = 1;
    if (!dispatch(c, { read(H::Field), read(H::Depth) }, H::Bias))
        return nullptr;
    h.prepared = true;
    h.admitted += previous;
    return h.surfaces[H::Bias].resource.Get();
}

bool DlssNr_Dx12::State::DecodeSuperiorGhost(ID3D12GraphicsCommandList* cmd, Enlarger& g, const DlssNrFrameInfo& frame)
{
    using H = Enlarger::Ghost;
    namespace P = DlssNr::SuperiorGhost;
    auto& h = *g.ghosts;
    if (!h.prepared)
        return false;
    h.prepared = false;
    auto read = [&](unsigned i) { return h.surfaces[i].Read(cmd); };
    DlssNrConstants c {};
    c.Mode = P::Decode;
    c.Width = g.w;
    c.Height = g.h;
    c.Passthrough = g.depthInverted;
    auto& decoded = h.surfaces[H::Decoded];
    decoded.To(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!shader.DispatchPass(cmd, c, g.output.Get(), read(H::Expanded), g.input.Get(), read(H::Depth), read(H::Field),
                             decoded.resource.Get(), nullptr))
        return false;
    decoded.To(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // Use the portable out-of-place feather. No typed RGBA16 UAV load requirement.
    c = {};
    c.Mode = P::Rings;
    c.Width = (g.w + 3) / 4;
    c.Height = (g.h + 3) / 4;
    c.DebugView = g.depthInverted;
    c.MaxRatio = h.depthPrecision;
    auto& rings = h.surfaces[H::Rings];
    rings.To(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!shader.DispatchPass(cmd, c, decoded.resource.Get(), nullptr, nullptr, read(H::Depth), nullptr,
                             rings.resource.Get(), nullptr))
        return false;
    c.Mode = P::Feather;
    c.Width = g.w;
    c.Height = g.h;
    c.ColourStrength = .05f;
    auto& output = h.surfaces[H::Feather];
    output.To(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!shader.DispatchPass(cmd, c, decoded.resource.Get(), rings.Read(cmd), g.input.Get(), read(H::Depth), nullptr,
                             output.resource.Get(), nullptr))
        return false;
    output.To(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    h.index = h.next;
    h.source = frame.SourceSequence ? frame.SourceSequence : sourceSequence;
    h.initialized = true;
    if (++h.encoded == 1 || h.encoded % 256 == 0)
        LOG_INFO("NR Superior ghost rejection: {} encoded, {} with consecutive completed history; K only", h.encoded,
                 h.admitted);
    return true;
}

void DlssNr_Dx12::State::FinishSuperiorGhost(ID3D12GraphicsCommandList* cmd)
{
    if (!enlarger || !enlarger->ghosts || !enlarger->ghosts->recording)
        return;
    auto& h = *enlarger->ghosts;
    for (auto& surface : h.surfaces)
        if (surface.resource)
            surface.To(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    h.recording = false;
}
