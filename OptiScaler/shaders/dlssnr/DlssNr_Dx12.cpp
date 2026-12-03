#include "pch.h"
#include <dlssnr/DlssNr_OwnNr.h>
#include <dlssnr/DlssNr_StreamlinePicture.h>
#include "DlssNr_Dx12_State.h"
#include <misc/IdentifyGpu.h>
#include <atomic>
#include <list>
#include "precompile/DlssNr_Shader.h"
#include "precompile/dlssnr_residual_Shader.h"
#include "precompile/dlssnr_finished_color_Shader.h"
#include "precompile/dlssnr_spatial_Shader.h"
#include "precompile/dlssnr_spatial_guides_Shader.h"
#include "precompile/dlssnr_denoise_first_Shader.h"
#include "precompile/dlssnr_detail_reuse_Shader.h"
#include "precompile/dlssnr_superior_low_Shader.h"
#include "precompile/dlssnr_superior_Shader.h"
#ifdef OPTISCALER_PRIVATE_LIGHTING_PROTOTYPE
#include "precompile/dlssnr_lighting_Shader.h"
#endif

namespace
{
std::recursive_mutex nrOwnersMutex;
std::vector<DlssNr_Dx12*> nrOwners;
std::atomic_uint nrCaptureOutstanding { 0 };
std::atomic<uint64_t> dx11PresentationGeneration { 1 };
std::atomic<uint64_t> dx11PresentBoundary { 0 };
std::atomic_bool dx11FinishedBridgeSeen { false };
// Only unresolved work at process teardown is intentionally retained. During the session
// retired owners stay registered for submission/reset callbacks until they can be reclaimed.
auto& RetiredNrOwners()
{
    static auto* owners = new std::list<std::unique_ptr<DlssNr_Dx12>>;
    return *owners;
}
unsigned nrNotificationDepth = 0;
void CollectRetiredNrOwners()
{
    static bool collecting = false;
    if (collecting || nrNotificationDepth)
        return;
    collecting = true;
    struct CollectionScope
    {
        bool& active;
        ~CollectionScope() { active = false; }
    } scope { collecting };
    auto& owners = RetiredNrOwners();
    for (auto it = owners.begin(); it != owners.end();)
    {
        if (!(*it)->ReadyToDestroy())
        {
            ++it;
            continue;
        }
        auto finished = std::move(*it);
        it = owners.erase(it);
        finished.reset(); // May enqueue a child codec; list iterators remain valid.
        LOG_INFO("DLSS-NR: reclaimed retired GPU owner; {} waiting", owners.size());
    }
}
struct NrNotificationScope
{
    NrNotificationScope() { ++nrNotificationDepth; }
    ~NrNotificationScope() noexcept
    {
        --nrNotificationDepth;
        try
        {
            CollectRetiredNrOwners();
        }
        catch (...)
        {
            // Failed collection is not completion; retain owners for a later retry.
        }
    }
};
DlssNr_Dx12* activeNrOwner = nullptr;
void ActivateNrOwner(DlssNr_Dx12* owner)
{
    if (std::find(nrOwners.begin(), nrOwners.end(), owner) == nrOwners.end())
        nrOwners.push_back(owner);
    activeNrOwner = owner;
}
} // namespace

// ---------------------------------------------------------------------------------------------
// The pass itself. Everything above is what it is made of; everything below is the shape the rest
// of OptiScaler sees.
// ---------------------------------------------------------------------------------------------

DlssNr_Dx12::DlssNr_Dx12(std::string InName, ID3D12Device* InDevice)
    : Shader_Dx12(InName, InDevice), _state(std::make_unique<State>(*this))
{
    if (InDevice == nullptr)
    {
        LOG_ERROR("InDevice is nullptr!");
        return;
    }

    LOG_DEBUG("{0} start!", _name);

    // Five inputs, two outputs, one constant buffer, and a clamped linear sampler.
    //
    // The sampler exists because the model may be run below full resolution, in which case its answer
    // has to be read back at a different size from the frame it is being transferred onto.
    D3D12_STATIC_SAMPLER_DESC sampler {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    if (!SetupRootSignature(InDevice, kSrvCount, kUavCount, 1, 0, 0, 1, &sampler))
    {
        LOG_ERROR("[{0}] Failed to setup root signature", _name);
        return;
    }

    D3D12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(DlssNrConstants));
    auto heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);

    for (uint32_t i = 0; i < DLSSNR_NUM_OF_HEAPS; ++i)
    {
        auto result = InDevice->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(&_constantBuffers[i]));

        if (result != S_OK)
        {
            LOG_ERROR("[{0}] CreateCommittedResource error {1:x}", _name, (unsigned int) result);
            return;
        }
    }

    // Precompiled, with no source fallback. The shader used to be compiled at runtime from a string,
    // which would have meant no shader at all for anyone leaving UsePrecompiledShaders at its
    // default.
    if (!CreateComputePipeline(InDevice, &_pipelineState, DlssNr_cso, sizeof(DlssNr_cso), nullptr))
    {
        LOG_ERROR("[{0}] Failed to create the compute pipeline", _name);
        return;
    }

    // Second PSO for the ResidualAcrossRR v2 accumulator (its own blob, same root signature).
    // A failure here is not fatal to the class -- only that experimental mode goes unavailable.
    if (!CreateComputePipeline(InDevice, &_residualPipelineState, dlssnr_residual_cso, sizeof(dlssnr_residual_cso),
                               nullptr))
    {
        _residualPipelineState = nullptr;
        LOG_WARN("[{0}] ResidualAcrossRR compute pipeline unavailable", _name);
    }

    _init = InitHeaps(InDevice, _frameHeaps, DLSSNR_NUM_OF_HEAPS);
    if (_init)
        ResTrack_Dx12::HookLateNrQueue(InDevice); // Observe feature-creation submissions too, before the first Run.
    // Codec-only instances never call Dispatch/ProcessSeam, but still record GPU work.
    std::lock_guard lock(nrOwnersMutex);
    nrOwners.push_back(this);
}

bool DlssNr_Dx12::DispatchPass(ID3D12GraphicsCommandList* InCmdList, const DlssNrConstants& InConstants,
                               ID3D12Resource* InSource, ID3D12Resource* InModel, ID3D12Resource* InOriginal,
                               ID3D12Resource* InMotion, ID3D12Resource* InPrevEdit, ID3D12Resource* OutTarget,
                               ID3D12Resource* OutKeep, uint32_t* immutableSlot)
{
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    if (InConstants.Mode == DlssNrMode_SuperiorLow)
    {
        if (!_superiorLowPipelineState &&
            !CreateComputePipeline(_device, &_superiorLowPipelineState, dlssnr_superior_low_cso,
                                   sizeof(dlssnr_superior_low_cso), nullptr))
            return false;
        return DispatchCompute(InCmdList, InConstants, _superiorLowPipelineState, InSource, InModel, InOriginal,
                               InMotion, InPrevEdit, OutTarget, OutKeep, immutableSlot);
    }
    if (InConstants.Mode == DlssNrMode_SuperiorCarrier || InConstants.Mode == DlssNrMode_SuperiorDecode ||
        (InConstants.Mode == DlssNrMode_Resolve && DlssNr::Superior::Enabled(InConstants.Transfer)))
    {
        if (!_superiorPipelineState && !CreateComputePipeline(_device, &_superiorPipelineState, dlssnr_superior_cso,
                                                              sizeof(dlssnr_superior_cso), nullptr))
            return false;
        return DispatchCompute(InCmdList, InConstants, _superiorPipelineState, InSource, InModel, InOriginal, InMotion,
                               InPrevEdit, OutTarget, OutKeep, immutableSlot);
    }
    return DispatchCompute(InCmdList, InConstants, _pipelineState, InSource, InModel, InOriginal, InMotion, InPrevEdit,
                           OutTarget, OutKeep, immutableSlot);
}

bool DlssNr_Dx12::UploadConstants(uint32_t slot, const DlssNrConstants& InConstants)
{
    // Acquire grants exclusive writes to this slot; immutable/replayable slots never reach here.
    // Map lazily so an initial mapping failure can retry without publishing an immutable slot.
    if (!_mappedConstants[slot])
    {
        void* mapped = nullptr;
        const D3D12_RANGE readRange { 0, 0 };
        const auto result = _constantBuffers[slot]->Map(0, &readRange, &mapped);
        if (result != S_OK)
        {
            if (result == DXGI_ERROR_DEVICE_REMOVED)
                Util::GetDeviceRemovedReason(_device);
            return false;
        }
        if (!mapped)
        {
            _constantBuffers[slot]->Unmap(0, nullptr);
            return false;
        }
        const D3D12_CONSTANT_BUFFER_VIEW_DESC view { _constantBuffers[slot]->GetGPUVirtualAddress(),
                                                     sizeof(DlssNrConstants) };
        _device->CreateConstantBufferView(&view, _frameHeaps[slot].GetCbvCPU(0));
        _mappedConstants[slot] = mapped;
    }
    std::memcpy(_mappedConstants[slot], &InConstants, sizeof(InConstants));
    return true;
}

bool DlssNr_Dx12::DispatchCompute(ID3D12GraphicsCommandList* InCmdList, const DlssNrConstants& InConstants,
                                  ID3D12PipelineState* pipeline, ID3D12Resource* InSource, ID3D12Resource* InModel,
                                  ID3D12Resource* InOriginal, ID3D12Resource* InMotion, ID3D12Resource* InPrevEdit,
                                  ID3D12Resource* OutTarget, ID3D12Resource* OutKeep, uint32_t* immutableSlot,
                                  unsigned overrideWidth, unsigned overrideHeight, bool prepareOnly)
{
    _state->lifetime.Record(InCmdList);
    if (!_init || !pipeline || !InCmdList || !_device || !InSource || !OutTarget)
        return false;

    const bool reuse = immutableSlot && *immutableSlot != UINT32_MAX;
    const auto acquired = _descriptorSlots.Acquire(InCmdList, immutableSlot);
    if (!acquired)
        return false;
    const uint32_t slot = *acquired;

    FrameDescriptorHeap& currentHeap = _frameHeaps[slot];
    if (!reuse)
    {

        // Every slot in the table gets a view, whether the mode reads it or not. An unbound descriptor is
        // not an empty read; it is a read from nothing, and the source stands in wherever a mode has
        // nothing of its own to put there.
        ID3D12Resource* const srvs[kSrvCount] = {
            InSource,
            InModel != nullptr ? InModel : InSource,
            InOriginal != nullptr ? InOriginal : InSource,
            InMotion != nullptr ? InMotion : InSource,
            InPrevEdit != nullptr ? InPrevEdit : InSource,
        };

        for (uint32_t i = 0; i < kSrvCount; ++i)
        {
            // Copied depth guides already use an SRV format; the upstream translator maps it back to a DSV.
            const auto desc = srvs[i]->GetDesc();
            const bool translate = desc.Format != DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1 &&
                desc.MipLevels > 1)
            {
                // Keep the generic helper's validation when narrowing this view to mip zero.
                if ((desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0)
                    throw std::runtime_error("Can't have D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE");
                // The NR shaders read only mip 0; other game-owned mips can be in different states.
                D3D12_SHADER_RESOURCE_VIEW_DESC view {};
                view.Format = translate ? TranslateTypelessFormats(desc.Format) : desc.Format;
                view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                view.Texture2D.MipLevels = 1;
                _device->CreateShaderResourceView(srvs[i], &view, currentHeap.GetSrvCPU(i));
            }
            else
                CreateShaderResourceView(_device, srvs[i], currentHeap.GetSrvCPU(i), DXGI_FORMAT_UNKNOWN, translate);
        }

        ID3D12Resource* const uavs[kUavCount] = {
            OutTarget,
            OutKeep != nullptr ? OutKeep : OutTarget,
        };

        for (uint32_t i = 0; i < kUavCount; ++i)
            CreateUnorderedAccessView(_device, uavs[i], currentHeap.GetUavCPU(i), 0);

        if (!UploadConstants(slot, InConstants))
        {
            LOG_ERROR("[{0}] Failed to create a constants buffer", _name);
            return false;
        }

        // Do not expose immutable reuse until every descriptor and the constant
        // buffer are initialized; a failed setup must make the caller retry.
        if (immutableSlot && !_descriptorSlots.PublishImmutable(InCmdList, slot, *immutableSlot))
            return false;
    }

    if (prepareOnly)
        return true; // Allocate/freeze both private lighting passes before encoding any new GPU work.

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(pipeline);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());

    // Sized from the constants rather than from a resource, because the pass that shrinks the proxy
    // writes fewer pixels than its source has.
    const UINT dispatchWidth = overrideWidth ? (overrideWidth + _numThreadsX - 1) / _numThreadsX
                               : InConstants.Mode == DlssNrMode_Meter
                                   ? InConstants.Width
                                   : (InConstants.Width + _numThreadsX - 1) / _numThreadsX;
    const UINT dispatchHeight = overrideHeight ? (overrideHeight + _numThreadsY - 1) / _numThreadsY
                                : InConstants.Mode == DlssNrMode_Meter
                                    ? InConstants.Height
                                    : (InConstants.Height + _numThreadsY - 1) / _numThreadsY;
    InCmdList->Dispatch(dispatchWidth, dispatchHeight, 1);

    return true;
}

void DlssNr_Dx12::Retire(std::unique_ptr<DlssNr_Dx12> owner)
{
    if (!owner)
        return;
    if (::State::Instance().isShuttingDown)
    {
        owner.release(); // No locks, GPU calls or destructors under the loader lock.
        return;
    }
    std::lock_guard lock(nrOwnersMutex);
    if (activeNrOwner == owner.get())
        activeNrOwner = nullptr;
    DlssNr::ClearStatus(owner.get());
    {
        std::lock_guard stateLock(owner->_state->mutex);
        owner->_state->late.Cancel();
        // These lists belong to NR and cannot be replayed after retirement. Closing
        // their logical recordings retains every submitted fence, without resetting GPU allocators.
        for (auto& slot : owner->_state->late.slots)
            if (slot.commands)
                owner->ResetFinishedCommands(slot.commands.Get());
    }
    RetiredNrOwners().push_back(std::move(owner));
    LOG_INFO("DLSS-NR: retaining retired GPU owner until recordings finish; {} waiting", RetiredNrOwners().size());
}

bool DlssNr_Dx12::ReadyToDestroy()
{
    std::lock_guard lock(_state->mutex);
    if (_state->pendingSubmissions)
        return false;
    _state->CollectEnlargers();
    if (_state->collectingEnlargers)
        return false;
    if (!_state->retiredEnlargers.empty() || (_state->enlarger && !_state->enlarger->lifetime.Idle()))
        return false;
    if (!_state->lifetime.Idle() || !_state->deferredSr.lifetime.Idle() || !_state->denoiseFirst.lifetime.Idle() ||
        !_descriptorSlots.Idle()
#ifdef OPTISCALER_PRIVATE_LIGHTING_PROTOTYPE
        || !_state->lighting.history.Idle()
#endif
    )
        return false;
    if ((_state->deferredSr.current && !_state->deferredSr.current->creation.Idle()) ||
        !_state->deferredSr.retiredGenerations.empty() || !_state->denoiseFirst.retiredGenerations.empty())
        return false;
    if (_state->denoiseFirst.current && (!_state->denoiseFirst.current->denoiserCreation.Idle() ||
                                         !_state->denoiseFirst.current->enlargerCreation.Idle()))
        return false;
    for (auto& model : _state->nr.models)
        if (!model.Idle())
            return false;
    for (auto& slot : _state->late.slots)
        if (!slot.producerLifetime.Idle() || (slot.submitted && !_state->late.Finished(slot)))
            return false;
    return _state->late.dx11.Idle();
}

void DlssNr_Dx12::FinishSubmitted()
{
    std::lock_guard lock(_state->mutex);
    _descriptorSlots.FinishSubmitted();
    _state->reuse.producer.FinishSubmitted();
    _state->lifetime.FinishSubmitted();
#ifdef OPTISCALER_PRIVATE_LIGHTING_PROTOTYPE
    _state->lighting.history.FinishSubmitted();
#endif
    if (_state->deferredSr.current)
        _state->deferredSr.current->creation.FinishSubmitted();
    for (auto* old : _state->deferredSr.retiredGenerations)
        old->creation.FinishSubmitted();
    _state->deferredSr.lifetime.FinishSubmitted();
    auto finishDenoise = [](auto& g)
    {
        g.denoiserCreation.FinishSubmitted();
        g.enlargerCreation.FinishSubmitted();
        if (g.denoiseTime)
            g.denoiseTime->FinishSubmitted();
        if (g.enlargeTime)
            g.enlargeTime->FinishSubmitted();
    };
    if (_state->denoiseFirst.current)
        finishDenoise(*_state->denoiseFirst.current);
    for (auto* old : _state->denoiseFirst.retiredGenerations)
        finishDenoise(*old);
    _state->denoiseFirst.lifetime.FinishSubmitted();
    _state->captureFrames.FinishSubmitted();
    if (_state->enlarger)
        _state->enlarger->lifetime.FinishSubmitted();
    for (auto& old : _state->retiredEnlargers)
        old->lifetime.FinishSubmitted();
    for (auto& model : _state->nr.models)
        model.FinishSubmitted();
}

DlssNr_Dx12::~DlssNr_Dx12()
{
    if (::State::Instance().isShuttingDown)
    {
        _state.release();
        for (auto& heap : _frameHeaps)
            heap.Abandon();
        GpuTime.release();
        return;
    }
    std::lock_guard lock(nrOwnersMutex);
    std::erase(nrOwners, this);
    if (activeNrOwner == this)
        activeNrOwner = nullptr;
    DlssNr::ClearStatus(this);
    const bool finished = _state->WaitForFinishedPicture();
    if (!finished || !ReadyToDestroy())
    {
        LOG_WARN("DLSS-NR: abandoning GPU ownership with unresolved command recordings at teardown");
        _state.release();
        for (auto& heap : _frameHeaps)
            heap.Abandon();
        _rootSignature = nullptr;
        _pipelineState = nullptr;
        _constantBuffer = nullptr;
        GpuTime.release();
        return;
    }
    _state.reset();
    SAFE_RELEASE(_detailReusePipelineState);
    SAFE_RELEASE(_lightingPipelineState);
    for (auto& heap : _frameHeaps)
        heap.ReleaseHeaps();
    if (_finishedColorPipelineState)
        _finishedColorPipelineState->Release();
    for (uint32_t i = 0; i < DLSSNR_NUM_OF_HEAPS; ++i)
    {
        auto*& buffer = _constantBuffers[i];
        if (buffer != nullptr)
        {
            if (_mappedConstants[i])
            {
                buffer->Unmap(0, nullptr);
                _mappedConstants[i] = nullptr;
            }
            buffer->Release();
            buffer = nullptr;
        }
    }

    if (_residualPipelineState != nullptr)
    {
        _residualPipelineState->Release();
        _residualPipelineState = nullptr;
    }
    if (_superiorLowPipelineState != nullptr)
    {
        _superiorLowPipelineState->Release();
        _superiorLowPipelineState = nullptr;
    }
    if (_superiorPipelineState != nullptr)
    {
        _superiorPipelineState->Release();
        _superiorPipelineState = nullptr;
    }
    if (_spatialPipelineState != nullptr)
    {
        _spatialPipelineState->Release();
        _spatialPipelineState = nullptr;
    }
    if (_spatialGuidesPipelineState != nullptr)
    {
        _spatialGuidesPipelineState->Release();
        _spatialGuidesPipelineState = nullptr;
    }
    if (_denoiseFirstPipelineState != nullptr)
    {
        _denoiseFirstPipelineState->Release();
        _denoiseFirstPipelineState = nullptr;
    }
}

bool DlssNr_Dx12::DispatchDenoiseFirstPass(ID3D12GraphicsCommandList* cmd, const DlssNrConstants& constants,
                                           ID3D12Resource* raw, ID3D12Resource* model, ID3D12Resource* clean,
                                           ID3D12Resource* target)
{
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    if (!_denoiseFirstPipelineState && _init)
        CreateComputePipeline(_device, &_denoiseFirstPipelineState, dlssnr_denoise_first_cso,
                              sizeof(dlssnr_denoise_first_cso), nullptr);
    if (!_denoiseFirstPipelineState)
        return false;
    return DispatchCompute(cmd, constants, _denoiseFirstPipelineState, raw, model, clean, nullptr, nullptr, target,
                           nullptr, nullptr);
}

DlssNr_Dx12::DenoiseFirstHandoff DlssNr_Dx12::DenoiseFirstBefore(ID3D12GraphicsCommandList* cmd,
                                                                 NVSDK_NGX_Parameter* params, uint32_t featureFlags,
                                                                 ID3D12CommandQueue* queue, bool rayReconstruction,
                                                                 unsigned long long submissionEpoch)
{
    std::lock_guard ownersLock(nrOwnersMutex);
    ActivateNrOwner(this);
    std::lock_guard stateLock(_state->mutex);
    _state->ConsumeControls();
    struct Publish
    {
        State& s;
        ~Publish() { s.Publish(); }
    } publish { *_state };
    if (!_init || !cmd || !params)
        return {};
    return _state->denoiseFirst.Before(cmd, params, featureFlags, submissionEpoch, queue, rayReconstruction);
}

void DlssNr_Dx12::DenoiseFirstAfter(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* params, ID3D12Resource* output,
                                    bool upscaled, D3D12_RESOURCE_STATES outputState)
{
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    _state->denoiseFirst.After(cmd, params, output, upscaled, outputState);
}

std::string DlssNr_Dx12::DenoiseStatus()
{
    std::lock_guard stateLock(_state->mutex);
    auto& df = _state->denoiseFirst;
    std::string text = df.status;
    // Live timings are appended at read time, never put into the logged status text.
    if (df.current && !df.current->failed)
    {
        char timing[64];
        if (df.lastDenoiseTime)
        {
            std::snprintf(timing, sizeof(timing), " [1:1 pass %.2f ms", *df.lastDenoiseTime);
            text += timing;
            if (df.current->step == State::DenoiseFirstContext::PrivateSr && df.lastEnlargeTime)
            {
                std::snprintf(timing, sizeof(timing), ", private SR %.2f ms", *df.lastEnlargeTime);
                text += timing;
            }
            text += "]";
        }
    }
    return text;
}

bool DlssNr_Dx12::SpatialReady()
{
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    if (!_init)
        return false;
    if (!_spatialPipelineState)
        CreateComputePipeline(_device, &_spatialPipelineState, dlssnr_spatial_cso, sizeof(dlssnr_spatial_cso), nullptr);
    if (!_spatialGuidesPipelineState)
        CreateComputePipeline(_device, &_spatialGuidesPipelineState, dlssnr_spatial_guides_cso,
                              sizeof(dlssnr_spatial_guides_cso), nullptr);
    return _spatialPipelineState != nullptr && _spatialGuidesPipelineState != nullptr;
}

bool DlssNr_Dx12::DetailReuseReady()
{
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    if (_init && !_detailReusePipelineState)
        CreateComputePipeline(_device, &_detailReusePipelineState, dlssnr_detail_reuse_cso,
                              sizeof(dlssnr_detail_reuse_cso), nullptr);
    return _init && _detailReusePipelineState;
}

bool DlssNr_Dx12::LightingReady()
{
#ifdef OPTISCALER_PRIVATE_LIGHTING_PROTOTYPE
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    if (_init && !_lightingPipelineState)
        CreateComputePipeline(_device, &_lightingPipelineState, dlssnr_lighting_cso, sizeof(dlssnr_lighting_cso),
                              nullptr);
    return _init && _lightingPipelineState;
#else
    return false;
#endif
}

bool DlssNr_Dx12::DispatchLighting(ID3D12GraphicsCommandList* cmd, const DlssNrLightingConstants& constants,
                                   ID3D12Resource* input, ID3D12Resource* source, ID3D12Resource* depth,
                                   ID3D12Resource* motion, ID3D12Resource* history, ID3D12Resource* target,
                                   uint32_t* immutableSlot, bool prepareOnly)
{
    static_assert(sizeof(constants) == sizeof(DlssNrConstants));
    DlssNrConstants bytes {};
    std::memcpy(&bytes, &constants, sizeof(bytes));
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    // u0 is always an HDR float4 view; u1 is always the compact R32 scalar payload.
    // Extraction only writes u1; application only writes u0. Keep both views correctly typed.
    return DispatchCompute(cmd, bytes, _lightingPipelineState, input, source, depth, motion, history,
                           constants.Mode == 0 ? input : target, constants.Mode == 0 ? target : history, immutableSlot,
                           constants.Mode == 0 ? constants.GridWidth : constants.Width,
                           constants.Mode == 0 ? constants.GridHeight : constants.Height, prepareOnly);
}

bool DlssNr_Dx12::DispatchDetailReuse(ID3D12GraphicsCommandList* cmd, const DlssNrDetailReuseConstants& constants,
                                      ID3D12Resource* input, ID3D12Resource* answer, ID3D12Resource* history,
                                      ID3D12Resource* motion, ID3D12Resource* depth, ID3D12Resource* target,
                                      ID3D12Resource* secondary)
{
    static_assert(sizeof(constants) == sizeof(DlssNrConstants));
    DlssNrConstants bytes {};
    std::memcpy(&bytes, &constants, sizeof(bytes));
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    const bool compose = constants.Mode == DlssNrDetailReuse_Compose;
    return DispatchCompute(cmd, bytes, _detailReusePipelineState, input, answer, history, motion, depth, target,
                           secondary, nullptr, compose ? constants.MotionWidth : constants.WorkWidth,
                           compose ? constants.MotionHeight : constants.WorkHeight);
}

bool DlssNr_Dx12::DispatchSpatial(ID3D12GraphicsCommandList* cmd, const DlssNr::Spatial::Constants& constants,
                                  ID3D12Resource* source, ID3D12Resource* depthOrAnswer, ID3D12Resource* motion,
                                  ID3D12Resource* target, ID3D12Resource* secondary)
{
    static_assert(sizeof(DlssNr::Spatial::Constants) == sizeof(DlssNrConstants));
    DlssNrConstants bytes {};
    std::memcpy(&bytes, &constants, sizeof(bytes));
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    auto* pipeline = constants.mode == 101 ? _spatialGuidesPipelineState : _spatialPipelineState;
    return DispatchCompute(cmd, bytes, pipeline, source, depthOrAnswer, motion, nullptr, nullptr, target, secondary,
                           nullptr);
}

bool DlssNr_Dx12::DispatchResidualPass(ID3D12GraphicsCommandList* InCmdList, const DlssNrConstants& InConstants,
                                       ID3D12Resource* InSource, ID3D12Resource* InModel, ID3D12Resource* InOriginal,
                                       ID3D12Resource* InMotion, ID3D12Resource* OutTarget, bool finishedColor)
{
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    if (finishedColor && !_finishedColorPipelineState && _init)
        CreateComputePipeline(_device, &_finishedColorPipelineState, dlssnr_finished_color_cso,
                              sizeof(dlssnr_finished_color_cso), nullptr);
    auto* pipeline = finishedColor ? _finishedColorPipelineState : _residualPipelineState;
    return DispatchCompute(InCmdList, InConstants, pipeline, InSource, InModel, InOriginal, InMotion, nullptr,
                           OutTarget, nullptr, nullptr);
}

bool DlssNr_Dx12::CreateBufferResource(ID3D12Device* device, ID3D12Resource* source, D3D12_RESOURCE_STATES state)
{
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    if (device == nullptr || source == nullptr)
        return false;
    auto desc = source->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
        desc.DepthOrArraySize != 1)
        return false;
    desc.MipLevels = 1;
    desc.Alignment = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Format = _state->TypedGuideFormat(desc.Format);
    desc.Flags = (desc.Flags | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &
                 ~(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    if (_state->buffer != nullptr)
    {
        const auto previous = _state->buffer->GetDesc();
        if (previous.Width == desc.Width && previous.Height == desc.Height && previous.Format == desc.Format &&
            previous.Flags == desc.Flags)
            return true;
        _state->ParkNrResource(_state->buffer);
    }
    D3D12_HEAP_PROPERTIES heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
    D3D12_HEAP_FLAGS heapFlags = D3D12_HEAP_FLAG_NONE;
    if (FAILED(source->GetHeapProperties(&heapProps, &heapFlags)))
    {
        heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
        heapFlags = D3D12_HEAP_FLAG_NONE;
    }
    else
    {
        heapFlags &= ~(D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES |
                       D3D12_HEAP_FLAG_DENY_BUFFERS);
    }

    HRESULT hr =
        device->CreateCommittedResource(&heapProps, heapFlags, &desc, state, nullptr, IID_PPV_ARGS(&_state->buffer));
    if (FAILED(hr))
    {
        if (heapProps.Type != D3D12_HEAP_TYPE_DEFAULT || heapFlags != D3D12_HEAP_FLAG_NONE)
        {
            heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
            heapFlags = D3D12_HEAP_FLAG_NONE;
            hr = device->CreateCommittedResource(&heapProps, heapFlags, &desc, state, nullptr,
                                                 IID_PPV_ARGS(&_state->buffer));
        }
    }

    if (FAILED(hr))
    {
        LOG_ERROR("DlssNr_Dx12::CreateBufferResource failed! HRESULT: {:X}, Width: {}, Height: {}, Format: {}",
                  (UINT64) hr, desc.Width, desc.Height, static_cast<uint32_t>(desc.Format));
        return false;
    }
    LOG_DEBUG("DlssNr_Dx12::CreateBufferResource succeeded: Width: {}, Height: {}, Format: {}", desc.Width, desc.Height,
              static_cast<uint32_t>(desc.Format));
    _state->bufferState = state;
    return true;
}

void DlssNr_Dx12::SetBufferState(ID3D12GraphicsCommandList* cmdList, D3D12_RESOURCE_STATES state)
{
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    _state->lifetime.Record(cmdList);
    Shader_Dx12::SetBufferState(cmdList, state, _state->buffer, &_state->bufferState);
}

ID3D12Resource* DlssNr_Dx12::Buffer() { return _state->buffer; }
bool DlssNr_Dx12::CanRender() const { return _init && _state->buffer != nullptr; }

void DlssNr_Dx12::ReportPipelineSkip(const char* reason)
{
    if (reason == nullptr || _state == nullptr)
        return;
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    ResetAbortedInputHistory();
    _state->ReportSkipOnce(reason);
    if (_state->nr.reason == nullptr || _state->nr.reason[0] == '\0')
        _state->nr.reason = reason;
    _state->Publish();
}

bool DlssNr_Dx12::State::CanReadSeparateColor(ID3D12Resource* colour, ID3D12Resource* output,
                                              const DlssNrFrameInfo& frame) const
{
    const auto& cfg = *Config::Instance();
    if (!colour || !output || colour == output || !frame.ResolvedPostSrColor || frame.BeforeUpscale ||
        frame.FinishedPicture || frame.IndependentCommands || cfg.DlssNrPasses.value_or_default() != 1 ||
        cfg.DlssNrHoldFrame.value_or_default() || cfg.DlssNrDenoiseFirst.value_or_default() ||
        cfg.DlssNrDeferredDlss.value_or_default() || cfg.DlssNrResidualAcrossRr.value_or_default() ||
        cfg.DlssNrDetailReuse.value_or_default() || cfg.DlssNrFinishedPicture.value_or_default() ||
        cfg.DlssNrSpatialCompression.value_or_default())
        return false;
    const auto source = colour->GetDesc(), target = output->GetDesc();
    if (source.Width != target.Width || source.Height != target.Height || source.Format != target.Format ||
        (target.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && target.Format != DXGI_FORMAT_R32G32B32A32_FLOAT) ||
        source.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        target.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || source.DepthOrArraySize != 1 ||
        target.DepthOrArraySize != 1 || source.SampleDesc.Count != 1 || target.SampleDesc.Count != 1 ||
        source.MipLevels != 1 || target.MipLevels != 1 ||
        (source.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
        (target.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
        (target.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0)
        return false;
    const auto active = DlssNr::PostSrColorExtent(target, frame.OutputWidth, frame.OutputHeight,
                                                  { frame.ActiveColorWidth, frame.ActiveColorHeight });
    return active && active->width == target.Width && active->height == target.Height;
}

bool DlssNr_Dx12::Dispatch(ID3D12GraphicsCommandList* cmd, ID3D12Resource* colour, ID3D12Resource* depth,
                           ID3D12Resource* motion, ID3D12Resource* output, const DlssNrFrameInfo& frame,
                           ID3D12CommandQueue* queue)
{
    std::lock_guard ownersLock(nrOwnersMutex);
    ActivateNrOwner(this);
    std::lock_guard stateLock(_state->mutex);
    _state->ConsumeControls();
    struct Publish
    {
        State& s;
        ~Publish() { s.Publish(); }
    } publish { *_state };
    // Only a missed model input breaks its motion/history predecessor. A successful
    // evaluation advances history even when later composition fails; valid reuse also counts.
    struct ResetSkippedHistory
    {
        DlssNr_Dx12& shader;
        bool advanced = false;
        ~ResetSkippedHistory()
        {
            if (!advanced)
                shader.ResetAbortedInputHistory();
        }
    } history { *this };
    if (!_init || !cmd || !colour || !depth || !motion || !output)
        return false;
    auto info = frame;
    info.PipelineManagedStates = true;
    info.PrivateColorCopy = true;
    if (!info.RenderSubrectWidth)
        info.RenderSubrectWidth = info.Width;
    if (!info.RenderSubrectHeight)
        info.RenderSubrectHeight = info.Height;
    // Keep the upscaler's existing private destination. Reading it directly avoids
    // prefill without changing producer/guide aliasing or any model/shader work.
    const bool separateColor = _state->CanReadSeparateColor(colour, output, info);
    if (colour != output && !separateColor)
    {
        const auto source = colour->GetDesc(), target = output->GetDesc();
        if (source.Width != target.Width || source.Height != target.Height || source.Format != target.Format)
            return false;
        const auto copyExtent =
            info.BeforeUpscale
                ? std::optional<DlssNr::ColorExtent> { DlssNr::ColorExtent { (unsigned) target.Width, target.Height } }
                : DlssNr::PostSrColorExtent(target, info.OutputWidth, info.OutputHeight,
                                            { info.ActiveColorWidth, info.ActiveColorHeight });
        if (!copyExtent)
            return false;
        const auto transitionColor = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            if (info.BeforeUpscale && source.MipLevels != 1)
                DlssNr::TransitionActiveColor(cmd, colour, before, after);
            else
                _state->Barrier(cmd, colour, before, after);
        };
        transitionColor(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        _state->Barrier(cmd, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        DlssNr::CopyActiveColor(cmd, output, colour, *copyExtent);
        transitionColor(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        _state->Barrier(cmd, output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    const auto before = _state->nr.successfulDispatches;
    bool evaluatedModel = false;
    _state->Run(cmd, separateColor ? colour : output, depth, motion, output, info, queue, &evaluatedModel,
                separateColor);
    const bool composed = _state->nr.successfulDispatches != before;
    history.advanced = evaluatedModel || composed;
    return composed;
}

void DlssNr_Dx12::BeginInputHold(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* params,
                                 const D3D12_RESOURCE_STATES* inputStates)
{
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard lock(_state->mutex);
    _state->BeginInputHold(cmd, params, inputStates);
}

void DlssNr_Dx12::EndInputHold(NVSDK_NGX_Parameter* params)
{
    std::lock_guard lock(_state->mutex);
    _state->inputHold.parameters.Restore(params);
}

bool DlssNr_Dx12::ProcessSeam(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* params, bool beforeUpscale,
                              ID3D12CommandQueue* queue, bool rayReconstruction, unsigned long long submissionEpoch,
                              bool interop, uint32_t featureFlags, DlssNr::ColorExtent featureExtent)
{
    std::lock_guard ownersLock(nrOwnersMutex);
    ActivateNrOwner(this);
    std::lock_guard stateLock(_state->mutex);
    _state->ConsumeControls();
    _state->featureFlags = featureFlags;
    if (beforeUpscale)
        _state->featureExtent = featureExtent;
    auto& cfg = *Config::Instance();
    // Both seams reach this scheduler; ordinary passes remain in the shared shader pipeline.
    const auto placement = DlssNr::ResolvePlacement(
        cfg.DlssNrRunBeforeSr.value_or_default(), cfg.DlssNrDeferredDlss.value_or_default(),
        cfg.DlssNrResidualAcrossRr.value_or_default(), cfg.DlssNrFinishedPicture.value_or_default());
    const bool special = placement.finished || placement.deferred;
    // Denoise first owns the ordinary seams in IFeature_Dx12; drop its private features when it is not the active mode.
    if (beforeUpscale)
    {
        ++_state->sourceSequence;
        // This owner keeps its models and scratch across placements and bridge paths.
        // Only the user's explicit Off ages them. Native NR and host guards can force a volatile Off.
        const bool userDisabled =
            !cfg.DlssNrEnabled.value_or_default() && !cfg.DlssNrEnabled.value_for_config_or(false);
        _state->MaintainInactiveResources(userDisabled ? std::optional<uint64_t>(GetTickCount64()) : std::nullopt);
        _state->denoiseFirst.Idle(!special && !interop && DlssNr::OwnNrEnabled() &&
                                  cfg.DlssNrDenoiseFirst.value_or_default() &&
                                  DlssNr::CanRunBeforeUpscale_Dx12(params, _state->featureExtent));
    }
    if (special)
        _state->EvaluateInternal(cmd, params, beforeUpscale, queue, rayReconstruction, submissionEpoch, interop);
    else
    {
        if (_state->lastFinishedMode != 0)
        {
            _state->lastFinishedMode = 0;
            _state->nr.reset = true;
            if (_state->gpuTime)
                _state->gpuTime->ClearLast();
            if (_state->ngxTime)
                _state->ngxTime->ClearLast();
            _state->lastGpuTime.reset();
            _state->lastNgxTime.reset();
        }
        _state->late.Cancel();
        _state->deferredSr.Cancel();
    }
    _state->Publish();
    return special;
}
void DlssNr_Dx12::DiagnosePipeline(unsigned stage, ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* params,
                                   ID3D12Resource* color, uint32_t flags, bool rr, bool success)
{
    std::lock_guard ownersLock(nrOwnersMutex);
    std::lock_guard stateLock(_state->mutex);
    auto& state = *_state;
    if (stage == 0)
    {
        state.lifetime.Collect();
        static bool previousGameplay = false, previousPhoto = false;
        static unsigned runs = 0;
        DWORD foregroundProcess = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &foregroundProcess);
        const bool control = foregroundProcess == GetCurrentProcessId() && (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool gameplay = control && (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
        const bool photo = control && (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
        const char* label = gameplay && !previousGameplay ? "gameplay"
                            : photo && !previousPhoto     ? "photomode"
                                                          : nullptr;
        previousGameplay = gameplay;
        previousPhoto = photo;
        if (label && !state.pipelineCaptureRemaining && !nrCaptureOutstanding)
        {
            if (runs >= 2)
                LOG_WARN("NR pipeline capture: two-run limit reached; restart to capture again");
            else
            {
                ++runs;
                SYSTEMTIME time {};
                GetLocalTime(&time);
                char folder[100];
                std::snprintf(folder, sizeof(folder), "%04u%02u%02u-%02u%02u%02u-%03u-%s-%u", time.wYear, time.wMonth,
                              time.wDay, time.wHour, time.wMinute, time.wSecond, time.wMilliseconds, label, runs);
                state.pipelineCaptureDirectory = Util::DllPath().parent_path() / "nr-pipeline-captures" / folder;
                state.pipelineCaptureRemaining = 4;
                LOG_INFO("NR pipeline capture armed: {} (four frames)", state.pipelineCaptureDirectory.string());
            }
        }
        if (!state.pipelineCaptureRemaining || state.pipelineCapture)
            return;
        auto job = std::make_unique<DlssNr::PipelineCaptureFrame>();
        if (!job->Init(_device))
        {
            state.pipelineCaptureRemaining = 0;
            LOG_ERROR("NR pipeline capture allocation failed");
            return;
        }
        job->directory = state.pipelineCaptureDirectory / std::to_string(4 - state.pipelineCaptureRemaining);
        job->metadata << "stage_semantics before_nr=scene_linear_input after_nr=NR_composed_RR_input "
                         "after_rr=upscaler_output_before_postprocessing\n"
                      << "game_frame " << ::State::Instance().frameCount << " command_list " << cmd << " parameters "
                      << params << " rr " << rr << " feature_flags " << flags << '\n';
        const auto& cfg = *Config::Instance();
        job->metadata << "nr_passes " << cfg.DlssNrPasses.value_or_default() << " working_scale "
                      << cfg.DlssNrWorkingScale.value_or_default() << " nr_history_reset " << state.nr.reset << " hold "
                      << cfg.DlssNrHoldFrame.value_or_default() << '\n';
        for (const char* key :
             { NVSDK_NGX_Parameter_Reset, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width,
               NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, NVSDK_NGX_Parameter_OutWidth,
               NVSDK_NGX_Parameter_OutHeight, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X,
               NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X,
               NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y })
        {
            unsigned value = 0;
            auto result = params->Get(key, &value);
            job->metadata << key << ' ' << value << " get_result " << unsigned(result) << '\n';
        }
        for (const char* key :
             { NVSDK_NGX_Parameter_MV_Scale_X, NVSDK_NGX_Parameter_MV_Scale_Y, NVSDK_NGX_Parameter_Jitter_Offset_X,
               NVSDK_NGX_Parameter_Jitter_Offset_Y, NVSDK_NGX_Parameter_DLSS_Pre_Exposure,
               NVSDK_NGX_Parameter_DLSS_Exposure_Scale, NVSDK_NGX_Parameter_FrameTimeDeltaInMsec })
        {
            float value = 0;
            auto result = params->Get(key, &value);
            job->metadata << key << ' ' << value << " get_result " << unsigned(result) << '\n';
        }
        // Record descriptors of optional RR inputs without assuming their presence.
        for (const char* key : { "DLSS.Input.DiffuseAlbedo", "DLSS.Input.SpecularAlbedo", "GBuffer.Normals",
                                 "GBuffer.Roughness", "MotionVectorsReflection", "DLSSD.SpecularHitDistance",
                                 "DLSS.Input.ColorBeforeParticles", "DLSSD.DiffuseHitDistance" })
        {
            auto* resource = state.GetResource(params, key, key);
            job->metadata << key << " resource " << resource;
            if (resource)
            {
                auto desc = resource->GetDesc();
                job->metadata << " width " << desc.Width << " height " << desc.Height << " format " << desc.Format;
            }
            job->metadata << '\n';
        }
        state.pipelineCapture = job.release();
        ++nrCaptureOutstanding;
        state.lifetime.Record(cmd);
        const auto inputs = DlssNr::ResolveInputStates_Dx12(false);
        state.pipelineCapture->Copy(cmd, _device, "before_nr", color, inputs.color);
        state.pipelineCapture->Copy(cmd, _device, "motion",
                                    state.GetResource(params, NVSDK_NGX_Parameter_MotionVectors, "DLSSD.MotionVectors"),
                                    inputs.motion);
        state.pipelineCapture->Copy(cmd, _device, "depth",
                                    state.GetResource(params, NVSDK_NGX_Parameter_Depth, "DLSSD.Depth"), inputs.depth);
        state.pipelineCapture->Copy(
            cmd, _device, "exposure",
            state.GetResource(params, NVSDK_NGX_Parameter_ExposureTexture, "DLSSD.ExposureTexture"), inputs.exposure);
        return;
    }
    auto* job = state.pipelineCapture;
    if (!job)
        return;
    job->metadata << "stage " << stage << " success " << success << '\n';
    if (stage == 1)
    {
        job->metadata << "nr_model_evaluated " << state.modelRunning << '\n';
        job->Copy(cmd, _device, "after_nr", color, DlssNr::ResolveInputStates_Dx12(false).color);
        return;
    }
    if (success)
        job->Copy(cmd, _device, "after_rr", color, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    job->End(cmd);
    state.pipelineCapture = nullptr;
    --state.pipelineCaptureRemaining;
    state.lifetime.Retire(
        [job]
        {
            if (job->Write())
                LOG_INFO("NR pipeline capture saved: {}", job->directory.string());
            else
                LOG_WARN("NR pipeline capture discarded or write failed: {}", job->directory.string());
            delete job;
            --nrCaptureOutstanding;
        });
}

void DlssNr_Dx12::ResetAbortedInputHistory()
{
    std::lock_guard lock(_state->mutex);
    _state->nr.reset = true;
    _state->reuse.cadence.Drop();
    _state->reuse.shownValid = false;
    if (_state->enlarger)
    {
        _state->enlarger->reset = true;
        _state->enlarger->motionHistory.Clear();
    }
}

void DlssNr_Dx12::ResetFinishedCommands(ID3D12CommandList* cmd)
{
    _descriptorSlots.ResetRecording(cmd);
    _state->FinishedPictureResetCommandList(cmd);
}
void DlssNr_Dx12::SubmitFinishedCommands(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    BeginFinishedCommands(count, lists).Complete(queue);
}
DlssNr::GpuSubmission DlssNr_Dx12::BeginFinishedCommands(UINT count, ID3D12CommandList* const* lists,
                                                         ID3D12CommandQueue* queue)
{
    auto state = _state->BeginFinishedPictureSubmission(count, lists, queue);
    auto descriptors = _descriptorSlots.BeginSubmission(count, lists);
    if (!state && !descriptors)
        return {};
    auto pending = std::make_shared<std::array<DlssNr::GpuSubmission, 2>>();
    (*pending)[0] = std::move(descriptors);
    (*pending)[1] = std::move(state);
    return DlssNr::GpuSubmission(
        [pending](ID3D12CommandQueue* queue)
        {
            // Descriptor children complete before parent retirement may release the codec.
            try
            {
                for (auto& child : *pending)
                    child.Complete(queue);
            }
            catch (...)
            {
                for (auto& child : *pending)
                    try
                    {
                        child.Complete(nullptr);
                    }
                    catch (...)
                    {
                    }
                throw;
            }
        });
}
void DlssNr_Dx12::QuarantineFinishedCommands(UINT count, ID3D12CommandList* const* lists)
{
    _state->QuarantineFinishedPictureSubmission(count, lists);
    _descriptorSlots.QuarantineSubmission(count, lists);
}
void DlssNr_Dx12::PrepareFinishedReplay(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    _state->PrepareFinishedPictureReplay(queue, count, lists);
}
bool DlssNr_Dx12::WaitFinished() { return _state->WaitForFinishedPicture(); }

bool DlssNr_Dx12::ResetStaleDx11Presentation()
{
    // Caller holds the NR owner lock. The old chain is only an identity here.
    auto& late = _state->late;
    if (!late.dx11PresentationGeneration || late.dx11PresentationGeneration == dx11PresentationGeneration.load())
        return false;
    if (late.presentationChain)
        late.Presentation(late.presentationChain, true);
    else
        late.Cancel();
    late.presentationChain = nullptr;
    late.presentationPaused = false;
    late.dx11PresentationGeneration = 0;
    return true;
}

void DlssNr_Dx12::BeginDx11Finished(ID3D12GraphicsCommandList* commands)
{
    std::lock_guard lock(_state->mutex);
    auto& late = _state->late;
    late.dx11Recording = commands;
    if (commands)
    {
        late.dx11BridgeOwner = true;
        return;
    }
    if (!late.dx11BridgeOwner || ResetStaleDx11Presentation())
        return;
    late.pendingDx11Frame = 0;
    late.dx11Swapchain = nullptr;
    for (auto& slot : late.slots)
    {
        if (!slot.dx11Bridge || !slot.pending)
            continue;
        if (slot.submitted)
            slot.pending = false;
        else
            slot.frame.OutputWidth = 0;
        late.reset = true;
    }
}

void DlssNr_Dx12::CompleteDx11Finished(ID3D12GraphicsCommandList* commands, ID3D12CommandQueue* queue,
                                       ID3D12Fence* fence, uint64_t value, bool executed, IDXGISwapChain* presentation,
                                       IUnknown* device, uint64_t presentationGeneration, uint64_t boundary)
{
    std::lock_guard lock(_state->mutex);
    auto& late = _state->late;
    if (!commands || late.dx11Recording != commands)
        return;
    late.dx11Recording = nullptr;
    ID3D12GraphicsCommandList* realCommands = nullptr;
    ID3D12CommandQueue* realQueue = nullptr;
    if (!Util::CheckForRealObject(__FUNCTION__, commands, (IUnknown**) &realCommands))
        realCommands = commands;
    if (queue && !Util::CheckForRealObject(__FUNCTION__, queue, (IUnknown**) &realQueue))
        realQueue = queue;

    bool retireRecording = !executed;
    for (auto& slot : late.slots)
    {
        if (!executed || !slot.dx11Bridge || slot.producer != realCommands || !slot.submitted || slot.quarantined ||
            slot.pendingSubmissions || !fence || !value || !realQueue || slot.producerQueue.Get() != realQueue ||
            !slot.producerLifetime.HasOpenRecording(commands) || !slot.producerLifetime.OrderedOn(realQueue))
            continue;
        retireRecording = true;

        // The bridge owns this recording, submits it once, and resets it before its next use.
        // The feature fence was signalled after all producer tracker signals. Keep both fences.
        slot.dx11SubmissionFence = fence;
        slot.dx11SubmissionValue = value;

        if (!presentation || !device || presentationGeneration != dx11PresentationGeneration.load() ||
            boundary != dx11PresentBoundary.load() || !slot.pending || !slot.frame.OutputWidth ||
            slot.serial != late.serial || !_state->sourceSequence ||
            slot.frame.SourceSequence != _state->sourceSequence)
            continue;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&late.dx11ApplicationDevice))))
            continue;

        static std::atomic<uint64_t> nextFrame { 0 };
        slot.dx11Frame = ++nextFrame;
        late.dx11Swapchain = presentation;
        late.dx11PresentationGeneration = presentationGeneration;
        late.pendingDx11Frame = slot.dx11Frame;
        late.dx11FrameBoundary = boundary;
    }
    if (retireRecording)
        ResetFinishedCommands(commands);
}

uint64_t DlssNr_Dx12::TakeDx11Finished(IDXGISwapChain* presentation, IUnknown* device, bool allowed, uint64_t boundary)
{
    std::lock_guard lock(_state->mutex);
    auto& late = _state->late;
    if (!late.dx11BridgeOwner)
        return 0;
    if (ResetStaleDx11Presentation())
        return 0;
    if (late.dx11Swapchain && late.dx11Swapchain != presentation)
        return 0;
    const auto frame = std::exchange(late.pendingDx11Frame, 0);
    late.dx11Swapchain = nullptr;
    Microsoft::WRL::ComPtr<IUnknown> deviceIdentity;
    allowed = allowed && device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&deviceIdentity))) &&
              deviceIdentity == late.dx11ApplicationDevice;
    return late.Presentation(presentation, !allowed) && allowed && late.dx11FrameBoundary + 1 == boundary ? frame : 0;
}
void DlssNr_Dx12::ApplyFinished(ID3D12Resource* picture, ID3D12CommandQueue* queue, DXGI_COLOR_SPACE_TYPE space,
                                bool gameFrameHandoff, IDXGISwapChain* presentation, uint64_t dx11Frame)
{
    std::lock_guard lock(_state->mutex);
    if (_state->late.dx11BridgeOwner &&
        (!dx11Frame || _state->late.dx11PresentationGeneration != dx11PresentationGeneration.load() ||
         _state->late.dx11FrameBoundary + 1 != dx11PresentBoundary.load()))
        return; // An internal FG callback may also visit this presentation.
    if (!Config::Instance()->DlssNrFinishedPicture.value_or_default() || !DlssNr::OwnNrEnabled() ||
        (!gameFrameHandoff &&
         (::State::Instance().externalFrameGeneration || ::State::Instance().activeFgOutput == FGOutput::DLSSG)))
        _state->late.Cancel();
    else if (picture && queue)
    {
        if (!presentation || _state->late.Presentation(presentation, false))
            _state->ApplyFinishedColor(picture, queue, space, gameFrameHandoff, dx11Frame);
    }
    _state->Publish();
}
void DlssNr_Dx12::PauseFinished(IDXGISwapChain* presentation)
{
    std::lock_guard lock(_state->mutex);
    _state->late.Presentation(presentation, true);
    _state->Publish();
}
void DlssNr_Dx12::ApplyFinishedDx11(IDXGISwapChain* swapchain, uint64_t dx11Frame)
{
    std::lock_guard lock(_state->mutex);
    if (_state->late.dx11PresentationGeneration == dx11PresentationGeneration.load() &&
        _state->late.dx11FrameBoundary + 1 == dx11PresentBoundary.load())
        _state->ApplyToFinishedPictureDx11(swapchain, dx11Frame);
    _state->Publish();
}
std::string DlssNr_Dx12::FinishedStatus() { return _state->FinishedPictureStatus(); }
std::string DlssNr_Dx12::DeferredStatus() { return _state->DeferredDlssStatus(); }
namespace DlssNr
{
void FinishedPictureResetCommandList(ID3D12CommandList* cmd)
{
    if (::State::Instance().isShuttingDown)
        return;
    std::lock_guard lock(nrOwnersMutex);
    NrNotificationScope notification;
    const auto owners = nrOwners;
    for (auto* owner : owners)
        owner->ResetFinishedCommands(cmd);
}
void FinishedPictureSubmitted(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    BeginFinishedPictureSubmission(count, lists).Complete(queue);
}
GpuSubmission BeginFinishedPictureSubmission(UINT count, ID3D12CommandList* const* lists,
                                             ID3D12CommandQueue* queue) noexcept
{
    if (::State::Instance().isShuttingDown)
        return {};
    try
    {
        std::lock_guard lock(nrOwnersMutex);
        NrNotificationScope notification;
        try
        {
            const auto owners = nrOwners;
            std::shared_ptr<std::vector<GpuSubmission>> pending;
            for (auto* owner : owners)
            {
                auto submission = owner->BeginFinishedCommands(count, lists, queue);
                if (!submission)
                    continue;
                if (!pending)
                    pending = std::make_shared<std::vector<GpuSubmission>>();
                pending->push_back(std::move(submission));
            }
            if (!pending)
                return {};
            return GpuSubmission(
                [pending](ID3D12CommandQueue* queue)
                {
                    std::lock_guard lock(nrOwnersMutex);
                    NrNotificationScope notification;
                    try
                    {
                        for (auto& submission : *pending)
                            submission.Complete(queue);
                    }
                    catch (...)
                    {
                        // Drain under the registry lock and notification scope: child cleanup
                        // can release NGX objects and re-enter queue/reset hooks.
                        for (auto& submission : *pending)
                            try
                            {
                                submission.Complete(nullptr);
                            }
                            catch (...)
                            {
                            }
                        throw; // Preserve the original failure; failed child pins stay quarantined.
                    }
                });
        }
        catch (...)
        {
            // The application still executes its batch. Cover the throwing and
            // unvisited owners before reset/retirement can acquire the registry.
            // Walk directly: allocating another snapshot would repeat the failure.
            for (auto* owner : nrOwners)
            {
                owner->PrepareFinishedReplay(queue, count, lists);
                owner->QuarantineFinishedCommands(count, lists);
            }
            throw;
        }
    }
    catch (...)
    {
        // This runs before the real ExecuteCommandLists call. Bookkeeping failure
        // must not prevent the application submission or cross the COM hook.
        try
        {
            LOG_ERROR("DLSS-NR submission preparation failed; matching ownership remains quarantined");
        }
        catch (...)
        {
        }
        return {};
    }
}
bool WaitForFinishedPicture()
{
    if (::State::Instance().isShuttingDown)
        return false;
    std::lock_guard lock(nrOwnersMutex);
    NrNotificationScope notification;
    bool ready = true;
    const auto owners = nrOwners;
    for (auto* owner : owners)
        ready = owner->WaitFinished() && ready;
    return ready;
}
static DXGI_COLOR_SPACE_TYPE ReadFinishedSpace(IDXGISwapChain* swapchain, ID3D12Resource* picture)
{
    auto space = picture->GetDesc().Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                                             : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    UINT size = sizeof(space);
    swapchain->GetPrivateData(FinishedColorSpaceKey, &size, &space);
    return space;
}
void ApplyToFinishedPicture(IDXGISwapChain* swapchain, ID3D12CommandQueue* queue)
{
    if (::State::Instance().isShuttingDown)
        return;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> chain;
    Microsoft::WRL::ComPtr<ID3D12Resource> picture;
    auto space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    const auto& config = *Config::Instance();
    const bool externalFgActive =
        ::State::Instance().externalFrameGeneration || ::State::Instance().activeFgOutput == FGOutput::DLSSG;
    // Swapchain calls must precede NR locks: FG Present can submit commands while holding its own lock.
    if (swapchain && queue && DlssNr::OwnNrEnabled() && config.DlssNrFinishedPicture.value_or_default() &&
        !externalFgActive)
    {
        if (StreamlinePicture::RenderQueue(swapchain) || FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&chain))) ||
            FAILED(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&picture))))
            return;
        space = ReadFinishedSpace(swapchain, picture.Get());
    }
    std::lock_guard lock(nrOwnersMutex);
    if (activeNrOwner)
        activeNrOwner->ApplyFinished(picture.Get(), queue, space);
}
static bool CanApplyDx11FinishedPicture(HWND window)
{
    const auto& state = ::State::Instance();
    if (!window || !Config::Instance()->DlssNrFinishedPicture.value_or_default() || !OwnNrEnabled() ||
        state.isShuttingDown || IdentifyGpu::getPrimaryGpu().usesDxvk || state.externalFrameGeneration ||
        state.activeFgNvngx != FGNvngxReplacement::None || state.activeFgOutput == FGOutput::DLSSG ||
        state.activeFgInput == FGInput::DLSSG || state.dlssgDetectedInterpolationCount > 1)
        return false;
    const auto foreground = GetForegroundWindow();
    const auto root = GetAncestor(window, GA_ROOTOWNER);
    return root && foreground && !IsIconic(window) && GetAncestor(foreground, GA_ROOTOWNER) == root;
}

void ApplyToDx11BridgePicture(IDXGISwapChain* swapchain, ID3D12Resource* picture, ID3D12CommandQueue* queue,
                              uint64_t dx11Frame, HWND window)
{
    if (!swapchain || !picture || !queue || !dx11Frame || !CanApplyDx11FinishedPicture(window))
        return;
    const auto space = ReadFinishedSpace(swapchain, picture);
    std::lock_guard lock(nrOwnersMutex);
    if (activeNrOwner)
        activeNrOwner->ApplyFinished(picture, queue, space, false, nullptr, dx11Frame);
}
void ApplyToStreamlinePicture(IDXGISwapChain* swapchain, ID3D12Resource* picture, ID3D12CommandQueue* queue)
{
    if (::State::Instance().isShuttingDown)
        return;
    if (!swapchain || !picture || !queue)
        return;
    const auto space = ReadFinishedSpace(swapchain, picture);
    std::lock_guard lock(nrOwnersMutex);
    if (activeNrOwner)
        activeNrOwner->ApplyFinished(picture, queue, space, true, swapchain);
}
void PauseStreamlinePicture(IDXGISwapChain* swapchain)
{
    if (::State::Instance().isShuttingDown || !swapchain)
        return;
    std::lock_guard lock(nrOwnersMutex);
    if (activeNrOwner)
        activeNrOwner->PauseFinished(swapchain);
}
uint64_t Dx11FinishedPresentationGeneration() { return dx11PresentationGeneration.load(); }

uint64_t Dx11FinishedEvaluationBoundary()
{
    dx11FinishedBridgeSeen.store(true, std::memory_order_release);
    return dx11PresentBoundary.load();
}

void InvalidateDx11FinishedPresentation() { ++dx11PresentationGeneration; }

uint64_t TakeDx11FinishedPicture(IDXGISwapChain* presentation, IUnknown* device, HWND window)
{
    if (!presentation || ::State::Instance().isShuttingDown || !dx11FinishedBridgeSeen.load(std::memory_order_acquire))
        return 0;
    // Count the app's real Present even before this evaluation activates an NR owner.
    const auto boundary = ++dx11PresentBoundary;
    const bool allowed = CanApplyDx11FinishedPicture(window);
    std::lock_guard lock(nrOwnersMutex);
    return activeNrOwner ? activeNrOwner->TakeDx11Finished(presentation, device, allowed, boundary) : 0;
}
void ApplyToFinishedPictureDx11(IDXGISwapChain* swapchain, uint64_t dx11Frame, HWND window)
{
    if (!dx11Frame || !CanApplyDx11FinishedPicture(window))
        return;
    std::lock_guard lock(nrOwnersMutex);
    if (activeNrOwner)
        activeNrOwner->ApplyFinishedDx11(swapchain, dx11Frame);
}
void FinishedPictureColorSpace(IDXGISwapChain* swapchain, DXGI_COLOR_SPACE_TYPE colorSpace)
{
    if (swapchain)
        swapchain->SetPrivateData(FinishedColorSpaceKey, sizeof(colorSpace), &colorSpace);
}
std::string FinishedPictureStatus()
{
    std::lock_guard lock(nrOwnersMutex);
    return activeNrOwner ? activeNrOwner->FinishedStatus() : "Waiting for a finished picture.";
}
std::string DeferredDlssStatus()
{
    std::lock_guard lock(nrOwnersMutex);
    return activeNrOwner ? activeNrOwner->DeferredStatus() : "not started";
}
std::string DenoiseFirstStatus()
{
    std::lock_guard lock(nrOwnersMutex);
    return activeNrOwner ? activeNrOwner->DenoiseStatus() : "not started";
}
bool Shutdown()
{
    if (::State::Instance().isShuttingDown)
        return false;
    const auto deadline = GetTickCount64() + 1000;
    do
    {
        {
            std::lock_guard lock(nrOwnersMutex);
            // Callbacks may retire a child codec. Defer owner destruction until traversal ends.
            {
                NrNotificationScope notification;
                for (auto& owner : RetiredNrOwners())
                    owner->FinishSubmitted();
            }
            if (nrOwners.empty())
                return true;
        }
        // Submission/reset hooks must be able to make progress while we drain.
        Sleep(1);
    } while (GetTickCount64() < deadline);
    LOG_WARN("NR shutdown deferred: owners or GPU recordings remain; keeping the NGX runtime alive");
    return false;
}
} // namespace DlssNr
