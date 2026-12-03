#include "pch.h"
#include "FeatureProvider_Dx12.h"

#include "Util.h"
#include "Config.h"

#include "NVNGX_Parameter.h"

#include "upscalers/dlss/DLSSFeature_Dx12.h"
#include "upscalers/dlssd/DLSSDFeature_Dx12.h"
#include "upscalers/fsr2/FSR2Feature_Dx12.h"
#include "upscalers/fsr2_212/FSR2Feature_Dx12_212.h"
#include "upscalers/ffx/FFXFeature_Dx12.h"
#include "upscalers/xess/XeSSFeature_Dx12.h"
#include "FeatureProvider_Dx11.h"
#include <misc/IdentifyGpu.h>

bool FeatureProvider_Dx12::KeepNvidiaBackend(Upscaler upscaler)
{
    return (upscaler == Upscaler::DLSS || upscaler == Upscaler::DLSSD) && IdentifyGpu::getPrimaryGpu().dlssCapable;
}

void FeatureProvider_Dx12::ReleaseCreateParameters(ContextData<IFeature_Dx12>* contextData)
{
    if (contextData->createParams != nullptr && contextData->ownsCreateParams)
        TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D12_DestroyParameters());
    contextData->createParams = nullptr;
    contextData->ownsCreateParams = false;
}

void FeatureProvider_Dx12::FinishBackendChange(UINT handleId, ContextData<IFeature_Dx12>* contextData)
{
    auto& state = State::Instance();
    ReleaseCreateParameters(contextData);
    contextData->changeBackendCounter = 0;
    // A later UI request must survive completion of this older transition.
    state.changeBackend[handleId] = contextData->backendRequestGeneration != state.backendChangeGeneration;
    ClearCompletedBackendRequest();
}

void FeatureProvider_Dx12::ClearCompletedBackendRequest()
{
    auto& state = State::Instance();
    if (std::none_of(state.changeBackend.begin(), state.changeBackend.end(),
                     [](const auto& item) { return item.second; }))
        state.newBackend = Upscaler::Reset;
}

bool FeatureProvider_Dx12::GetFeature(Upscaler upscaler, UINT handleId, NVSDK_NGX_Parameter* parameters,
                                      std::unique_ptr<IFeature_Dx12>* feature)
{
    State& state = State::Instance();
    Config& cfg = *Config::Instance();
    auto primaryGpu = IdentifyGpu::getPrimaryGpu();
    ScopedSkipHeapCapture skipHeapCapture {};
    const bool keepNvidia = KeepNvidiaBackend(upscaler);
    const bool nativePathMissing = keepNvidia && ((upscaler == Upscaler::DLSS && !state.NVNGX_DLSS_Path.has_value()) ||
                                                  (upscaler == Upscaler::DLSSD && !state.NVNGX_DLSSD_Path.has_value()));

    switch (upscaler)
    {
    case Upscaler::XeSS:
        *feature = std::make_unique<XeSSFeatureDx12>(handleId, parameters);
        break;

    case Upscaler::FSR21:
        *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
        break;

    case Upscaler::FSR22:
        *feature = std::make_unique<FSR2FeatureDx12>(handleId, parameters);
        break;

    case Upscaler::FFX:
        *feature = std::make_unique<FFXFeatureDx12>(handleId, parameters);
        break;

    case Upscaler::DLSS:
        if (keepNvidia || (primaryGpu.dlssCapable && state.NVNGX_DLSS_Path.has_value()))
        {
            *feature = std::make_unique<DLSSFeatureDx12>(handleId, parameters);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
            upscaler = Upscaler::FSR21;
            break;
        }

    case Upscaler::DLSSD:
        if (keepNvidia || (primaryGpu.dlssCapable && state.NVNGX_DLSSD_Path.has_value()))
        {
            *feature = std::make_unique<DLSSDFeatureDx12>(handleId, parameters);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
            upscaler = Upscaler::FSR21;
            break;
        }

    default:
        *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
        upscaler = Upscaler::FSR21;
        break;
    }

    bool loaded = (*feature)->ModuleLoaded();
    if (keepNvidia && (!loaded || nativePathMissing))
    {
        // Keep the uninitialized wrapper's scalar creation metadata for an explicit retry/menu change.
        // It is never published as an active feature or evaluated after this failure.
        LOG_ERROR("Requested NVIDIA backend is unavailable; preserving DLSS selection without a substitute");
        return false;
    }

    if (!loaded)
    {
        // Fail after the constructor
        ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to FSR 2.1.2" });
        *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
        upscaler = Upscaler::FSR21;
        loaded = true; // Assuming the fallback always loads successfully
    }

    // DLSSD is stored in the config as DLSS
    if (upscaler == Upscaler::DLSSD)
        upscaler = Upscaler::DLSS;

    cfg.Dx12Upscaler = upscaler;

    return loaded;
}

bool FeatureProvider_Dx12::ChangeFeature(Upscaler upscaler, ID3D12Device* device, ID3D12GraphicsCommandList* cmdList,
                                         UINT handleId, NVSDK_NGX_Parameter* parameters,
                                         ContextData<IFeature_Dx12>* contextData)
{
    State& state = State::Instance();
    Config& cfg = *Config::Instance();

    if (!state.changeBackend[handleId])
        return false;

    if (contextData->changeBackendCounter == 0)
    {
        const bool dlssOnNonCapable = !IdentifyGpu::getPrimaryGpu().dlssCapable && upscaler == Upscaler::DLSS;
        // Reset recreates this context's actual type, including RR (stored as DLSS in the menu/config).
        if (upscaler == Upscaler::Reset)
            upscaler =
                contextData->feature ? contextData->feature->GetUpscalerType() : cfg.Dx12Upscaler.value_or_default();
        else if (dlssOnNonCapable)
            upscaler = cfg.Dx12Upscaler.value_or_default();
        contextData->pendingBackend = upscaler;
        contextData->keepNvidiaBackend = KeepNvidiaBackend(upscaler);
        contextData->backendRequestGeneration = state.backendChangeGeneration;
    }
    const auto target = contextData->pendingBackend;

    contextData->changeBackendCounter++;

    LOG_INFO("changeBackend is true, counter: {0}", contextData->changeBackendCounter);

    // first release everything
    if (contextData->changeBackendCounter == 1)
    {
        if (state.currentFG != nullptr && state.activeFgInput == FGInput::Upscaler)
        {
            state.fgChanged = true;
            state.clearCapturedHudlesses = true;
        }

        if (contextData->feature != nullptr)
        {
            LOG_INFO("changing backend to {}", UpscalerDisplayName(target));

            auto* dc = contextData->feature.get();
            // Use given params if using DLSS passthrough
            const bool isPassthrough = target == Upscaler::DLSSD || target == Upscaler::DLSS;

            ReleaseCreateParameters(contextData);
            contextData->createParams = isPassthrough ? parameters : GetNGXParameters(API::DX12, false);
            contextData->ownsCreateParams = !isPassthrough;
            contextData->createParams->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, dc->GetFeatureFlags());
            contextData->createParams->Set(NVSDK_NGX_Parameter_Width, dc->RenderWidth());
            contextData->createParams->Set(NVSDK_NGX_Parameter_Height, dc->RenderHeight());
            contextData->createParams->Set(NVSDK_NGX_Parameter_OutWidth, dc->DisplayWidth());
            contextData->createParams->Set(NVSDK_NGX_Parameter_OutHeight, dc->DisplayHeight());
            contextData->createParams->Set(NVSDK_NGX_Parameter_PerfQualityValue, dc->PerfQualityValue());

            dc = nullptr;

            state.ClearCurrentFeature(contextData->feature.get());

            Util::DelayedDestroy(std::move(contextData->feature));

            // LOG_DEBUG("sleeping before reset of current feature for 1000ms");
            // std::this_thread::sleep_for(std::chrono::milliseconds(1000));

            // contextData->feature.reset();
            // contextData->feature = nullptr;
        }
        else // Clean up state if no feature is set
        {
            LOG_ERROR("can't find handle {0} in Dx12Contexts!", handleId);

            FinishBackendChange(handleId, contextData);

            return false;
        }

        return true;
    }

    // create new feature
    if (contextData->changeBackendCounter == 2)
    {
        LOG_INFO("Creating new {} upscaler", UpscalerDisplayName(target));
        contextData->feature.reset();

        if (!GetFeature(target, handleId, contextData->createParams, &contextData->feature))
        {
            LOG_ERROR("Upscaler can't created");
            FinishBackendChange(handleId, contextData);
            return false;
        }

        return true;
    }

    // init feature
    if (contextData->changeBackendCounter == 3)
    {
        auto initResult = contextData->feature->Init(device, cmdList, contextData->createParams);

        contextData->changeBackendCounter = 0;

        if (!initResult)
        {
            LOG_ERROR("init failed with {0} feature", UpscalerDisplayName(target));

            if (contextData->keepNvidiaBackend)
            {
                // RR input can be undenoised. SR/FSR/XeSS is not an equivalent image-quality recovery.
                LOG_ERROR("NVIDIA recreation failed; no automatic vendor or denoiser substitution");
                FinishBackendChange(handleId, contextData);
                return false;
            }
            if (contextData->backendRequestGeneration != state.backendChangeGeneration)
            {
                // An older failed backend may not replace a newer explicit NVIDIA/UI request with its fallback.
                FinishBackendChange(handleId, contextData);
                return false;
            }
            ReleaseCreateParameters(contextData);

            if (target != Upscaler::DLSSD)
            {
                if (cfg.Dx12Upscaler == Upscaler::DLSS)
                {
                    state.newBackend = Upscaler::XeSS;
                    ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to XeSS" });
                }
                else
                {
                    state.newBackend = Upscaler::FSR21;
                    ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to FSR 2.1.2" });
                }
            }
            else
            {
                // Retry DLSSD
                state.newBackend = Upscaler::DLSSD;
            }

            state.changeBackend[handleId] = true;

            return false;
        }
        else
        {
            LOG_INFO("init successful for {0}, upscaler changed", UpscalerDisplayName(target));
            FinishBackendChange(handleId, contextData);
        }

        ReleaseCreateParameters(contextData);
    }

    // if initial feature can't be inited
    state.SetCurrentFeature(contextData->feature.get());

    if (state.currentFG != nullptr && state.activeFgInput == FGInput::Upscaler)
        state.currentFG->UpdateTarget();

    return true;
}
