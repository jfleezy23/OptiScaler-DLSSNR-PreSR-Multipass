// CPU fault injection into mechanically extracted production methods and Run gates.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#define LOG_ERROR(...) ((void) 0)
#define LOG_WARN(...) ((void) 0)
#define LOG_INFO(...) ((void) 0)
using DXGI_FORMAT = unsigned;
constexpr DXGI_FORMAT DXGI_FORMAT_UNKNOWN = 0;
constexpr DXGI_FORMAT DXGI_FORMAT_R16G16B16A16_FLOAT = 10;
constexpr unsigned NVSDK_NGX_Result_Success = 1;
struct ID3D12Device
{
};
struct ID3D12GraphicsCommandList
{
};
struct D3D12_RESOURCE_DESC
{
    unsigned Width = 100, Height = 100;
    DXGI_FORMAT Format = 28;
};
enum D3D12_RESOURCE_STATES
{
    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
};
struct ID3D12Resource
{
    D3D12_RESOURCE_DESC desc;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_DESC GetDesc() const { return desc; }
};
struct OS_Dx12
{
    unsigned calls = 0;
    bool DispatchResources(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource* destination)
    {
        ++calls;
        ExpectDestination(destination);
        return true;
    }
    static void ExpectDestination(ID3D12Resource* destination)
    {
        if (!destination)
            std::abort();
    }
};
struct DlssNrFrameInfo
{
    bool BeforeUpscale = true, RayReconstruction = false;
    unsigned SubmissionEpoch = 1;
};
struct Config
{
    struct Scale
    {
        float value = 1.0f;
        float value_or_default() const { return value; }
    } DlssNrWorkingScale;
    static Config* Instance()
    {
        static Config config;
        return &config;
    }
};
namespace DlssNr
{
constexpr unsigned MaxPassCount = 3;
enum class Backend
{
    Dx12
};
struct StatusSnapshot
{
    bool running = false;
    std::string failureReason;
    std::optional<double> gpuTime;
    unsigned long long frames = 0;
    std::string spatialStatus;
    bool spatialActive = false;
    bool supersampleAllocationFailed = false;
    bool denoiseFirstFailed = false;
};
static StatusSnapshot published;
static unsigned retryRequests = 0;
static void PublishStatus(const void*, Backend, const StatusSnapshot& status) { published = status; }
[[maybe_unused]] static void RetryAfterFailure() { ++retryRequests; }
struct ColorExtent
{
    unsigned width, height;
};
} // namespace DlssNr
namespace ImGui
{
static unsigned warnings = 0, buttons = 0;
static bool pressed = false;
[[maybe_unused]] static void TextWrapped(const char*, ...) { ++warnings; }
[[maybe_unused]] static bool SmallButton(const char*)
{
    ++buttons;
    return pressed;
}
} // namespace ImGui
static unsigned PassSettings(const Config&, unsigned) { return 0; }
static unsigned checks = 0, failures = 0;
static const char* scenario = "";
static void Expect(bool value, const char* message)
{
    ++checks;
    if (!value)
    {
        ++failures;
        std::printf("FAIL [%s]: %s\n", scenario, message);
    }
}

struct DlssNr_Dx12
{
    struct State
    {
        struct Model
        {
            bool feature = false;
            unsigned prepares = 0, retries = 0;
            bool HasFeature() const { return feature; }
            void RetryAfterFailure()
            {
                feature = false;
                ++retries;
            }
            void Release() { feature = false; }
            unsigned Prepare(ID3D12GraphicsCommandList*, ID3D12Device*, unsigned, unsigned, unsigned, unsigned,
                             bool* ready)
            {
                ++prepares;
                feature = true;
                *ready = true;
                return NVSDK_NGX_Result_Success;
            }
        };
        struct Surfaces
        {
            ID3D12Resource *output = nullptr, *passScratch = nullptr, *passClamp = nullptr;
            ID3D12Resource *colorCopy = nullptr, *hdrCopy = nullptr, *colorSmall = nullptr;
            ID3D12Resource *outputNative = nullptr, *activeColor = nullptr;
            bool outputNativeFailed = false;
        };
        struct CachedSurfaces : Surfaces
        {
            DXGI_FORMAT modelFormat = DXGI_FORMAT_UNKNOWN, nativeFormat = DXGI_FORMAT_UNKNOWN;
            unsigned width = 0, height = 0, workWidth = 0, workHeight = 0;
        };
        struct Nr : Surfaces
        {
            struct Layout
            {
                bool requested = false, active = false;
                std::string reason;
                unsigned ordinaryW = 0, ordinaryH = 0, modelW = 0, modelH = 0;
            } spatialLayout;
            CachedSurfaces altSurfaces;
            std::array<Model, DlssNr::MaxPassCount> models;
            std::array<bool, DlssNr::MaxPassCount> passCreateFailed {};
            std::array<unsigned, DlssNr::MaxPassCount> builtSettings {};
            unsigned width = 0, height = 0, workWidth = 0, workHeight = 0;
            bool beforeUpscale = false, rayReconstruction = false, reset = false;
            bool passScratchFailed = false, failed = false, spatialFallback = false, spatialActive = false;
            const char *reason = "", *spatialFallbackReason = "";
            ID3D12Resource *spatialProxyNative = nullptr, *spatialAnswerNative = nullptr;
            ID3D12Resource *exposureMeter = nullptr, *exposure = nullptr, *heldColor = nullptr;
            ID3D12Resource *depthClone = nullptr, *motionClone = nullptr;
            bool spatialSignatureValid = false, exposureReadable = false, heldActive = false;
            OS_Dx12* superDown = nullptr;
        } nr;
        struct Private
        {
            struct Generation
            {
                bool failed = false;
            };
            std::unique_ptr<Generation> current;
            void ReleaseResources() {}
        } deferredSr, denoiseFirst;
        std::recursive_mutex mutex;
        std::string enlargementStatus;
        bool modelRunning = false, failWorkInput = false, failPassScratch = false;
        unsigned shader = 0;
        unsigned long long frames = 0;
        unsigned allocations = 0, workInputAttempts = 0, evaluations = 0;
        unsigned effectivePasses = 0;
        std::vector<std::unique_ptr<ID3D12Resource>> owned;
        unsigned nativeAttempts = 0, failNativeFormat = 0;
        OS_Dx12 downscaler;
        ID3D12Resource *selectedProxy = nullptr, *selectedAnswer = nullptr;
        struct Lifetime
        {
            void Collect() {}
            template <class F> void Retire(F destroy) { destroy(); }
        } lifetime;
        struct Capture
        {
            void release() {}
        } captureFrames;
        std::unique_ptr<int> gpuTime, ngxTime;
        std::optional<float> lastGpuTime, lastNgxTime;

        void ReleaseEnlarger() {}
        void ReleaseSpatialResources() {}
        void ReleaseSupersamplers() { nr.superDown = nullptr; }
        void ReleaseSurfacesIfFormatChanged(DXGI_FORMAT, DXGI_FORMAT);
        void ReleaseResources();
        void ParkNrResource(ID3D12Resource*& resource) { resource = nullptr; }
        void ReportSkipOnce(const char*) {}
        static const char* NgxResultName(unsigned) { return "fake runtime result"; }
        ID3D12Resource* CreateScratch(ID3D12Device*, DXGI_FORMAT format, unsigned width, unsigned height)
        {
            ++allocations;
            // The work-size output is allocated first; the later input allocation is distinct.
            const bool workInput = nr.output && nr.colorCopy && nr.hdrCopy && width == nr.workWidth &&
                                   height == nr.workHeight && (width != nr.width || height != nr.height);
            if (workInput)
            {
                ++workInputAttempts;
                if (failWorkInput)
                    return nullptr;
            }
            if (failPassScratch && allocations == 4)
                return nullptr;
            const bool nativeTarget = nr.colorSmall && width == nr.width && height == nr.height;
            if (nativeTarget)
            {
                ++nativeAttempts;
                if (failNativeFormat == format || failNativeFormat == 999)
                    return nullptr;
            }
            owned.push_back(std::make_unique<ID3D12Resource>());
            owned.back()->desc = { width, height, format };
            return owned.back().get();
        }
        bool PrepareRunModels(ID3D12GraphicsCommandList*, ID3D12Device*, const DlssNrFrameInfo&,
                              const D3D12_RESOURCE_DESC&, DlssNr::ColorExtent, DlssNr::ColorExtent, float, unsigned,
                              bool);
        bool TuningMatchesFeature(const Config&, unsigned);
        void RetryAfterFailure();
        void Publish();
        static void Barrier(ID3D12GraphicsCommandList*, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                            D3D12_RESOURCE_STATES after)
        {
            Expect(resource && resource->state == before, "optional downsample barrier must match current state");
            if (resource)
                resource->state = after;
        }
        void SelectResolve(ID3D12GraphicsCommandList* cmdList, float workScale, bool spatial)
        {
            bool superDownOk = false;
            ID3D12Resource* ordinaryProxy = nr.colorSmall ? nr.colorSmall : nr.colorCopy;
            ID3D12Resource* ordinaryAnswer = nr.output;
            if (false)
            {
            } // The preceding production branch handles packed spatial mode.
#include "run-optional-resolve.inc"
            selectedProxy = resolveProxy;
            selectedAnswer = resolveAnswer;
            // The real Run tail restores a successfully used target to its resting UAV state.
            if (superDownOk)
                nr.outputNative->state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }

        void Frame(unsigned workWidth, unsigned workHeight, float workScale, bool spatial = false,
                   unsigned requestedPasses = 1, unsigned format = 28, bool beforeUpscale = true,
                   unsigned nativeWidth = 100, unsigned nativeHeight = 100)
        {
            ID3D12Device deviceObject;
            ID3D12GraphicsCommandList commands;
            ID3D12Resource image;
            auto* cmdList = &commands;
            auto* device = &deviceObject;
            auto *colour = &image, *depth = &image, *motion = &image, *output = &image;
            bool evaluated = false;
            bool* evaluatedModel = &evaluated;
#include "run-admission.inc"
            (void) cfg;
            DlssNrFrameInfo frame;
            frame.BeforeUpscale = beforeUpscale;
            const D3D12_RESOURCE_DESC desc { nativeWidth, nativeHeight, format };
            const unsigned width = nativeWidth, height = nativeHeight;
            const unsigned modelWidth = workWidth, modelHeight = workHeight;
#include "run-preparation.inc"
            // Encoding/NGX evaluation are CPU boundary counters, not GPU execution.
            ++evaluations;
            effectivePasses = nr.passScratch ? requestedPasses : 1;
            modelRunning = true;
            nr.spatialActive = spatial;
            Config::Instance()->DlssNrWorkingScale.value = workScale;
            nr.superDown = &downscaler;
            SelectResolve(cmdList, workScale, spatial);
        }
    };
};
#include "production-methods.inc"

static void RenderRunningFallback(bool vulkan = false)
{
    const auto& dx12 = DlssNr::published;
    (void) dx12;
    (void) vulkan;
#include "menu-running-fallback.inc"
}

static void OptionalRetryVisibility()
{
    scenario = "optional fallback status and reachable Retry";
    DlssNr_Dx12::State state;
    state.failNativeFormat = 28;
    state.Frame(150, 150, 1.5f);
    state.Publish();
    Expect(DlssNr::published.running && DlssNr::published.supersampleAllocationFailed,
           "running NR must publish optional fallback without reporting global failure");
    ImGui::buttons = ImGui::warnings = DlssNr::retryRequests = 0;
    ImGui::pressed = false;
    RenderRunningFallback();
    Expect(ImGui::buttons == 1 && ImGui::warnings == 1 && DlssNr::retryRequests == 0,
           "running optional fallback must offer Retry without automatically requesting it");
    ImGui::pressed = true;
    RenderRunningFallback();
    Expect(DlssNr::retryRequests == 1, "clicking running-fallback Retry must queue the existing control request");
    ImGui::pressed = false;
    ImGui::buttons = ImGui::warnings = 0;
    RenderRunningFallback(true);
    Expect(ImGui::buttons == 0 && ImGui::warnings == 0,
           "native Vulkan must not offer a DX12 optional allocation Retry");
    state.failNativeFormat = 0;
    state.RetryAfterFailure();
    state.Frame(150, 150, 1.5f);
    state.Publish();
    RenderRunningFallback();
    Expect(DlssNr::published.running && !DlssNr::published.supersampleAllocationFailed && ImGui::buttons == 0,
           "recovered optional allocation must clear running-fallback warning and Retry");
    state.nr.outputNativeFailed = true;
    state.nr.spatialActive = true;
    state.Publish();
    Expect(!DlssNr::published.supersampleAllocationFailed, "inactive ordinary latch must not warn in spatial mode");
    state.nr.spatialActive = false;
    Config::Instance()->DlssNrWorkingScale.value = 1.0f;
    state.Publish();
    Expect(!DlssNr::published.supersampleAllocationFailed, "inactive supersample latch must not warn at native scale");
}

static void FailedWorkingInput(unsigned work, float scale)
{
    scenario = scale < 1.0f ? "reduced allocation failure" : "supersampled allocation failure";
    DlssNr_Dx12::State state;
    state.failWorkInput = true;
    state.Frame(work, work, scale);
    Expect(state.nr.failed, "required work input failure must latch NR failure");
    Expect(state.nr.reason && state.nr.reason[0], "failure must expose an actionable status for Retry");
    Expect(state.nr.models[0].prepares == 0, "missing work input must prevent NGX model preparation");
    Expect(state.evaluations == 0, "missing work input must prevent downstream encoding/evaluation");
    Expect(state.workInputAttempts == 1, "initial failure must try the required input once");
    const unsigned attempts = state.allocations;
    for (unsigned i = 0; i < 8; ++i)
        state.Frame(work, work, scale);
    Expect(state.allocations == attempts && state.workInputAttempts == 1,
           "stable failure must not retry allocation on later frames");
    Expect(state.evaluations == 0, "later failed frames must remain bypassed");
    state.failWorkInput = false;
    state.Frame(work, work, scale);
    Expect(state.evaluations == 0, "restored allocator must not bypass the explicit Retry contract");
    state.RetryAfterFailure();
    Expect(!state.nr.failed && state.nr.reset, "explicit Retry must clear failure and reset history");
    state.Frame(work, work, scale);
    Expect(state.nr.colorSmall != nullptr && state.workInputAttempts == 2,
           "Retry must allocate the previously missing resized input");
    Expect(state.evaluations == 1 && state.nr.models[0].prepares == 1,
           "Retry must resume downstream work only after successful allocation");
    const unsigned recoveredAttempts = state.allocations;
    state.Frame(work, work, scale);
    Expect(state.allocations == recoveredAttempts && state.evaluations == 2,
           "successful subsequent frames must reuse existing textures");
}

static void OptionalNativeFailure()
{
    scenario = "optional native target failure";
    DlssNr_Dx12::State state;
    state.failNativeFormat = 28;
    state.Frame(150, 150, 1.5f);
    Expect(!state.nr.failed && state.evaluations == 1 && state.nativeAttempts == 1,
           "optional failure must keep NR active after one allocation attempt");
    Expect(state.selectedAnswer == state.nr.output && state.selectedProxy == state.nr.colorSmall,
           "optional failure must retain the actual ordinary shader-resolve pair");
    Expect(state.downscaler.calls == 0, "missing optional target must never reach the downscaler");
    for (unsigned i = 0; i < 8; ++i)
        state.Frame(150, 150, 1.5f);
    Expect(state.nativeAttempts == 1 && state.evaluations == 9 && !state.nr.failed,
           "stable optional failure must suppress retries without suppressing NR");
    state.failNativeFormat = 0;
    state.Frame(150, 150, 1.5f);
    Expect(state.nativeAttempts == 1 && state.selectedAnswer == state.nr.output,
           "restored allocator alone must not repeatedly reopen the optional attempt");
    state.RetryAfterFailure();
    state.Frame(150, 150, 1.5f);
    Expect(state.nativeAttempts == 2 && state.nr.outputNative && state.selectedAnswer == state.nr.outputNative,
           "explicit Retry must restore the optional filtered resolve after allocation succeeds");
    const auto attempts = state.allocations;
    state.Frame(150, 150, 1.5f);
    Expect(state.allocations == attempts && state.selectedAnswer == state.nr.outputNative,
           "successful optional target must remain reused");
}

static void OptionalFormatCache()
{
    scenario = "failed format and healthy alternate format";
    DlssNr_Dx12::State state;
    state.failNativeFormat = 28;
    state.Frame(150, 150, 1.5f);
    const auto retries = state.nr.models[0].retries;
    state.Frame(150, 150, 1.5f, false, 1, 10);
    Expect(state.nr.outputNative && state.nativeAttempts == 2,
           "another format must not inherit the first format's allocation failure");
    auto* healthy = state.nr.outputNative;
    for (unsigned i = 0; i < 12; ++i)
    {
        state.Frame(150, 150, 1.5f, false, 1, 28);
        Expect(state.nr.outputNative == nullptr && state.selectedAnswer == state.nr.output,
               "failed cached format must retain ordinary resolve");
        state.Frame(150, 150, 1.5f, false, 1, 10);
        Expect(state.nr.outputNative == healthy && state.selectedAnswer == healthy,
               "healthy cached format must retain its existing optional target");
    }
    Expect(state.nativeAttempts == 2, "format bouncing must not reopen a failed cached allocation");
    Expect(state.nr.models[0].retries == retries && state.modelRunning,
           "format bouncing must not destroy model features or stop NR");
    state.failNativeFormat = 0;
    state.RetryAfterFailure(); // Format28 is currently cached, not active.
    state.Frame(150, 150, 1.5f, false, 1, 28);
    Expect(state.nativeAttempts == 3 && state.nr.outputNative,
           "explicit Retry must also clear the inactive cached failure");

    scenario = "both cached formats failed";
    DlssNr_Dx12::State both;
    both.failNativeFormat = 999;
    both.Frame(150, 150, 1.5f, false, 1, 28);
    both.Frame(150, 150, 1.5f, false, 1, 10);
    for (unsigned i = 0; i < 8; ++i)
    {
        both.Frame(150, 150, 1.5f, false, 1, 28);
        both.Frame(150, 150, 1.5f, false, 1, 10);
    }
    Expect(both.nativeAttempts == 2 && !both.nr.failed,
           "each failed cached format must remember its own one-shot attempt");
    both.failNativeFormat = 0;
    both.Frame(150, 150, 1.5f, false, 1, 26); // Evicts failed28, stashes failed10.
    Expect(both.nr.outputNative && both.nativeAttempts == 3,
           "uncached third format must receive a fresh allocation opportunity");
    both.Frame(150, 150, 1.5f, false, 1, 28);
    Expect(both.nr.outputNative && both.nativeAttempts == 4,
           "evicted failure must not poison newly allocated surfaces of that format");
}

static void OptionalRecoveryBoundaries()
{
    for (bool placement : { false, true })
    {
        scenario = placement ? "optional failure placement recovery" : "optional failure resize recovery";
        DlssNr_Dx12::State state;
        state.failNativeFormat = 999;
        state.Frame(150, 150, 1.5f);
        state.Frame(150, 150, 1.5f, false, 1, 10);
        state.failNativeFormat = 0;
        state.Frame(placement ? 150 : 180, placement ? 150 : 180, 1.5f, false, 1, 10, !placement, placement ? 100 : 120,
                    placement ? 100 : 120);
        Expect(state.nativeAttempts == 3 && state.nr.outputNative,
               "genuine resize or placement invalidation must reopen optional allocation");
        state.Frame(placement ? 150 : 180, placement ? 150 : 180, 1.5f, false, 1, 28, !placement, placement ? 100 : 120,
                    placement ? 100 : 120);
        Expect(state.nativeAttempts == 4 && state.nr.outputNative,
               "resize or placement must also invalidate the alternate format's failure");
    }
    scenario = "optional failure teardown recovery";
    DlssNr_Dx12::State state;
    state.failNativeFormat = 999;
    state.Frame(150, 150, 1.5f);
    state.Frame(150, 150, 1.5f, false, 1, 10);
    state.ReleaseResources();
    state.failNativeFormat = 0;
    state.Frame(150, 150, 1.5f, false, 1, 10);
    Expect(state.nativeAttempts == 3 && state.nr.outputNative,
           "teardown must reopen allocation for the former active format");
    state.Frame(150, 150, 1.5f, false, 1, 28);
    Expect(state.nativeAttempts == 4 && state.nr.outputNative, "teardown must also discard cached failures");
    DlssNr_Dx12::State fresh;
    fresh.Frame(150, 150, 1.5f);
    Expect(fresh.nativeAttempts == 1 && fresh.nr.outputNative,
           "fresh owner must have no inherited optional allocation failure");
}

int main()
{
    OptionalRetryVisibility();
    OptionalNativeFailure();
    OptionalFormatCache();
    OptionalRecoveryBoundaries();
    FailedWorkingInput(50, 0.5f);
    FailedWorkingInput(150, 1.5f);
    scenario = "new owner after failed owner";
    {
        DlssNr_Dx12::State failed;
        failed.failWorkInput = true;
        failed.Frame(75, 75, 0.75f);
        Expect(failed.nr.failed, "old owner must remain failed");
        DlssNr_Dx12::State fresh;
        fresh.Frame(75, 75, 0.75f);
        Expect(!fresh.nr.failed && fresh.evaluations == 1 && fresh.workInputAttempts == 1,
               "fresh owner must not inherit another owner's failure");
    }
    for (float scale : { 1.0f, 1.001f })
    {
        scenario = "native or rounded-native extent";
        DlssNr_Dx12::State state;
        state.failWorkInput = true;
        state.Frame(100, 100, scale);
        Expect(!state.nr.failed && state.evaluations == 1 && state.workInputAttempts == 0,
               "equal native/work extents must not require resized input");
        Expect(state.nr.colorSmall == nullptr, "native extent must not allocate colorSmall");
    }
    scenario = "spatial packed mode";
    {
        DlssNr_Dx12::State state;
        state.failWorkInput = true;
        state.Frame(50, 50, 0.5f, true);
        Expect(!state.nr.failed && state.evaluations == 1 && state.workInputAttempts == 0,
               "packed spatial mode must not require ordinary work input");
    }
    for (unsigned work : { 50u, 150u })
    {
        scenario = "successful scaled input";
        DlssNr_Dx12::State state;
        state.Frame(work, work, work == 50 ? 0.5f : 1.5f);
        Expect(!state.nr.failed && state.nr.colorSmall && state.evaluations == 1,
               "scaled successful path must remain admitted with resized input");
    }
    scenario = "multipass scratch fallback unchanged";
    {
        DlssNr_Dx12::State state;
        state.failPassScratch = true;
        state.Frame(100, 100, 1.0f, false, 2);
        Expect(!state.nr.failed && state.nr.passScratchFailed && state.effectivePasses == 1,
               "optional extra-pass allocation failure must retain ordinary one-pass fallback");
        const unsigned attempts = state.allocations;
        state.Frame(100, 100, 1.0f, false, 2);
        Expect(state.allocations == attempts && state.evaluations == 2,
               "optional multipass failure must remain latched without blocking pass one");
    }
    std::printf("%u checks, %u failures (CPU-only production allocation/cache/retry/resolve gates)\n", checks,
                failures);
    return failures ? 1 : 0;
}
