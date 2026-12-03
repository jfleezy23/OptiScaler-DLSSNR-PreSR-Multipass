#include "pch.h"
#include <dlssnr/DlssNr_OwnNr.h>
#include "DlssNr_Dx12_State.h"
#include <dlssnr/DlssNr_StreamlinePicture.h>

auto DlssNr_Dx12::State::FinishedPictureResetCommandList(ID3D12CommandList* cmd) -> void
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    lifetime.ResetRecording(cmd);
#ifdef OPTISCALER_PRIVATE_LIGHTING_PROTOTYPE
    lighting.history.ResetRecording(cmd);
#endif
    reuse.producer.ResetRecording(cmd);
    ID3D12CommandList* reuseReal = nullptr;
    auto* reuseIdentity = Util::CheckForRealObject(__FUNCTION__, cmd, (IUnknown**) &reuseReal) ? reuseReal : cmd;
    if (reuse.recording == reuseIdentity)
    {
        reuse.recording = nullptr; // A pointer alone does not identify the replacement recording.
        if (reuse.completed && !reuse.completed() && reuse.producer.Idle())
        {
            reuse.cadence.Drop();
            reuse.shownValid = false;
            nr.reset = true;
        }
    }
    if (deferredSr.current)
        deferredSr.current->creation.ResetRecording(cmd);
    for (auto* old : deferredSr.retiredGenerations)
        old->creation.ResetRecording(cmd);
    deferredSr.lifetime.ResetRecording(cmd);
    auto resetDenoise = [&](auto& g)
    {
        g.denoiserCreation.ResetRecording(cmd);
        g.enlargerCreation.ResetRecording(cmd);
        if (g.denoiseTime)
            g.denoiseTime->ResetRecording(cmd);
        if (g.enlargeTime)
            g.enlargeTime->ResetRecording(cmd);
    };
    if (denoiseFirst.current)
        resetDenoise(*denoiseFirst.current);
    for (auto* old : denoiseFirst.retiredGenerations)
        resetDenoise(*old);
    denoiseFirst.lifetime.ResetRecording(cmd);
    captureFrames.ResetRecording(cmd);
    if (enlarger)
        enlarger->lifetime.ResetRecording(cmd);
    for (auto& old : retiredEnlargers)
        old->lifetime.ResetRecording(cmd);
    CollectEnlargers();
    ID3D12CommandList* real = nullptr;
    auto* identity = Util::CheckForRealObject(__FUNCTION__, cmd, (IUnknown**) &real) ? real : cmd;
    if (lightingHistoryProbe.enabled)
    {
        lightingHistoryProbe.Discard(identity);
        lightingHistoryProbe.ReportSubmission();
    }
    if (enlarger && !enlarger->submitted && !enlarger->pendingSubmissions && enlarger->creation == identity)
    {
        enlarger->failed = true;
        enlargementStatus = "DLSS enlargement initialization was discarded; use Retry.";
    }
    for (auto& model : nr.TrackedModels())
        model.ResetRecording(cmd);
    if (inputHold.captureCommands == identity && std::find(pendingHoldGenerations.begin(), pendingHoldGenerations.end(),
                                                           inputHold.generation) == pendingHoldGenerations.end())
    {
        inputHold.active = false; // recording was discarded before submission
        inputHold.captureCommands = nullptr;
        nr.heldActive = false;
    }
    if (gpuTime)
        gpuTime->ResetRecording(cmd);
    if (ngxTime)
        ngxTime->ResetRecording(cmd);
    if (!late.tracking.load())
        return;
    for (auto& slot : late.slots)
    {
        slot.producerLifetime.ResetRecording(cmd);
        late.DiscardUnsubmitted(slot);
    }
}

auto DlssNr_Dx12::State::WaitForFinishedPicture() -> bool
{
    if (!late.tracking.load())
        return true;
    std::lock_guard<std::recursive_mutex> lock(mutex);
    if (pendingSubmissions)
        return false;
    late.Cancel();
    for (auto& slot : late.slots)
    {
        // Do not wait for game-owned recording resets or unfinished replay queues.
        // In particular, the original ready/done signal cannot prove a replay finished.
        if (slot.quarantined)
            return false;
        if (!slot.producerLifetime.Idle())
        {
            // Only bridge-owned, single-submit recordings can have this fence.
            // Its signal follows the tracker signals, so resize can drain those slots.
            if (!slot.dx11SubmissionFence || slot.dx11SubmissionFence->GetCompletedValue() == UINT64_MAX)
                return false;
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event)
                return false;
            const auto hr = slot.dx11SubmissionFence->SetEventOnCompletion(slot.dx11SubmissionValue, event);
            const bool finished = SUCCEEDED(hr) && WaitForSingleObject(event, 5000) == WAIT_OBJECT_0;
            CloseHandle(event);
            if (!finished || slot.dx11SubmissionFence->GetCompletedValue() == UINT64_MAX ||
                !slot.producerLifetime.Idle())
                return false;
        }
        if (!slot.submitted || late.Finished(slot))
            continue;
        if (slot.fence->GetCompletedValue() == UINT64_MAX)
            return false; // Device removal is not a completed submission.
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event)
            return false;
        const auto hr = slot.fence->SetEventOnCompletion(slot.done, event);
        const bool finished = SUCCEEDED(hr) && WaitForSingleObject(event, 5000) == WAIT_OBJECT_0;
        CloseHandle(event);
        if (!finished || !late.Finished(slot))
            return false;
    }
    if (!late.dx11.Drain())
        return false;
    // ResizeBuffers must not see our completed backbuffer references. Failed drains retain them.
    for (auto& slot : late.slots)
        slot.appPicture.Reset();
    return true;
}

auto DlssNr_Dx12::State::FinishedPictureStatus() -> std::string
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    return late.status;
}

auto DlssNr_Dx12::State::FinishedPictureSubmitted(ID3D12CommandQueue* queue, UINT count,
                                                  ID3D12CommandList* const* lists) -> void
{
    BeginFinishedPictureSubmission(count, lists).Complete(queue);
}

void DlssNr_Dx12::State::PrepareFinishedPictureReplay(ID3D12CommandQueue* queue, UINT count,
                                                      ID3D12CommandList* const* lists)
{
    std::lock_guard lock(mutex);
    if (!late.tracking.load() || !lists)
        return;
    ID3D12CommandQueue* real = nullptr;
    auto* identity = queue && Util::CheckForRealObject(__FUNCTION__, queue, (IUnknown**) &real) ? real : queue;
    for (auto& slot : late.slots)
    {
        if (!slot.consumerReady || slot.consumerQueue.Get() == identity)
            continue;
        for (UINT i = 0; i < count; ++i)
        {
            if (!slot.producerLifetime.HasOpenRecording(lists[i]))
                continue;
            // Order writes before any allocating bookkeeping. Even its failure
            // path must not allow this replay to overtake an already queued NR read.
            const auto completed = slot.fence->GetCompletedValue();
            if (completed != UINT64_MAX && completed >= slot.consumerReady)
                break;
            if (!queue || completed == UINT64_MAX || FAILED(queue->Wait(slot.fence.Get(), slot.consumerReady)))
            {
                late.faulted = true;
                slot.quarantined = true;
                slot.pending = false;
                late.Say("The finished-picture replay dependency failed. Restart the game to retry.");
            }
            break;
        }
    }
}

auto DlssNr_Dx12::State::BeginFinishedPictureSubmission(UINT count, ID3D12CommandList* const* lists,
                                                        ID3D12CommandQueue* queue) -> DlssNr::GpuSubmission
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    if (!lists || !count)
        return {};
    PrepareFinishedPictureReplay(queue, count, lists);
    auto matches = [&](ID3D12CommandList* commands)
    {
        if (!commands)
            return false;
        for (UINT i = 0; i < count; ++i)
        {
            ID3D12CommandList* realList = nullptr;
            auto* list = Util::CheckForRealObject(__FUNCTION__, lists[i], (IUnknown**) &realList) ? realList : lists[i];
            if (list == commands)
                return true;
        }
        return false;
    };
    // Readiness only: Run holds this mutex while previous completion bookkeeping
    // needs it too. Observe once after those locks can be released, before this
    // batch arms pending pins. No payload, GPU command or submission is changed.
    if (lightingHistoryProbe.enabled)
    {
        lightingHistoryProbe.ObserveSubmission(matches);
        lightingHistoryProbe.ReportSubmission();
    }
    std::shared_ptr<std::vector<DlssNr::GpuSubmission>> pending;
    auto add = [&](DlssNr::GpuSubmission submission)
    {
        if (!submission)
            return;
        if (!pending)
            pending = std::make_shared<std::vector<DlssNr::GpuSubmission>>();
        pending->push_back(std::move(submission));
    };
    // Parent ownership is completed LAST: its retirement callbacks can destroy
    // the timers/enlargers whose exact generations we capture here.
#ifdef OPTISCALER_PRIVATE_LIGHTING_PROTOTYPE
    // Snapshot before any current-source tracker arms pending. Every failure is
    // covered by the outer all-owner quarantine path; uploads never unfreeze.
    auto lightingSubmission = lighting.history.BeginSubmission(count, lists);
#endif
    auto parent = lifetime.BeginSubmission(count, lists);
#ifdef OPTISCALER_PRIVATE_LIGHTING_PROTOTYPE
    add(std::move(lightingSubmission));
#endif
    add(reuse.producer.BeginSubmission(count, lists));
    if (deferredSr.current)
        add(deferredSr.current->creation.BeginSubmission(count, lists));
    for (auto* old : deferredSr.retiredGenerations)
        add(old->creation.BeginSubmission(count, lists));
    add(deferredSr.lifetime.BeginSubmission(count, lists));
    auto captureDenoise = [&](auto& g)
    {
        add(g.denoiserCreation.BeginSubmission(count, lists));
        add(g.enlargerCreation.BeginSubmission(count, lists));
        if (g.denoiseTime)
            add(g.denoiseTime->BeginSubmission(count, lists));
        if (g.enlargeTime)
            add(g.enlargeTime->BeginSubmission(count, lists));
    };
    if (denoiseFirst.current)
        captureDenoise(*denoiseFirst.current);
    for (auto* old : denoiseFirst.retiredGenerations)
        captureDenoise(*old);
    add(denoiseFirst.lifetime.BeginSubmission(count, lists));
    add(captureFrames.BeginSubmission(count, lists));
    if (gpuTime)
        add(gpuTime->BeginSubmission(count, lists));
    if (ngxTime)
        add(ngxTime->BeginSubmission(count, lists));
    for (auto& model : nr.TrackedModels())
        add(model.BeginSubmission(count, lists));
    bool enlargerRecorded = false;
    if (enlarger)
    {
        auto work = enlarger->lifetime.BeginSubmission(count, lists);
        enlargerRecorded = bool(work);
        add(std::move(work));
    }
    for (auto& old : retiredEnlargers)
        add(old->lifetime.BeginSubmission(count, lists));
    // A discarded creation can leave the same command-list pointer behind.
    // Only a captured, still-valid creation may receive the delayed notification.
    auto* initialization = enlargerRecorded && !enlarger->submitted && !enlarger->failed && matches(enlarger->creation)
                               ? enlarger.get()
                               : nullptr;
    const bool hold = matches(inputHold.captureCommands);
    const auto holdGeneration = inputHold.generation;
    std::vector<LateContext::Slot*> copies;
    if (late.tracking.load())
        for (auto& slot : late.slots)
        {
            // Presentation/cancellation does not close a replayable producer recording.
            auto work = slot.producerLifetime.BeginSubmission(count, lists);
            const bool recorded = bool(work);
            add(std::move(work));
            // An address reused after destruction is not the captured producer generation.
            if (recorded && slot.pending && !slot.submitted && !slot.quarantined)
                copies.push_back(&slot);
        }
    add(std::move(parent));
    if (!pending && !initialization && !hold && copies.empty())
        return {};
    // Finish all allocation before committing owner pins. Reserving here makes
    // the later uint64_t insertion nonthrowing, even after the token is armed.
    if (hold)
        pendingHoldGenerations.reserve(pendingHoldGenerations.size() + 1);
    DlssNr::GpuSubmission submission(
        [this, pending, initialization, hold, holdGeneration, copies](ID3D12CommandQueue* queue)
        {
            std::lock_guard<std::recursive_mutex> lock(mutex);
            struct SubmissionScope
            {
                unsigned& count;
                ~SubmissionScope() noexcept { --count; }
            } scope { pendingSubmissions };
            try
            {
                ID3D12CommandQueue* real = nullptr;
                auto* identity =
                    queue && Util::CheckForRealObject(__FUNCTION__, queue, (IUnknown**) &real) ? real : queue;
                // These pointers/generations were selected before Execute; never select
                // new recordings from a command-list pointer that Reset may have reused.
                if (initialization)
                {
                    initialization->queue = identity;
                    initialization->submitted = true;
                    initialization->failed |= !queue;
                    --initialization->pendingSubmissions;
                }
                if (hold)
                {
                    auto it = std::find(pendingHoldGenerations.begin(), pendingHoldGenerations.end(), holdGeneration);
                    if (it != pendingHoldGenerations.end())
                        pendingHoldGenerations.erase(it);
                    if (inputHold.generation == holdGeneration)
                    {
                        inputHold.captureCommands = nullptr;
                        if (!queue)
                        {
                            inputHold.active = false;
                            nr.heldActive = false;
                        }
                    }
                }
                for (auto* slot : copies)
                {
                    slot->submitted = true;
                    late.producerQueue = queue;
                    slot->producerQueue = identity;
                    if (!queue || FAILED(queue->Signal(slot->fence.Get(), slot->ready)))
                    {
                        late.faulted = true;
                        slot->quarantined = true;
                        slot->pending = false;
                        late.Say("The graphics queue stopped. Restart the game to retry.");
                    }
                    --slot->pendingSubmissions;
                }
                if (pending)
                    for (auto& item : *pending)
                        item.Complete(queue);
                CollectEnlargers();
            }
            catch (...)
            {
                // A throwing completion has consumed its token and retains its
                // failed tracker pins. Drain only the remaining tokens while the
                // owner pin and lock still protect children, with the parent last.
                if (pending)
                    for (auto& item : *pending)
                        item.CompleteNoThrow(nullptr);
                throw;
            }
        });
    if (hold)
        pendingHoldGenerations.push_back(holdGeneration);
    if (initialization)
        ++initialization->pendingSubmissions;
    for (auto* slot : copies)
        ++slot->pendingSubmissions;
    ++pendingSubmissions;
    return submission;
}

void DlssNr_Dx12::State::QuarantineFinishedPictureSubmission(UINT count, ID3D12CommandList* const* lists)
{
    std::lock_guard lock(mutex);
    lifetime.QuarantineSubmission(count, lists);
#ifdef OPTISCALER_PRIVATE_LIGHTING_PROTOTYPE
    lighting.history.QuarantineSubmission(count, lists);
#endif
    if (deferredSr.current)
        deferredSr.current->creation.QuarantineSubmission(count, lists);
    for (auto* old : deferredSr.retiredGenerations)
        old->creation.QuarantineSubmission(count, lists);
    deferredSr.lifetime.QuarantineSubmission(count, lists);
    reuse.producer.QuarantineSubmission(count, lists);
    auto quarantineDenoise = [&](auto& g)
    {
        g.denoiserCreation.QuarantineSubmission(count, lists);
        g.enlargerCreation.QuarantineSubmission(count, lists);
        if (g.denoiseTime)
            g.denoiseTime->QuarantineSubmission(count, lists);
        if (g.enlargeTime)
            g.enlargeTime->QuarantineSubmission(count, lists);
    };
    if (denoiseFirst.current)
        quarantineDenoise(*denoiseFirst.current);
    for (auto* old : denoiseFirst.retiredGenerations)
        quarantineDenoise(*old);
    denoiseFirst.lifetime.QuarantineSubmission(count, lists);
    captureFrames.QuarantineSubmission(count, lists);
    if (gpuTime)
        gpuTime->QuarantineSubmission(count, lists);
    if (ngxTime)
        ngxTime->QuarantineSubmission(count, lists);
    for (auto& model : nr.TrackedModels())
        model.QuarantineSubmission(count, lists);
    if (enlarger && enlarger->lifetime.QuarantineSubmission(count, lists) && !enlarger->submitted)
        enlarger->failed = true;
    for (auto& old : retiredEnlargers)
        old->lifetime.QuarantineSubmission(count, lists);
    for (auto& slot : late.slots)
        if (slot.producerLifetime.QuarantineSubmission(count, lists))
        {
            slot.quarantined = true;
            slot.pending = false;
        }
    if (lists)
        for (UINT i = 0; i < count; ++i)
        {
            ID3D12CommandList* real = nullptr;
            auto* identity = Util::CheckForRealObject(__FUNCTION__, lists[i], (IUnknown**) &real) ? real : lists[i];
            if (inputHold.captureCommands && inputHold.captureCommands == identity)
            {
                inputHold.active = false;
                nr.heldActive = false;
            }
        }
}

auto DlssNr_Dx12::State::FinishedColorSpace(IDXGISwapChain* swapchain, DXGI_FORMAT format) -> DXGI_COLOR_SPACE_TYPE
{
    auto space = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                          : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    UINT size = sizeof(space);
    swapchain->GetPrivateData(DlssNr::FinishedColorSpaceKey, &size, &space);
    return space;
}

auto DlssNr_Dx12::State::ApplyToFinishedPictureDx11(IDXGISwapChain* swapchain, uint64_t dx11Frame) -> void
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    if (!swapchain || !dx11Frame || !late.device || !Config::Instance()->DlssNrFinishedPicture.value_or_default() ||
        !DlssNr::OwnNrEnabled())
        return;
    const auto source = std::find_if(late.slots.begin(), late.slots.end(),
                                     [&](const auto& slot)
                                     {
                                         return slot.dx11Bridge && slot.dx11Frame == dx11Frame && slot.pending &&
                                                slot.submitted && slot.serial == late.serial &&
                                                slot.frame.SourceSequence == sourceSequence;
                                     });
    if (source == late.slots.end() || !source->producerQueue ||
        !late.ReadyForHandoff(*source, source->producerQueue.Get()))
        return;
    auto* queue = source->producerQueue.Get();
    LateContext::ComPtr<ID3D11Texture2D> picture;
    // D3D11 exposes the current writable buffer at index zero, including flip-model chains.
    if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&picture))))
        return;
    auto* color = late.dx11.Begin(picture.Get(), late.device.Get(), queue);
    if (!color)
    {
        late.Say("The DirectX 11 finished-picture bridge is unavailable for this device or screen format.");
        return;
    }
    const bool ran =
        ApplyFinishedColor(color, queue, FinishedColorSpace(swapchain, color->GetDesc().Format), false, dx11Frame);
    if (!late.dx11.End(picture.Get(), ran))
        late.Say("The DirectX 11 finished-picture transfer failed. Restart the game to retry.");
}
