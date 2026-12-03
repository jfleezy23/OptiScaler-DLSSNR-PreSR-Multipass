#include "pch.h"

#include "DlssNr.h"
#include "DlssNr_OwnNr.h"
#include "DlssNr_GameNr.h"
#include "PassProfiles.h"
#include "DlssNrFeature_Vk.h"
#include "DlssNrFinished_Vk.h"
#include "DlssNr_PipelineUi.h"
#include "DlssNr_Upscaler.h"
#include "DlssNr_MenuSections.h"
#include "DlssNr_Placement.h"
#include "DlssNrDetailReusePolicy.h"
#include <Config.h>
#include <menu/menu_common.h>
#include <algorithm>
#include <cmath>

namespace DlssNr::MenuSections
{

static void RenderProfiles(Config* config)
{
    static char name[DlssNrProfiles::kMaxNameLength + 1] {};
    static std::string selected, status;
    ImGui::TextWrapped("Save NR appearance, lighting and processing routes. Load changes the current session; "
                       "use Save Settings to keep it in OptiScaler.ini.");
    ImGui::PushItemWidth(std::min(360.0f, ImGui::GetContentRegionAvail().x));
    ImGui::TextUnformatted("Saved NR profile");
    if (ImGui::BeginCombo("##NrSavedProfile", selected.empty() ? "Choose profile" : selected.c_str()))
    {
        const auto profiles = config->ListNrProfiles();
        for (const auto& profile : profiles)
            if (ImGui::Selectable(profile.c_str(), profile == selected))
                selected = profile;
        if (profiles.empty())
            ImGui::TextDisabled("No NR profiles saved.");
        ImGui::EndCombo();
    }
    ImGui::BeginDisabled(selected.empty());
    if (ImGui::Button("Load selected NR profile"))
    {
        if (config->LoadNrProfile(selected, status))
        {
            status = "Loaded " + selected + ". Revert restores NR settings from before this load.";
            RequestHistoryReset();
        }
    }
    if (ImGui::Button("Overwrite selected NR profile"))
        if (config->SaveNrProfile(selected, true, status))
            status = "Saved " + selected + ".";
    ImGui::EndDisabled();
    ImGui::TextUnformatted("New NR profile name");
    ImGui::InputText("##NrNewProfileName", name, sizeof(name));
    const auto clean = DlssNrProfiles::SanitiseName(name);
    ImGui::BeginDisabled(!clean);
    if (ImGui::Button("Save new NR profile"))
        if (config->SaveNrProfile(*clean, false, status))
        {
            selected = *clean;
            status = "Saved " + selected + ".";
        }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Up to 48 letters, digits, spaces, hyphens, underscores or dots. "
                          "Files are stored in NRProfiles beside OptiScaler.");
    ImGui::BeginDisabled(!config->CanRevertNrProfile());
    if (ImGui::Button("Revert last NR profile load"))
        if (config->RevertNrProfile(status))
        {
            status = "Restored NR settings from before the last profile load.";
            RequestHistoryReset();
        }
    ImGui::EndDisabled();
    if (!status.empty())
        ImGui::TextWrapped("%s", status.c_str());
    ImGui::PopItemWidth();
    ImGui::Separator();
}

static void RenderPlacement(Config* config)
{
    const bool enabled = OwnNrEnabled();
    const bool finishedPicture = config->DlssNrFinishedPicture.value_or_default();
    if (finishedPicture && enabled)
    {
        auto& state = State::Instance();
        if (state.swapchainApi == API::Vulkan)
            ImGui::TextWrapped("%s", DlssNr::FinishedVkStatus().c_str());
        else if (const auto feature = state.ReadCurrentFeatureMenu();
                 feature && (feature->api != API::DX12 ||
                             (feature->withDx12 && state.swapchainApi != API::DX11 &&
                              state.swapchainInteropApi != SwapchainInteropApi::Dx11wDx12)))
            ImGui::TextWrapped("This option needs DirectX 12 or a DirectX 11 upscaler marked w/Dx12.");
        else
            ImGui::TextWrapped("%s", DlssNr::FinishedPictureStatus().c_str());
    }

    const auto placement =
        ResolvePlacement(config->DlssNrRunBeforeSr.value_or_default(), config->DlssNrDeferredDlss.value_or_default(),
                         config->DlssNrResidualAcrossRr.value_or_default(), finishedPicture);
    if (placement.deferred)
    {
        ImGui::TextWrapped("Private upscale: %s", DlssNr::DeferredDlssStatus().c_str());
        ImGui::TextWrapped(finishedPicture ? "The game processes clean input through SR/RR and its effects. The "
                                             "separately upscaled NR edit is applied to the finished picture."
                                           : "The game processes clean input through SR/RR. The separately upscaled NR "
                                             "edit is applied after upscale.");
    }
}

static void RenderStatus(Config* config)
{
    const bool enabled = OwnNrEnabled();
    const bool finishedPicture = config->DlssNrFinishedPicture.value_or_default();
    const auto dx12 = ReadStatus(Backend::Dx12);
    const auto vk = ReadStatus(Backend::Vulkan);
    const bool vulkan = vk.running;

    // An existing model handle does not mean NR is enabled this frame.
    if (!enabled)
    {
        ImGui::TextDisabled("NR off.");
    }
    else if (!dx12.running && !vulkan)
    {
        const auto feature = State::Instance().ReadCurrentFeatureMenu();
        const bool nativeVk = feature && feature->api == API::Vulkan && !feature->withDx12;
        const auto& reason = nativeVk ? vk.failureReason : dx12.failureReason;

        if (!reason.empty())
        {
            ImGui::TextWrapped("%s", reason.c_str());
            ImGui::SameLine();

            if (nativeVk)
                ImGui::TextUnformatted("Restart the game to retry native Vulkan NR.");
            else if (ImGui::SmallButton("Retry"))
                DlssNr::RetryAfterFailure();

            if (reason.find("display resolution") != std::string::npos)
            {
                if (ImGui::Button("Switch to Pre-SR (Generate model before upscale)"))
                {
                    config->DlssNrRunBeforeSr = true;
                    DlssNr::RetryAfterFailure();
                }
            }
        }
        else if (feature && feature->api == API::DX11 && !feature->withDx12)
        {
            ImGui::TextWrapped("NR needs the D3D12 bridge on D3D11. Choose an upscaler marked w/Dx12 and restart.");
        }
        else if (nativeVk && ResolvePlacement(config->DlssNrRunBeforeSr.value_or_default(),
                                              config->DlssNrDeferredDlss.value_or_default(),
                                              config->DlssNrResidualAcrossRr.value_or_default(), finishedPicture)
                                 .deferred)
        {
            ImGui::TextWrapped("The private edit-upscale path requires DirectX 12 or its bridge. Disable separate edit "
                               "upscaling to use native Vulkan NR.");
        }
        else
            ImGui::TextUnformatted("Waiting for the upscaler to run.");
    }
    else
    {
        const auto ms = vulkan ? vk.gpuTime : dx12.gpuTime;

        // Hiding the edit keeps model evaluation running.
        const char* runSuffix = !config->DlssNrApplyModel.value_or_default() ? "  (model running, edit hidden)" : "";

        // Keep the running indicator green, using the theme's HDR-adjusted text brightness.
        const auto textColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
        ImGui::PushStyleColor(ImGuiCol_Text,
                              ImVec4(textColor.x * 0.55f, textColor.y * 0.80f, textColor.z * 0.55f, textColor.w));
        if (ms.has_value())
            ImGui::Text("Running%s - %.2f ms elapsed%s", vulkan ? " natively on Vulkan" : "", ms.value(), runSuffix);
        else if (vulkan)
            // Measured but not yet read: the first few frames are still in the query ring.
            ImGui::Text("Running natively on Vulkan - %llu frames%s", vk.frames, runSuffix);
        else
            ImGui::Text("Running.%s", runSuffix);
        ImGui::PopStyleColor();

        ImGui::SameLine();
        ImGui::TextDisabled("(?)");
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Time between the start and end of NR on the GPU, including delays while other work "
                              "runs.\nCompare FPS to check the effect on game performance.");

        if (!vulkan && dx12.supersampleAllocationFailed)
        {
            ImGui::TextWrapped("Optional supersampling target unavailable; NR continues using shader resolve.");
            if (ImGui::SmallButton("Retry"))
                DlssNr::RetryAfterFailure();
        }

        if (ms.has_value())
        {
            const auto& state = State::Instance();
            // The FG swapchain interval is between real game frames, not interpolated presents.
            // Native Vulkan has no DXGI timing, so use the existing overlay frame interval there.
            const double frameMs = state.swapchainApi == API::Vulkan
                                       ? (state.frameTimes.empty() ? 0.0 : state.frameTimes.back())
                                   : state.currentFG ? state.lastFGFrameTime
                                                     : state.presentFrameTime;
            PipelineUi::DrawTimingBar(ms.value(), frameMs);
        }
    }
}

} // namespace DlssNr::MenuSections

namespace DlssNr
{

static Placement ConfiguredPlacement(const Config& config)
{
    return ResolvePlacement(config.DlssNrRunBeforeSr.value_or_default(), config.DlssNrDeferredDlss.value_or_default(),
                            config.DlssNrResidualAcrossRr.value_or_default(), config.DlssNrFinishedPicture.value_or_default());
}

static const char* PlacementLabel(const Placement& placement, bool denoiseFirst)
{
    if (placement.finished)
        return placement.deferred ? "Before upscale, apply at present" : "Finished picture";
    if (placement.deferred)
        return "Before upscale, apply after upscale";
    if (denoiseFirst)
        return "Denoise first";
    return placement.beforeUpscale ? "Before upscale" : "After upscale";
}

static void RenderSetupSummary(const Config& config)
{
    // A horizontally scrollable page can report a content width larger than its visible child.
    const auto* draw = ImGui::GetWindowDrawList();
    auto* window = ImGui::GetCurrentWindow();
    const float measuredRight = window->DC.CursorMaxPos.x;
    const auto cursor = ImGui::GetCursorScreenPos();
    const float left = std::max(cursor.x, draw->GetClipRectMin().x);
    const float width = std::min(ImGui::GetContentRegionAvail().x, draw->GetClipRectMax().x - left);
    if (width <= 0.0f)
        return;
    ImGui::SetCursorScreenPos({ left, cursor.y });
    const bool wide = width >= 42.0f * ImGui::GetFontSize();
    if (!ImGui::BeginTable(wide ? "##NrSetupColumns" : "##NrSetupRows", wide ? 3 : 2,
                           ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoSavedSettings, { width, 0 }))
    {
        ImGui::SetCursorScreenPos(cursor);
        return;
    }

    const auto preset = Profiles::PassSettings(config, 0).preset;
    const auto model = GameNr::ModelName(preset);
    const unsigned passes = config.DlssNrPasses.value_or_default();
    const auto processing = std::format("{} pass{} at {}%", passes, passes == 1 ? "" : "es",
                                        lroundf(config.DlssNrWorkingScale.value_or_default() * 100.0f));
    const auto field = [wide](const char* label, const char* value)
    {
        ImGui::TableNextColumn();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", label);
        ImGui::PopStyleColor();
        if (!wide)
            ImGui::TableNextColumn();
        ImGui::TextWrapped("%s", value);
    };
    field("Pass 1 model preset", model.c_str());
    field("Planned placement", PlacementLabel(ConfiguredPlacement(config), config.DlssNrDenoiseFirst.value_or_default()));
    field("Passes and scale", processing.c_str());
    ImGui::EndTable();
    // This fixed readout fills the visible width. Only scrollable page controls determine horizontal extent.
    window->DC.CursorMaxPos.x = measuredRight;
}

void RenderMenu(Config* config, float menuResScale)
{
    using namespace MenuSections;
    if (GameNr::Active())
        ImGui::TextWrapped("%s", GameNrActiveMessage);
    if (DriverGate::Blocked())
        ImGui::TextWrapped("%s", DriverGate::UnsupportedDriverReason);
    const float available = ImGui::GetContentRegionAvail().x;
    const float toggleGap = ImGui::GetStyle().ItemSpacing.x;
    const bool pairedToggles = available >= ImGui::GetFontSize() * 32.0f;
    const float toggleWidth = pairedToggles ? (available - toggleGap) * 0.5f : available;
    const float toggleRight = ImGui::GetCursorPosX() + toggleWidth + toggleGap;
    bool enabled = OwnNrEnabled();
    ImGui::BeginDisabled(!OwnNrAllowed());
    if (PipelineUi::CheckboxWrapped("Enable Neural Rendering", &enabled, toggleWidth))
    {
        config->DlssNrEnabled = enabled;
        RequestHistoryReset();
        if (enabled && !config->DlssNrRunBeforeSr.has_value())
            config->DlssNrRunBeforeSr = true;
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip(GameNr::Active()        ? GameNrActiveMessage
                          : DriverGate::Blocked() ? DriverGate::UnsupportedDriverReason
                                                  : "Enable NR processing.");

    if (pairedToggles)
        ImGui::SameLine(toggleRight);
    bool applyModel = config->DlssNrApplyModel.value_or_default();
    if (PipelineUi::CheckboxWrapped("Apply model", &applyModel, toggleWidth))
        config->DlssNrApplyModel = applyModel;
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Show or hide the NR effect. The model still runs when hidden.\nDisable Enable Neural "
                          "Rendering to stop its GPU cost.");

    RenderStatus(config);
    ImGui::Separator();
    RenderSetupSummary(*config);

    if (!ImGui::BeginTabBar("##NrWorkspace", ImGuiTabBarFlags_FittingPolicyScroll | ImGuiTabBarFlags_TabListPopupButton | ImGuiTabBarFlags_DrawSelectedOverline))
        return;

    // A click in the optional pipeline diagram opens the same editor as its tab.
    auto* storage = ImGui::GetStateStorage();
    const auto targetKey = ImGui::GetID("##DiagramTarget");
    const int requested = storage->GetInt(targetKey, -1);
    if (requested >= 0)
        storage->SetInt(targetKey, -1);
    const auto requestedFlags = [requested](PipelineUi::Section section)
    { return requested == (int) section ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None; };

    ImGui::PushItemWidth(std::min(220.0f * menuResScale, available * 0.42f));
    if (ImGui::BeginTabItem("Image", nullptr, requestedFlags(PipelineUi::Section::Blend)))
    {
        RenderBlend(config);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Model passes", nullptr, requestedFlags(PipelineUi::Section::Model)))
    {
        RenderModel(config);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Input", nullptr, requestedFlags(PipelineUi::Section::Input)))
    {
        RenderInput(config);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Pipeline"))
    {
        const auto feature = State::Instance().ReadCurrentFeatureMenu();
        const bool rayReconstruction = feature && feature->backend == Upscaler::DLSSD;
        bool finished = config->DlssNrFinishedPicture.value_or_default();
        auto placement = ConfiguredPlacement(*config);
        bool generateBefore = placement.beforeUpscale;
        const bool denoiseFirstOn = config->DlssNrDenoiseFirst.value_or_default();
        ImGui::BeginDisabled(placement.deferred || denoiseFirstOn);
        if (PipelineUi::CheckboxWrapped("Generate model before upscale", &generateBefore, toggleWidth))
        {
            config->DlssNrRunBeforeSr = generateBefore;
            config->DlssNrResidualAcrossRr = false;
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip(placement.deferred ? "The separate-edit path always generates before upscale."
                              : denoiseFirstOn   ? "Denoise first decides the placement while it is on."
                                                 : "Run NR before the game's upscaler, including RR.");

        if (PipelineUi::CheckboxWrapped("Apply NR to the finished picture", &finished, toggleWidth))
        {
            config->DlssNrFinishedPicture = finished;
            DlssNr::RetryAfterFailure();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "Apply NR after game effects and HUD. Early generation carries the edit through a separate upscaler.");

        placement = ConfiguredPlacement(*config);
        if (pairedToggles)
            ImGui::SameLine(toggleRight);
        bool deferred = placement.deferred;
        if (PipelineUi::CheckboxWrapped("Generate before upscale, apply after upscale", &deferred, toggleWidth))
        {
            config->DlssNrDeferredDlss = deferred;
            config->DlssNrResidualAcrossRr = false; // Clear the legacy alias when the unified option changes.
            if (deferred || finished)
                config->DlssNrRunBeforeSr = deferred;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "Keep the game's SR/RR input clean and upscale only the NR edit with a separate non-RR backend."
                "\nApply after upscale, or at presentation when finished-picture mode is enabled.");
        ImGui::Spacing();

        // Denoise first. Written for people who did not design it: what it does, what it costs, what each knob is.
        placement = ConfiguredPlacement(*config);
        const bool denoiseBlocked = placement.deferred || finished;
        {
            DlssNrDetailReuse::PolicyFacts reuseFacts;
            reuseFacts.enabled = true;
            reuseFacts.externalFg = DlssNrDetailReuse::FrameGenerationInUse();
            reuseFacts.beforeUpscale = placement.beforeUpscale;
            reuseFacts.finishedPicture = finished;
            reuseFacts.deferred = placement.deferred;
            reuseFacts.denoiseFirst = config->DlssNrDenoiseFirst.value_or_default();
            reuseFacts.spatial = config->DlssNrSpatialCompression.value_or_default();
            reuseFacts.vulkan = feature && (feature->api != API::DX12 || feature->withDx12);
            const char* reason = DlssNrDetailReuse::BlockReason(reuseFacts);
            int reuseMode = config->DlssNrDetailReuse.value_or_default()
                                ? (config->DlssNrDetailReuseInterval.value_or_default() >= 3 ? 2 : 1)
                                : 0;
            ImGui::BeginDisabled(reason != nullptr);
            if (ImGui::Combo("Reuse NR detail (experimental)", &reuseMode,
                             "Off\0Every other frame\0Every third frame\0"))
            {
                config->DlssNrDetailReuse = reuseMode != 0;
                config->DlssNrDetailReuseInterval = reuseMode == 2 ? 3u : 2u;
                RequestHistoryReset();
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip(
                    "%s",
                    reason
                        ? reason
                        : "Moves cached NR detail onto intervening frames using depth and motion.\n"
                          "Lower model cost, but fast motion can trail. Third-frame mode smooths model updates.\n"
                          "For native-resolution testing use a 1:1/DLAA hook and 100% Working Scale, with all FG off.");
            if (reason && config->DlssNrDetailReuse.value_or_default())
                ImGui::TextDisabled("Reuse suspended; NR runs every frame.");
        }
        bool denoiseFirst = config->DlssNrDenoiseFirst.value_or_default();
        ImGui::BeginDisabled(denoiseBlocked);
        if (PipelineUi::CheckboxWrapped("Denoise at native, then NR, then upscale", &denoiseFirst, toggleWidth))
            config->DlssNrDenoiseFirst = denoiseFirst;
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip(
                denoiseBlocked
                    ? "Turn off the separate-edit and finished-picture options first."
                    : "Runs the game's own upscaler once more at the render resolution (Ray Reconstruction if the game "
                      "uses it, otherwise DLSS) so NR is shown a clean, denoised, steady image instead of the noisy "
                      "jittered one.\nNR edits that image; the second step below decides how the edit reaches the "
                      "screen.\nNative DirectX 12 only. Costs an extra 1:1 pass; Private DLSS SR adds another pass.");
        if (denoiseFirst && !denoiseBlocked)
        {
            ScopedIndent denoiseIndent {};
            int step = std::clamp(config->DlssNrDenoiseFirstStep.value_or_default(), 0, 2);
            if (ImGui::Combo("Second step", &step,
                             "Game upscaler again, jitter zeroed\0Private DLSS SR, jitter zeroed\0Edit onto the raw "
                             "render, then the game upscaler\0"))
                config->DlssNrDenoiseFirstStep = step;
            HelpMarker(
                "Game upscaler again: the game's upscaler receives the NR'd clean image. Simple, but the second pass "
                "gets no real sub-pixel samples, so it can look softer than native.\n\n"
                "Private DLSS SR: the same, but a separate plain DLSS pass does the upscale and replaces the output. "
                "Keeps NR's edit out of Ray Reconstruction. The normal game upscale still runs, so this route adds "
                "both the 1:1 pass and private SR.\n\n"
                "Edit onto the raw render: only NR's change is taken from the clean image, lined up with the raw "
                "render's jitter and added onto it. The game's upscaler then sees real samples carrying the edit. "
                "Sharpest in theory; Ray Reconstruction may soften part of the edit.");
            if (step == 2)
            {
                int edit = config->DlssNrDenoiseFirstEdit.value_or_default() == 1 ? 1 : 0;
                if (ImGui::Combo("Edit as", &edit, "Difference (added)\0Ratio (multiplied)\0"))
                    config->DlssNrDenoiseFirstEdit = edit;
                HelpMarker("Ratio multiplies each raw pixel by NR / clean, so every noisy sample keeps its own hue "
                           "and only its brightness and tint move. Recommended.\nDifference adds NR - clean as an "
                           "absolute amount. On samples that came back dark that amount outweighs the sample, which "
                           "recolours them and roughly doubles the colour noise the upscaler receives.");
                if (edit == 1)
                {
                    bool fireflies = config->DlssNrDenoiseFirstFireflyGuard.value_or_default();
                    if (ImGui::Checkbox("Do not multiply fireflies", &fireflies))
                        config->DlssNrDenoiseFirstFireflyGuard = fireflies;
                    HelpMarker("A raw sample far brighter than the clean value is a path-tracing firefly, not a lit "
                               "pixel. Multiplying it by the ratio makes it brighter, and when the camera is still "
                               "the game's Ray Reconstruction can keep such sparkles in shadows. With this on, those "
                               "samples get the absolute change their pixel would have had instead. Turn off to "
                               "compare.");
                }

                bool shift = config->DlssNrDenoiseFirstShift.value_or_default();
                if (ImGui::Checkbox("Shift the edit by the frame's jitter", &shift))
                    config->DlssNrDenoiseFirstShift = shift;
                HelpMarker("The clean image sits on a steady pixel grid; the raw render is offset by a sub-pixel "
                           "jitter that changes every frame. Shifting the edit by that jitter lines the two up. "
                           "Turn off only to compare.");
                if (shift)
                {
                    bool flip = config->DlssNrDenoiseFirstFlipJitter.value_or_default();
                    if (ImGui::Checkbox("Flip the jitter direction", &flip))
                        config->DlssNrDenoiseFirstFlipJitter = flip;
                    HelpMarker("Engines disagree on which way the jitter value points. The wrong direction doubles "
                               "the misalignment instead of removing it. If edges look worse with the shift on than "
                               "off, flip this.");
                    int kernel = std::clamp(config->DlssNrDenoiseFirstKernel.value_or_default(), 0, 2);
                    if (ImGui::Combo("Edit resampling", &kernel, "Bilinear\0Catmull-Rom\0Lanczos 2\0"))
                        config->DlssNrDenoiseFirstKernel = kernel;
                    HelpMarker("How the edit is interpolated at the shifted position. Bilinear is soft and never "
                               "overshoots. Catmull-Rom is sharp with little overshoot. Lanczos 2 is the sharpest "
                               "and can ring around hard edges.");
                    bool clampEdit = config->DlssNrDenoiseFirstNeighbourhoodClamp.value_or_default();
                    if (ImGui::Checkbox("Clamp the edit to its neighbours", &clampEdit))
                        config->DlssNrDenoiseFirstNeighbourhoodClamp = clampEdit;
                    HelpMarker("Limits the interpolated edit to the range of the four nearest source pixels. Removes "
                               "ringing from the sharper kernels at the cost of a little sharpness.");
                }
            }
            ImGui::TextWrapped("Denoise first: %s", DlssNr::DenoiseFirstStatus().c_str());
            if (ReadStatus(Backend::Dx12).denoiseFirstFailed && ImGui::SmallButton("Retry##DenoiseFirst"))
                DlssNr::RetryAfterFailure();
            ImGui::Spacing();
        }

        // placement is current: nothing it depends on changes in the denoise-first block above.
        const bool nativePrivateVk = feature && feature->api == API::Vulkan && !feature->withDx12;
        if (placement.deferred && !nativePrivateVk)
        {
            int backend = (int) GetPrivateUpscaler(config->DlssNrPrivateUpscaler.value_or_default());
            if (ImGui::Combo("Private NR upscaler", &backend, "DLSS\0FSR 2.2\0FSR (FidelityFX)\0XeSS\0"))
                config->DlssNrPrivateUpscaler = backend;
            HelpMarker(
                "Upscales only the NR edit, with or without game RR. FSR (FidelityFX) and XeSS need their runtimes.");
        }

        RenderPlacement(config);
        if (ImGui::CollapsingHeader("Pipeline diagram"))
        {
            PipelineUi::View view;
            view.privateUpscaler =
                PrivateUpscalerName(GetPrivateUpscaler(config->DlssNrPrivateUpscaler.value_or_default()));
            view.enabled = OwnNrEnabled();
            view.applyModel = config->DlssNrApplyModel.value_or_default();
            view.passes = config->DlssNrPasses.value_or_default();
            view.scalePercent = (int) lroundf(config->DlssNrWorkingScale.value_or_default() * 100.0f);
            view.rayReconstruction = rayReconstruction;
            if (finished)
                view.route = placement.deferred ? PipelineUi::Route::FinishedBefore : PipelineUi::Route::Finished;
            else if (placement.deferred)
                view.route = PipelineUi::Route::Deferred;
            else
                view.route = placement.beforeUpscale ? PipelineUi::Route::Before : PipelineUi::Route::After;

            auto selected = PipelineUi::Section::Placement;
            PipelineUi::Draw(view, selected);
            if (selected != PipelineUi::Section::Placement)
                storage->SetInt(targetKey, (int) selected);
        }
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Inspect"))
    {
        RenderInspect(config);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Profiles"))
    {
        RenderProfiles(config);
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Startup"))
    {
        bool unlockGameNr = config->DlssNrUnlockGameNr.value_or_default();
        if (ImGui::Checkbox("Unlock native in-game NR (restart)", &unlockGameNr))
            config->DlssNrUnlockGameNr = unlockGameNr;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("For games with their own NVIDIA NR option. Game-owned NR replaces OptiScaler's NR "
                              "and bypasses our private lighting/composition. Opt-in per title; save and restart.");
        bool preload = config->DlssNrPreload.value_or_default();
        if (ImGui::Checkbox("Preload NR (restart)", &preload))
            config->DlssNrPreload = preload;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Load the NR runtime after successful NVIDIA NGX initialization. Reduces first-toggle "
                              "loading; model creation still waits for the game's parameters. Save and restart.");
        ImGui::EndTabItem();
    }
    ImGui::PopItemWidth();
    ImGui::EndTabBar();
}

} // namespace DlssNr
