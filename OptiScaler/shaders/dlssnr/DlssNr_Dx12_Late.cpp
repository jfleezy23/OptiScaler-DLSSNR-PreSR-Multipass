#include "pch.h"
#include "DlssNr_Dx12_State.h"

auto DlssNr_Dx12::State::LateContext::Say(const char* message) -> void
{
    if (status != message)
    {
        status = message;
        LOG_INFO("DLSS-NR finished picture: {}", message);
    }
}

auto DlssNr_Dx12::State::LateContext::Finished(Slot& slot) -> bool
{
    // A completed producer can still replay its writes into these textures.
    // Recycling requires reset/destruction and every execution's fence. A trusted
    // handoff has a separate consumption predicate, never a weaker reuse predicate.
    return !slot.quarantined && !slot.pendingSubmissions && slot.producerLifetime.Idle() &&
           (!slot.fence ||
            (slot.fence->GetCompletedValue() != UINT64_MAX && slot.fence->GetCompletedValue() >= slot.done));
}

auto DlssNr_Dx12::State::LateContext::ReadyForHandoff(Slot& slot, ID3D12CommandQueue* queue) -> bool
{
    if (faulted || slot.quarantined || slot.pendingSubmissions)
        return false;
    if (Finished(slot))
        return true;
    // The producer writes precede our reads on the game queue. A later foreign
    // replay must wait on the committed consumer fence before writing these clones.
    return slot.submitted && queue && slot.producerQueue.Get() == queue && slot.producerLifetime.OrderedOn(queue) &&
           (!slot.consumerReady ||
            (slot.fence->GetCompletedValue() != UINT64_MAX && slot.fence->GetCompletedValue() >= slot.consumerReady));
}

auto DlssNr_Dx12::State::LateContext::Cancel() -> void
{
    pendingDx11Frame = 0;
    dx11Swapchain = nullptr;
    // Submitted copies may still be in flight; their fences still protect reuse.
    for (auto& slot : slots)
    {
        if (slot.submitted)
            slot.pending = false;
        else if (slot.pending)
            slot.frame.OutputWidth = 0; // Invalidate presentation, retaining unsubmitted recording ownership.
        // NR always resets these owned lists before recording another picture. Once cancelled,
        // they cannot be replayed. Keep submitted fences, but do not pin later model generations
        // to dormant presentation lists. The game's producer recording remains untouched.
        if (slot.commands)
            owner.FinishedPictureResetCommandList(slot.commands.Get());
    }
    reset = true;
}

auto DlssNr_Dx12::State::LateContext::DiscardUnsubmitted(Slot& slot) -> void
{
    if (slot.pending && !slot.submitted && !slot.quarantined && !slot.pendingSubmissions &&
        slot.producerLifetime.Idle())
    {
        // Reset or destruction discarded the capture without promising a GPU signal.
        slot.pending = false;
        slot.done = slot.ready - 1;
        slot.producer = nullptr;
        reset = true;
    }
}

auto DlssNr_Dx12::State::LateContext::Presentation(IDXGISwapChain* chain, bool paused) -> bool
{
    if (!chain || (paused && presentationChain != chain))
        return false; // Only a previously accepted application handoff may suspend this owner.
    if (!paused && chain == presentationChain && !presentationPaused)
        return true;
    if (!paused && !presentationChain)
    {
        presentationChain = chain;
        return true; // Initial accepted handoff has no suspended history to invalidate.
    }
    if (!paused)
        presentationChain = chain;
    presentationPaused = paused;
    Cancel(); // Retire eligibility, not resources/allocators or fence-protected storage.
    heldValid = false;
    heldSlot = nullptr;
    heldSlotSerial = 0;
    for (auto& slot : slots)
        slot.responseValid = slot.cleanSceneValid = false;
    owner.nr.reset = true;
    // Evaluate may continue while minimized. Discard those captures at the first restored boundary too.
    Say(paused ? "Finished-picture NR paused while the game window is inactive or minimized."
               : "Waiting for fresh input after a presentation transition.");
    return false;
}

auto DlssNr_Dx12::State::LateContext::Clone(ComPtr<ID3D12Resource>& copy, ID3D12Resource* source, bool allowMultiMip)
    -> bool
{
    const auto want = source->GetDesc();
    if (want.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || want.SampleDesc.Count != 1 ||
        want.DepthOrArraySize != 1 || (!allowMultiMip && want.MipLevels != 1))
        return false;
    if (copy)
    {
        const auto have = copy->GetDesc();
        if (have.Width != want.Width || have.Height != want.Height ||
            have.Format != owner.TypedGuideFormat(want.Format))
            copy.Reset(); // caller checked the previous GPU fence
    }
    if (!copy)
        copy.Attach(owner.CreateGuideClone(device.Get(), source));
    return copy != nullptr;
}

auto DlssNr_Dx12::State::LateContext::Acquire(ID3D12GraphicsCommandList* cmd) -> Slot*
{
    if (faulted)
    {
        Say("The finished-picture queue failed. Restart the game to retry.");
        return nullptr;
    }
    if (!cmd)
    {
        Say("Waiting for the DirectX 12 bridge commands.");
        return nullptr;
    }
    ComPtr<ID3D12Device> currentDevice;
    if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&currentDevice))))
        return nullptr;
    if (device && device != currentDevice)
    {
        Say("The graphics device changed. Restart the game to use this option.");
        return nullptr;
    }
    device = currentDevice;
    tracking.store(true);
    // Only the lightweight submission hook is needed, including when FG is disabled.
    ResTrack_Dx12::HookLateNrQueue(device.Get());
    Slot* next = nullptr;
    for (auto& slot : slots)
    {
        DiscardUnsubmitted(slot);
        if (!slot.pending && Finished(slot))
        {
            slot.appPicture.Reset(); // Both producer replay ownership and the composition fence are retired.
            next = &slot;
            break;
        }
    }
    if (!next)
    {
        Say("Waiting for the previous picture to finish.");
        return nullptr;
    }
    auto& slot = *next;
    if (!Config::Instance()->DlssNrHdrTransfer.value_or_default())
    {
        // Acquire has verified this slot's fence; never release an in-flight reference.
        slot.cleanScene.Reset();
        slot.response[0].Reset();
        slot.response[1].Reset();
        slot.responseValid = slot.cleanSceneValid = false;
    }
    if (!slot.commands)
    {
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slot.fence))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr,
                                             IID_PPV_ARGS(&slot.commands))) ||
            FAILED(slot.commands->Close()))
        {
            slot.commands.Reset();
            slot.allocator.Reset();
            slot.fence.Reset();
            Say("Could not prepare the finished-picture option.");
            return nullptr;
        }
    }
    return next;
}

auto DlssNr_Dx12::State::LateContext::Arm(Slot& slot, ID3D12GraphicsCommandList* cmd) -> void
{
    owner.lifetime.Record(cmd);
    slot.producerLifetime.Record(cmd);
    slot.producer = cmd;
    ID3D12GraphicsCommandList* real = nullptr;
    if (Util::CheckForRealObject(__FUNCTION__, cmd, (IUnknown**) &real))
        slot.producer = real;
    slot.dx11Bridge = dx11Recording == cmd;
    slot.dx11Frame = 0;
    slot.dx11SubmissionFence.Reset();
    slot.dx11SubmissionValue = 0;
    slot.serial = ++serial;
    slot.ready = slot.done + 1;
    slot.done = slot.ready;
    slot.consumerQueue.Reset();
    slot.consumerReady = 0;
    slot.submitted = false;
    slot.pending = true;
}

auto DlssNr_Dx12::State::LateContext::Capture(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* params, bool rr)
    -> void
{
    if (!params)
        return;
    auto* depth = owner.GetResource(params, NVSDK_NGX_Parameter_Depth, "DLSSD.Depth");
    auto* motion = owner.GetResource(params, NVSDK_NGX_Parameter_MotionVectors, "DLSSD.MotionVectors");
    auto* output = owner.GetResource(params, NVSDK_NGX_Parameter_Output, "DLSSD.Output");
    if (!depth || !motion || !output)
    {
        Cancel();
        Say("Waiting for the game's depth and movement data.");
        return;
    }
    auto* next = Acquire(cmd);
    if (!next)
        return;
    auto& slot = *next;
    if (!Clone(slot.depth, depth, true) || !Clone(slot.motion, motion, true))
    {
        Say("The game's depth or movement data is not supported.");
        return;
    }
    slot.residualOnly = false;
    slot.responseValid = slot.cleanSceneValid = false;
    // Copy at the NGX seam, where guide states and lifetimes are defined. Keep typed,
    // shader-readable copies until both the producing queue and NR have finished.
    for (auto pair : { std::pair { depth, slot.depth.Get() }, std::pair { motion, slot.motion.Get() } })
    {
        DlssNr::TransitionGuideMip0(cmd, pair.first, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                    D3D12_RESOURCE_STATE_COPY_SOURCE);
        DlssNr::CopyGuideMip0(cmd, pair.second, pair.first);
        DlssNr::TransitionGuideMip0(cmd, pair.first, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        // The copy returns to COPY_DEST after the late dispatch.
    }
    slot.frame = {};
    auto& frame = slot.frame;
    unsigned flags = 0, gameReset = 0;
    params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags);
    params->Get(NVSDK_NGX_Parameter_Reset, &gameReset);
    frame.Reset = gameReset != 0;
    params->Get(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, &frame.FrameTimeMs);
    frame.DepthInverted = (flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
    frame.MotionVectorsLowResolution = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;
    frame.MotionVectorsJittered = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVJittered) != 0;
    const bool jitterXValid =
        params->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &frame.JitterX) == NVSDK_NGX_Result_Success;
    const bool jitterYValid =
        params->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &frame.JitterY) == NVSDK_NGX_Result_Success;
    frame.JitterOffsetsValid =
        jitterXValid && jitterYValid && std::isfinite(frame.JitterX) && std::isfinite(frame.JitterY);
    frame.RayReconstruction = rr;
    frame.OutputWidth = (unsigned) output->GetDesc().Width;
    frame.OutputHeight = output->GetDesc().Height;
    DlssNr::ResolveNrRenderDimensions(params, frame.RenderSubrectWidth, frame.RenderSubrectHeight, owner.featureExtent);
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, &frame.DepthSubrectBaseX);
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, &frame.DepthSubrectBaseY);
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, &frame.MotionSubrectBaseX);
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, &frame.MotionSubrectBaseY);
    params->Get(NVSDK_NGX_Parameter_MV_Scale_X, &frame.MvScaleX);
    params->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &frame.MvScaleY);
    frame.MotionScaleValid =
        std::isfinite(frame.MvScaleX) && std::isfinite(frame.MvScaleY) && frame.MvScaleX != 0 && frame.MvScaleY != 0;
    if (!std::isfinite(frame.MvScaleX) || frame.MvScaleX == 0)
        frame.MvScaleX = 1;
    if (!std::isfinite(frame.MvScaleY) || frame.MvScaleY == 0)
        frame.MvScaleY = 1;
    frame.ColourIsLinearHdr = false;
    frame.IndependentCommands = true;
    frame.FinishedPicture = true;
    frame.OutputArrivalState = D3D12_RESOURCE_STATE_PRESENT;
    frame.SubmissionEpoch = ::State::Instance().frameCount;
    frame.SourceSequence = owner.sourceSequence;
    Arm(slot, cmd);
}

auto DlssNr_Dx12::State::LateContext::CaptureResidual(ID3D12GraphicsCommandList* cmd, ID3D12Resource* clean,
                                                      ID3D12Resource* residual, float scale, bool sceneLinear,
                                                      bool reset, unsigned long long sourceSequence) -> bool
{
    auto* next = Acquire(cmd);
    if (!next)
        return false;
    auto& slot = *next;
    if (!Clone(slot.residual, residual))
    {
        Say("The upscaled changes could not be saved.");
        return false;
    }
    owner.Barrier(cmd, residual, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmd->CopyResource(slot.residual.Get(), residual);
    owner.Barrier(cmd, residual, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    slot.cleanSceneValid = false;
    if (Config::Instance()->DlssNrHdrTransfer.value_or_default() && sceneLinear && Clone(slot.cleanScene, clean))
    {
        const auto arrival = Config::Instance()->OutputResourceBarrier.has_value()
                                 ? (D3D12_RESOURCE_STATES) Config::Instance()->OutputResourceBarrier.value()
                                 : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        owner.Barrier(cmd, clean, arrival, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->CopyResource(slot.cleanScene.Get(), clean);
        owner.Barrier(cmd, clean, D3D12_RESOURCE_STATE_COPY_SOURCE, arrival);
        slot.cleanSceneValid = true;
    }
    if (!slot.cleanSceneValid)
        slot.responseValid = false;
    slot.frame = {};
    slot.frame.Reset = reset;
    slot.frame.OutputWidth = (unsigned) clean->GetDesc().Width;
    slot.frame.OutputHeight = clean->GetDesc().Height;
    slot.frame.PreExposure = scale;
    slot.frame.ExposureTexture = nullptr;
    slot.frame.SubmissionEpoch = ::State::Instance().frameCount;
    slot.frame.SourceSequence = sourceSequence;
    slot.residualOnly = true;
    slot.sceneLinear = sceneLinear;
    Arm(slot, cmd);
    return true;
}
