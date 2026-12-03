#include "pch.h"
#include "DlssNr_Dx12_State.h"
#include <bit>

#ifdef OPTISCALER_PRIVATE_LIGHTING_PROTOTYPE
bool DlssNr_Dx12::State::LightingFormatSupported(ID3D12Device* device, DXGI_FORMAT wanted)
{
    if (!device || (wanted != DXGI_FORMAT_R16G16B16A16_FLOAT && wanted != DXGI_FORMAT_R32G32B32A32_FLOAT))
        return false;
    if (lighting.supportDevice.Get() != device)
    {
        lighting.supportDevice =
            device; // Retain identity; a recycled raw address must not reuse another device's result.
        lighting.formatSupport = {};
    }
    auto& cached = lighting.formatSupport[wanted == DXGI_FORMAT_R16G16B16A16_FLOAT ? 0 : 1];
    if (cached.has_value())
        return *cached;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support { wanted };
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))))
        return false; // A failed query remains retryable.
    cached = (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) &&
             (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
    return *cached;
}

bool DlssNr_Dx12::State::ProcessLighting(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* target,
                                         ID3D12Resource* source, ID3D12Resource* depth, ID3D12Resource* motion,
                                         const DlssNrFrameInfo& frame, const DlssNr::GuideRegions& guides,
                                         const DlssNrConstants& resolve, bool route, bool reset)
{
    const auto& cfg = *Config::Instance();
    wchar_t disabled[2] {};
    if (GetEnvironmentVariableW(L"OPTISCALER_NR_LIGHTING", disabled, 2) == 1 && disabled[0] == L'0')
        return false;
    const auto desc = target->GetDesc();
    const bool phase = frame.JitterOffsetsValid && std::isfinite(frame.JitterX) && std::isfinite(frame.JitterY);
    const bool validGuides = phase && frame.MotionScaleValid && std::isfinite(frame.MvScaleX) &&
                             std::isfinite(frame.MvScaleY) && frame.MvScaleX != 0 && frame.MvScaleY != 0 &&
                             guides.depth.valid() && guides.motion.valid();
    if (!DlssNr::LightingSupported({ route && !resolve.CompareMode && !resolve.DebugView && resolve.ApplyModel &&
                                         !resolve.ShowSkinMask &&
                                         desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                                         desc.DepthOrArraySize == 1 && desc.SampleDesc.Count == 1,
                                     true, validGuides, frame.RenderSubrectWidth, frame.RenderSubrectHeight,
                                     resolve.Width, resolve.Height, frame.FrameTimeMs, frame.PreExposure }) ||
        !LightingFormatSupported(device, desc.Format))
        return false;
    auto identity = resolve;
    identity.PreExposure = identity.ResidualScale = 1; // Scene normalization handles per-frame pre-exposure.
    const auto model = Dx12PassSettings(cfg, 0);
    const std::array<uint32_t, 24> shape { resolve.Width,
                                           resolve.Height,
                                           static_cast<uint32_t>(desc.Format),
                                           guides.depth.width,
                                           guides.depth.height,
                                           guides.depth.x,
                                           guides.depth.y,
                                           guides.motion.width,
                                           guides.motion.height,
                                           guides.motion.x,
                                           guides.motion.y,
                                           frame.RenderSubrectWidth,
                                           frame.RenderSubrectHeight,
                                           std::bit_cast<uint32_t>(frame.MvScaleX),
                                           std::bit_cast<uint32_t>(frame.MvScaleY),
                                           static_cast<uint32_t>(frame.DepthInverted),
                                           static_cast<uint32_t>(frame.MotionVectorsJittered),
                                           nr.workWidth,
                                           nr.workHeight,
                                           static_cast<uint32_t>(source->GetDesc().Format),
                                           static_cast<uint32_t>(depth->GetDesc().Format),
                                           static_cast<uint32_t>(motion->GetDesc().Format),
                                           cfg.DlssNrWhitePointSource.value_or_default(),
                                           static_cast<uint32_t>(frame.ResolvedPostSrColor) };
    if (reset || !lighting.valid || shape != lighting.shape || !(identity == lighting.identity) ||
        !(model == lighting.model))
    {
        lighting.history.DropLatest();
        if (++lighting.epoch == 0)
            ++lighting.epoch;
        lighting.shape = shape;
        lighting.identity = identity;
        lighting.model = model;
        lighting.valid = true;
    }
    DlssNr::LightingHistoryDx12::Frame* slot = nullptr;
    DlssNrLightingConstants extract {}, apply {};
    uint32_t extractSlot = UINT32_MAX, applySlot = UINT32_MAX;
    try
    {
        if (!shader.LightingReady())
            return false;
        // Retire discarded observations, but never close live/replayable recordings to obtain a slot.
        (void) lighting.history.Idle();
        slot = lighting.history.Acquire(device, cmd,
                                        { lighting.epoch, frame.SourceSequence ? frame.SourceSequence : sourceSequence,
                                          resolve.Width, resolve.Height });
        if (!slot)
            return false;
        slot->jitterValid = phase;
        slot->jittered = frame.MotionVectorsJittered;
        slot->jitterX = frame.JitterX / frame.RenderSubrectWidth;
        slot->jitterY = frame.JitterY / frame.RenderSubrectHeight;
        extract.Width = resolve.Width;
        extract.Height = resolve.Height;
        extract.GridWidth = slot->gridWidth;
        extract.GridHeight = slot->gridHeight;
        extract.DepthWidth = guides.depth.width;
        extract.DepthHeight = guides.depth.height;
        extract.DepthBaseX = guides.depth.x;
        extract.DepthBaseY = guides.depth.y;
        extract.MotionWidth = guides.motion.width;
        extract.MotionHeight = guides.motion.height;
        extract.MotionBaseX = guides.motion.x;
        extract.MotionBaseY = guides.motion.y;
        extract.RenderWidth = frame.RenderSubrectWidth;
        extract.RenderHeight = frame.RenderSubrectHeight;
        extract.OutputHalf = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        // Incoming raw NGX scales decode render pixels, not necessarily guide pixels.
        extract.MvScaleX = frame.MvScaleX * (float(guides.motion.width) / frame.RenderSubrectWidth);
        extract.MvScaleY = frame.MvScaleY * (float(guides.motion.height) / frame.RenderSubrectHeight);
        extract.GuideOffsetX = slot->jitterX;
        extract.GuideOffsetY = slot->jitterY;
        if (frame.MotionVectorsJittered && slot->predecessor)
        {
            extract.CancelJitterX = slot->predecessor->jitterX - slot->jitterX;
            extract.CancelJitterY = slot->predecessor->jitterY - slot->jitterY;
        }
        extract.PreExposure = frame.PreExposure;
        extract.HistoryWeight = std::exp(-frame.FrameTimeMs / 100.0f);
        extract.MaxStops = .1f;
        extract.SourceFull = .02f;
        extract.SourceZero = .06f;
        extract.LowSignal = .005f;
        extract.DepthTolerance = .02f;
        extract.Epsilon = 1.0f / 512;
        extract.ResolvedSource = frame.ResolvedPostSrColor;
        extract.SourceDistribution = slot->sourceDistribution;
        apply = extract;
        apply.Mode = 1;
        // Freeze descriptors/CBVs for both passes before any new GPU instruction.
        if (!shader.DispatchLighting(cmd, extract, target, source, depth, motion, slot->incoming.Get(),
                                     slot->payload.Get(), &extractSlot, true) ||
            !shader.DispatchLighting(cmd, apply, source, source, depth, motion, slot->payload.Get(), target, &applySlot,
                                     true))
            return false;
    }
    catch (...)
    {
        return false; // All optional allocation/setup occurs before private GPU recording.
    }
    slot->RecordInput(cmd);
    Barrier(cmd, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bool targetReadable = true, payloadReadable = false, succeeded = false;
    try
    {
        if (shader.DispatchLighting(cmd, extract, target, source, depth, motion, slot->incoming.Get(),
                                    slot->payload.Get(), &extractSlot))
        {
            Barrier(cmd, slot->payload.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            payloadReadable = true;
            Barrier(cmd, target, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            targetReadable = false;
            succeeded = shader.DispatchLighting(cmd, apply, source, source, depth, motion, slot->payload.Get(), target,
                                                &applySlot);
        }
    }
    catch (...)
    { /* Existing NR remains valid; restore only transitions actually recorded. */
    }
    if (targetReadable)
        Barrier(cmd, target, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (succeeded)
    {
        slot->RecordReadback(cmd);
        lighting.history.Publish(slot);
        if (++lighting.encoded == 1 || (lighting.encoded <= 1024 && lighting.encoded % 128 == 0))
            LOG_INFO("NR private lighting prototype: encoded {} native {}x{}, admitted {} unavailable {} exhausted {} "
                     "(lighting only; no steady-exposure change)",
                     lighting.encoded, resolve.Width, resolve.Height, lighting.history.admitted,
                     lighting.history.unavailable, lighting.history.exhausted);
    }
    else
        slot->RestoreWithoutReadback(cmd, payloadReadable);
    return succeeded;
}
#endif
