#include "pch.h"
#include "DlssNr_Dx12_State.h"
#include <bit>

void DlssNr_Dx12::State::ReleaseDetailReuse()
{
    for (auto** resource :
         { &reuse.detail[0], &reuse.detail[1], &reuse.colorDepth[0], &reuse.colorDepth[1], &reuse.savedMotion[0],
           &reuse.savedMotion[1], &reuse.composed, &reuse.estimate, &reuse.steadied, &reuse.shown })
        ParkNrResource(*resource);
    reuse.cadence.Drop();
    reuse.shownValid = false;
    reuse.composedReadable = reuse.steadiedReadable = false;
    reuse.recording = nullptr;
    reuse.completed = {};
    reuse.ordered = {};
    reuse.producer.BeginGeneration();
    // modelSkipped survives: invalidating detail does not advance NGX's temporal history.
}

bool DlssNr_Dx12::State::PrepareDetailReuse(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* input,
                                            ID3D12Resource* depth, ID3D12Resource* motion, const DlssNrFrameInfo& frame,
                                            const DlssNr::GuideRegions& guides, const DlssNrConstants& identity,
                                            unsigned passes, bool spatial, ID3D12CommandQueue* queue)
{
    using namespace DlssNrDetailReuse;
    const auto& cfg = *Config::Instance();
    reuse.active = reuse.reused = false;
    const bool phaseValid = frame.JitterOffsetsValid && std::isfinite(frame.JitterX) && std::isfinite(frame.JitterY);
    PolicyFacts facts;
    facts.enabled = cfg.DlssNrDetailReuse.value_or_default();
    facts.externalFg = FrameGenerationInUse();
    auto* feature = ::State::Instance().currentFeature;
    facts.vulkan = feature && (feature->Api() != API::DX12 || feature->IsWithDx12());
    facts.beforeUpscale = frame.BeforeUpscale;
    facts.finishedPicture = frame.FinishedPicture;
    facts.denoiseFirst = cfg.DlssNrDenoiseFirst.value_or_default();
    facts.deferred = cfg.DlssNrDeferredDlss.value_or_default() || cfg.DlssNrResidualAcrossRr.value_or_default();
    facts.spatial = spatial;
    facts.motionValid = frame.MotionScaleValid && phaseValid && frame.RenderSubrectWidth && frame.RenderSubrectHeight &&
                        std::isfinite(frame.MvScaleX) && std::isfinite(frame.MvScaleY) && frame.MvScaleX != 0 &&
                        frame.MvScaleY != 0;
    const char* blocked = BlockReason(facts);
    auto& p = reuse.params;
    const unsigned interval = std::clamp(cfg.DlssNrDetailReuseInterval.value_or_default(), 2u, 3u);
    const unsigned spread = SpreadFor(interval, cfg.DlssNrDetailReuseSpread.value_or_default());
    const std::array<uint32_t, 20> shape { nr.workWidth,
                                           nr.workHeight,
                                           (uint32_t) nr.output->GetDesc().Format,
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
                                           (uint32_t) frame.DepthInverted,
                                           (uint32_t) frame.MotionVectorsJittered,
                                           passes,
                                           interval,
                                           spread };
    // Producer admission must precede ANY cache invalidation: clearing its probes
    // does not prove that the preceding full model evaluation reached the GPU.
    // The caller's timing queue may only be its last-used queue hint. It cannot
    // establish FIFO ordering for this consumer recording, so do not admit reuse
    // solely because the capture was submitted on that hinted queue.
    (void) queue;
    ID3D12CommandList* real = nullptr;
    auto* commands = Util::CheckForRealObject(__FUNCTION__, cmd, (IUnknown**) &real) ? real : cmd;
    const bool ordered = !reuse.completed || reuse.completed() ||
                         (reuse.recording == commands && reuse.producer.HasOpenRecording(commands));
    if (!ordered || reuse.composedReadable || reuse.steadiedReadable)
    {
        ReleaseDetailReuse();
        nr.reset = true;
        ReportSkipOnce("detail reuse producer/intermediate not ordered; running a fresh NR frame");
    }
    const bool changed = !reuse.identityValid || shape != reuse.shape || !(identity == reuse.identity);
    if (changed)
    {
        ReleaseDetailReuse();
        reuse.shape = shape;
        reuse.identity = identity;
        reuse.identityValid = true;
        reuse.allocationFailed = false;
        ++reuse.revision;
    }
    if (blocked)
    {
        if (facts.enabled)
            ReportSkipOnce(blocked);
        if (reuse.detail[0] || reuse.completed)
            ReleaseDetailReuse();
        reuse.allocationFailed = false;
    }
    else if (!reuse.allocationFailed && !reuse.detail[0])
    {
        if (shader.DetailReuseReady())
        {
            for (unsigned i = 0; i < 2; ++i)
            {
                reuse.detail[i] = CreateScratch(device, DXGI_FORMAT_R16G16B16A16_FLOAT, nr.workWidth, nr.workHeight);
                reuse.colorDepth[i] =
                    CreateScratch(device, DXGI_FORMAT_R32G32B32A32_FLOAT, nr.workWidth, nr.workHeight);
                reuse.savedMotion[i] = CreateScratch(device, DXGI_FORMAT_R32G32_FLOAT, nr.workWidth, nr.workHeight);
            }
            reuse.composed = CreateScratch(device, DXGI_FORMAT_R32G32_FLOAT, guides.motion.width, guides.motion.height);
            reuse.estimate = CreateScratch(device, DXGI_FORMAT_R16G16B16A16_FLOAT, nr.workWidth, nr.workHeight);
            reuse.steadied = CreateScratch(device, nr.output->GetDesc().Format, nr.workWidth, nr.workHeight);
            reuse.shown = CreateScratch(device, DXGI_FORMAT_R16G16B16A16_FLOAT, nr.workWidth, nr.workHeight);
        }
        if (!reuse.detail[0] || !reuse.detail[1] || !reuse.colorDepth[0] || !reuse.colorDepth[1] ||
            !reuse.savedMotion[0] || !reuse.savedMotion[1] || !reuse.composed || !reuse.estimate || !reuse.steadied ||
            !reuse.shown)
        {
            ReleaseDetailReuse();
            reuse.allocationFailed = true;
            ReportSkipOnce("detail reuse allocation/shader unavailable; running NR every frame");
        }
    }
    FrameFacts next;
    next.enabled = !blocked && !reuse.allocationFailed && reuse.detail[0];
    next.reset = nr.reset || changed || !ordered;
    next.blocked = cfg.DlssNrHoldFrame.value_or_default();
    next.frame = frame.SourceSequence ? frame.SourceSequence : sourceSequence;
    next.revision = reuse.revision;
    next.reuseRun = interval - 1;
    next.spread = spread;
    reuse.decision = reuse.cadence.Next(next);
    reuse.active = next.enabled;
    p = {};
    p.WorkWidth = nr.workWidth;
    p.WorkHeight = nr.workHeight;
    p.MotionWidth = guides.motion.width;
    p.MotionHeight = guides.motion.height;
    p.MotionBaseX = guides.motion.x;
    p.MotionBaseY = guides.motion.y;
    p.DepthWidth = guides.depth.width;
    p.DepthHeight = guides.depth.height;
    p.DepthBaseX = guides.depth.x;
    p.DepthBaseY = guides.depth.y;
    p.DepthInverted = frame.DepthInverted;
    if (facts.motionValid)
    {
        // Shader divides by sampling dimensions; scales instead decode render-pixel units.
        p.MvScaleX = frame.MvScaleX * (float(guides.motion.width) / frame.RenderSubrectWidth);
        p.MvScaleY = frame.MvScaleY * (float(guides.motion.height) / frame.RenderSubrectHeight);
        p.GuideOffsetX = frame.JitterX / frame.RenderSubrectWidth;
        p.GuideOffsetY = frame.JitterY / frame.RenderSubrectHeight;
        if (frame.MotionVectorsJittered)
        {
            p.CancelJitterX = reuse.previousJitterX - p.GuideOffsetX;
            p.CancelJitterY = reuse.previousJitterY - p.GuideOffsetY;
        }
    }
    p.DepthTolerance = kDlssNrDetailReuseDepthTolerance;
    p.ReplaceCurve = identity.Passthrough           ? DlssNrReplaceCurve_None
                     : identity.ReversibleMode == 2 ? DlssNrReplaceCurve_Neutwo
                     : identity.ReversibleMode == 4 ? DlssNrReplaceCurve_Hybrid
                                                    : DlssNrReplaceCurve_None;
    p.ClipGamma = kDlssNrDetailReuseClipGamma;
    p.ClipFalloff = kDlssNrDetailReuseClipFalloff;
    p.SigmaFloor = kDlssNrDetailReuseSigmaFloor;
    p.MotionReject = kDlssNrDetailReuseMotionReject;
    p.SteadyDeadZone = kDlssNrDetailReuseSteadyDeadZone;
    auto read = [&](ID3D12Resource* r, bool readable)
    {
        Barrier(cmd, r,
                readable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                readable ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    };
    if (reuse.active && reuse.decision.kind == Kind::Reuse)
    {
        read(reuse.detail[reuse.current], true);
        read(reuse.colorDepth[reuse.current], true);
        p.Mode = DlssNrDetailReuse_Reproject;
        bool ok = shader.DispatchDetailReuse(cmd, p, input, reuse.detail[reuse.current],
                                             reuse.colorDepth[reuse.current], motion, depth, nr.output);
        read(reuse.detail[reuse.current], false);
        read(reuse.colorDepth[reuse.current], false);
        if (ok)
        {
            p.Mode =
                reuse.decision.accumulateMotion ? DlssNrDetailReuse_AccumulateMotion : DlssNrDetailReuse_SaveMotion;
            if (reuse.decision.accumulateMotion)
                read(reuse.savedMotion[reuse.motionCurrent], true);
            const unsigned write = reuse.decision.accumulateMotion ? reuse.motionCurrent ^ 1u : 0;
            ok = shader.DispatchDetailReuse(cmd, p, input, nullptr, nullptr, motion,
                                            reuse.decision.accumulateMotion ? reuse.savedMotion[reuse.motionCurrent]
                                                                            : depth,
                                            reuse.savedMotion[write]);
            if (reuse.decision.accumulateMotion)
                read(reuse.savedMotion[reuse.motionCurrent], false);
            if (ok)
                reuse.motionCurrent = write;
        }
        reuse.reused = ok;
        if (!ok)
            reuse.cadence.ReuseFailed();
    }
    if (reuse.active && !reuse.reused && reuse.decision.composeMotion)
    {
        read(reuse.savedMotion[reuse.motionCurrent], true);
        p.Mode = DlssNrDetailReuse_Compose;
        const bool composed = shader.DispatchDetailReuse(cmd, p, input, nullptr, nullptr, motion,
                                                         reuse.savedMotion[reuse.motionCurrent], reuse.composed);
        read(reuse.savedMotion[reuse.motionCurrent], false);
        if (composed)
        {
            read(reuse.composed, true);
            reuse.composedReadable = true;
        }
    }
    if (NeedsModelReset(reuse.modelSkipped, reuse.reused, reuse.composedReadable, nr.reset))
        nr.reset = true;
    return reuse.reused;
}

void DlssNr_Dx12::State::CaptureDetailReuse(ID3D12GraphicsCommandList* cmd, ID3D12Resource* input,
                                            ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource*& answer,
                                            bool succeeded)
{
    using namespace DlssNrDetailReuse;
    auto& p = reuse.params;
    if (reuse.composedReadable)
        Barrier(cmd, reuse.composed, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    reuse.composedReadable = false;
    if (reuse.reused)
        reuse.modelSkipped = true;
    if (!succeeded || !answer)
    {
        reuse.cadence.Drop();
        reuse.shownValid = false;
        return;
    }
    reuse.modelSkipped = reuse.reused;
    if (!reuse.active)
        return;
    ID3D12Resource* shown = answer;
    const auto spread = PlanSpread(reuse.decision, reuse.reused, true, reuse.shownValid, false);
    const auto read = [&](ID3D12Resource* r, bool readable)
    {
        Barrier(cmd, r,
                readable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                readable ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    };
    if (spread.run && reuse.decision.historyUsable)
    {
        auto* prior = spread.moveShown ? reuse.shown : reuse.detail[reuse.current];
        read(prior, true);
        read(reuse.colorDepth[reuse.current], true);
        p.Mode = DlssNrDetailReuse_Estimate;
        bool ok = shader.DispatchDetailReuse(cmd, p, input, prior, reuse.colorDepth[reuse.current], motion, depth,
                                             reuse.estimate);
        read(prior, false);
        read(reuse.colorDepth[reuse.current], false);
        if (ok)
        {
            read(reuse.estimate, true);
            p.Mode = DlssNrDetailReuse_Steady;
            p.Steady = spread.amount;
            ok = shader.DispatchDetailReuse(cmd, p, input, answer, reuse.estimate, nullptr, depth, reuse.steadied);
            read(reuse.estimate, false);
        }
        if (ok)
        {
            read(reuse.steadied, true);
            reuse.steadiedReadable = true;
            shown = reuse.steadied;
        }
        else
            reuse.cadence.EndSpread();
    }
    else
        reuse.cadence.EndSpread();
    p.Mode = DlssNrDetailReuse_Capture;
    const unsigned write = reuse.current ^ 1u;
    const bool captured = shader.DispatchDetailReuse(cmd, p, input, answer, depth, nullptr, nullptr,
                                                     reuse.detail[write], reuse.colorDepth[write]);
    reuse.cadence.Captured(captured);
    reuse.shownValid = false;
    if (captured)
    {
        reuse.current = write;
        reuse.previousJitterX = p.GuideOffsetX;
        reuse.previousJitterY = p.GuideOffsetY;
        reuse.producer.BeginGeneration();
        reuse.producer.Record(cmd);
        reuse.ordered = reuse.producer.OrderingProbe(cmd);
        reuse.completed = [probe = reuse.ordered] { return probe(nullptr); };
        ID3D12CommandList* real = nullptr;
        reuse.recording = Util::CheckForRealObject(__FUNCTION__, cmd, (IUnknown**) &real) ? real : cmd;
        if (spread.saveShown && shown == reuse.steadied)
        {
            p.Mode = DlssNrDetailReuse_CaptureShown;
            reuse.shownValid = shader.DispatchDetailReuse(cmd, p, input, shown, nullptr, nullptr, nullptr, reuse.shown);
        }
    }
    answer = shown;
    if (frames % 300 == 0)
        LOG_INFO("DLSS-NR detail reuse: full {}, reused {}, fallback {}", reuse.cadence.Full(), reuse.cadence.Reused(),
                 reuse.cadence.Fallback());
}

void DlssNr_Dx12::State::FinishDetailReuse(ID3D12GraphicsCommandList* cmd, bool succeeded)
{
    if (reuse.steadiedReadable)
        Barrier(cmd, reuse.steadied, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    reuse.steadiedReadable = false;
    if (!succeeded)
    {
        reuse.cadence.Drop();
        reuse.shownValid = false;
        nr.reset = true;
    }
}
