#pragma once
#include "DlssNr_Dx12_ModelState.h"
#include <dlssnr/DlssNr_Placement.h>
#include <dlssnr/DlssNr_FinishedReady.h>
#include <dlssnr/PassProfiles.h>

#include <dlssnr/DlssNr_Exposure.h>
#include <gpu_time/Vitals.h>
#include <set>
#include <wrl/client.h>
#include <resource_tracking/ResTrack_Dx12.h>
#include <dlssnr/DlssNr_FinishedPictureBridge_Dx11.h>
#include <dlssnr/DlssNr_HoldParameters_Dx12.h>
#include <upscalers/ShaderPipeline_Dx12.h>

#include <dlssnr/DlssNr.h>

#include <dlssnr/DlssNr_Capture.h>
#include <dlssnr/DlssNr_PipelineCapture.h>
#include <dlssnr/DlssNr_Proxy.h>
#include <dlssnr/DlssNr_GpuLifetime.h>
#include <dlssnr/DlssNr_PrivateCreation.h>
#include <dlssnr/DlssNr_SuperiorPolicy.h>

#include "DlssNr_Dx12.h"
#include "DlssNr_ActiveColor.h"
#include "DlssNr_Upscaler_Dx12.h"
#include <dlssnr/DlssNr_Pipeline_Dx12.h>
#include "DlssNr_Guides.h"
#include "DlssNr_GuideCopy.h"
#include "DlssNr_SeamClock.h"
#include <dlssnr/DlssNrDetailReuse.h>
#include <dlssnr/DlssNrDetailReusePolicy.h>
#include "DlssNr_DetailReuseConstants.h"
#ifdef OPTISCALER_PRIVATE_LIGHTING_PROTOTYPE
#include <dlssnr/DlssNr_LightingHistory.h>
#include <dlssnr/DlssNr_LightingPolicy.h>
#endif

#include <Config.h>
#include <State.h>
#include <Util.h>

#include <proxies/NVNGX_Proxy.h>
#include <hooks/D3D12_Hooks.h>
#include <gpu_time/GpuTime_Dx12.h>
#include "DlssNr_GpuTime.h"

#include <mutex>
#include <algorithm>
#include <cstring>
#include "DlssNr_ResidualPair.h"
#include "../output_scaling/OS_Dx12.h"

using DlssNr::Profiles::Dx12PassSettings;

struct DlssNr_Dx12::State
{

    // NGX result names for diagnostics.
    const char* NgxResultName(unsigned int r);

    using NrState = DlssNr::Detail::ModelStateDx12;
    NrState nr;
    DlssNr::ColorExtent featureExtent {}; // Supplied by this owner's evaluating upscaler, not global feature state.
    DlssNr_Dx12& shader;
#ifdef OPTISCALER_PRIVATE_LIGHTING_PROTOTYPE
    struct LightingState
    {
        DlssNr::LightingHistoryDx12 history;
        Microsoft::WRL::ComPtr<ID3D12Device> supportDevice;
        std::array<std::optional<bool>, 2> formatSupport {};
        DlssNrConstants identity {};
        DlssNr::ModelSettings model;
        std::array<uint32_t, 24> shape {};
        uint64_t epoch = 1, encoded = 0;
        bool valid = false;
    } lighting;
    bool LightingFormatSupported(ID3D12Device* device, DXGI_FORMAT wanted);
    bool ProcessLighting(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* target,
                         ID3D12Resource* source, ID3D12Resource* depth, ID3D12Resource* motion,
                         const DlssNrFrameInfo& frame, const DlssNr::GuideRegions& guides,
                         const DlssNrConstants& resolve, bool route, bool reset);
#endif
    struct ReuseState
    {
        DlssNrDetailReuse::Cadence cadence;
        DlssNrDetailReuse::Decision decision;
        DlssNrDetailReuseConstants params {};
        DlssNr::GpuLifetime producer;
        std::function<bool()> completed;
        std::function<bool(ID3D12CommandQueue*)> ordered;
        ID3D12CommandList* recording = nullptr; // normalized identity, never dereferenced
        ID3D12Resource *detail[2] {}, *colorDepth[2] {}, *savedMotion[2] {};
        ID3D12Resource *composed = nullptr, *estimate = nullptr, *steadied = nullptr, *shown = nullptr;
        unsigned current = 0, motionCurrent = 0;
        unsigned long long revision = 0;
        std::array<uint32_t, 20> shape {};
        DlssNrConstants identity {};
        bool identityValid = false, allocationFailed = false;
        bool active = false, reused = false, modelSkipped = false, composedReadable = false;
        bool shownValid = false, steadiedReadable = false;
        float previousJitterX = 0, previousJitterY = 0;
    } reuse;
    void ReleaseDetailReuse();
    bool PrepareDetailReuse(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* input,
                            ID3D12Resource* depth, ID3D12Resource* motion, const DlssNrFrameInfo& frame,
                            const DlssNr::GuideRegions& guides, const DlssNrConstants& identity, unsigned passes,
                            bool spatial, ID3D12CommandQueue* queue);
    void CaptureDetailReuse(ID3D12GraphicsCommandList* cmd, ID3D12Resource* input, ID3D12Resource* depth,
                            ID3D12Resource* motion, ID3D12Resource*& answer, bool succeeded);
    void FinishDetailReuse(ID3D12GraphicsCommandList* cmd, bool succeeded);
    struct Enlarger
    {
        template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;
        std::unique_ptr<DlssNr::PrivateUpscalerDx12> dlss;
        DlssNr::GpuLifetime lifetime;
        ComPtr<ID3D12Resource> input, output, depth, motion, exposure;
        ComPtr<ID3D12Resource> superiorResidual, superiorLow;
        ComPtr<ID3D12CommandQueue> queue;
        ID3D12CommandList* creation = nullptr;
        unsigned w = 0, h = 0, outW = 0, outH = 0;
        uint64_t lastFrame = 0;
        DlssNr::CleanMotionHistory motionHistory;
        bool submitted = false, failed = false, depthInverted = false, readable = false, reset = true;
        bool structural = false;
        bool superior = false, superiorReadable = false, superiorLowReadable = false;
        bool mainOnly = false;
        unsigned preset = 0;
        uint32_t carrierPassthrough = 0, carrierMapping = 0;
        DlssNr::ModelSettings modelIdentity {};
        unsigned pendingSubmissions = 0;
        ~Enlarger() { dlss.reset(); } // Release NGX before its borrowed input/output resources.
    };
    std::unique_ptr<Enlarger> enlarger;
    std::vector<std::unique_ptr<Enlarger>> retiredEnlargers;
    bool collectingEnlargers = false;
    std::string enlargementStatus;
    bool superiorComposed = false;
    void ReleaseEnlarger();
    void CollectEnlargers();
    ID3D12Resource* EnlargeMatchedResidual(ID3D12GraphicsCommandList* cmd, ID3D12Device* device, ID3D12Resource* proxy,
                                           ID3D12Resource* answer, ID3D12Resource* depth, ID3D12Resource* motion,
                                           const DlssNrFrameInfo& frame, const DlssNrConstants& resolve, bool reset,
                                           ID3D12CommandQueue* queue);

    // What the pass costs on the GPU, for the breakdown in the overlay.
    std::unique_ptr<DlssNrGpuTime> gpuTime;

    // Model-only timing separates NGX cost from encoding, copies and composition.
    std::unique_ptr<DlssNrGpuTime> ngxTime;
    std::optional<double> lastNgxTime;
    std::optional<double> lastGpuTime;

    // Writes matched before/after frames on request, so comparisons stop depending on video.
    capture::FrameCapture captureFrames;
    DlssNr::PipelineCaptureFrame* pipelineCapture = nullptr; // Owned by lifetime retirement after End.
    std::filesystem::path pipelineCaptureDirectory;
    unsigned pipelineCaptureRemaining = 0;

    unsigned long long frames = 0;
    unsigned long long sourceSequence = 0;

    // Private bounded writer-readiness diagnostic. No history surfaces are read
    // or recycled; these observations do not establish actual filter admission.
    struct LightingHistoryProbe
    {
        std::function<bool()> completed, stable, single;
        unsigned long long previousSource = 0;
        unsigned previousWidth = 0, previousHeight = 0;
        unsigned samples = 0, adjacent = 0, gpuCompleted = 0, stableCompleted = 0;
        unsigned singleCompleted = 0, lateSamples = 0, lateAdjacent = 0, lateSingleCompleted = 0;
        unsigned long long lateReadyLow = 0, lateReadyHigh = 0, lateAdjacentLow = 0, lateAdjacentHigh = 0;
        struct PendingObservation
        {
            ID3D12CommandList* commands = nullptr;
            std::function<bool()> predecessor;
            std::function<bool()> current;
            unsigned sample = 0;
            bool adjacent = false;
        };
        std::array<PendingObservation, 16> pending;
        std::array<unsigned long long, 16> submissionMask {};
        unsigned submissionObserved = 0, submissionReady = 0, submissionDiscarded = 0, submissionDropped = 0;
        bool submissionReported = false;
        unsigned resets = 0, gaps = 0, unknown = 0, missing = 0, shapeChanges = 0;
        bool checked = false, enabled = false;

        void Stage(ID3D12CommandList* commands, bool isAdjacent, std::function<bool()> predecessor, unsigned sample,
                   std::function<bool()> current)
        {
            if (!commands || !sample || sample > 1024)
                return;
            for (auto& item : pending)
                if (!item.commands)
                {
                    item = { commands, std::move(predecessor), std::move(current), sample, isAdjacent };
                    return;
                }
            ++submissionDropped; // Observation only; never interfere with the application's submission.
        }
        void Discard(ID3D12CommandList* commands)
        {
            for (auto& item : pending)
                if (item.commands && item.commands == commands)
                {
                    item = {};
                    ++submissionDiscarded;
                }
        }
        template <class Matches> void ObserveSubmission(const Matches& matches)
        {
            for (auto& item : pending)
            {
                if (item.commands && (!item.current || !item.current()))
                {
                    item = {};
                    ++submissionDiscarded;
                    continue;
                }
                if (item.commands && matches(item.commands))
                {
                    const bool ready = item.adjacent && item.predecessor && item.predecessor();
                    ++submissionObserved;
                    submissionReady += ready;
                    const auto bit = item.sample - 1;
                    submissionMask[bit / 64] |= static_cast<unsigned long long>(ready) << (bit % 64);
                    item = {}; // First matching Begin only. Replays can never resample this observation.
                }
            }
        }
        void ReportSubmission()
        {
            if (submissionReported || samples != 1024)
                return;
            for (const auto& item : pending)
                if (item.commands)
                    return;
            submissionReported = true;
            LOG_INFO("NR first-submit upper bound: samples {} observed {} ready {} discarded {} dropped {}", samples,
                     submissionObserved, submissionReady, submissionDiscarded, submissionDropped);
            for (unsigned word = 0; word < 16; word += 2)
                LOG_INFO("NR first-submit mask: end {} ready {:016X} {:016X}", (word + 2) * 64, submissionMask[word],
                         submissionMask[word + 1]);
        }
    } lightingHistoryProbe;

    // Logical frame identity for deferred pairing; feature readiness keeps the raw submission counter.
    DlssNrSeamClock seamClock;

    struct InputHold
    {
        struct Texture
        {
            const char* name;
            const char* alias;
            ID3D12Resource* frozen = nullptr;
            D3D12_RESOURCE_DESC desc {};
        };
        std::array<Texture, 4> textures { { { NVSDK_NGX_Parameter_Color, "DLSSD.Color" },
                                            { NVSDK_NGX_Parameter_Depth, "DLSSD.Depth" },
                                            { NVSDK_NGX_Parameter_MotionVectors, "DLSSD.MotionVectors" },
                                            { NVSDK_NGX_Parameter_ExposureTexture, "DLSSD.ExposureTexture" } } };
        NrHoldParameters_Dx12 parameters;
        D3D12_RESOURCE_DESC outputDesc {};
        bool active = false;
        unsigned route = 0;
        uint64_t generation = 0;
        ID3D12CommandList* captureCommands = nullptr;
    } inputHold;
    std::vector<uint64_t> pendingHoldGenerations;

    static bool SameHoldShape(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b);

    void ReleaseInputHold();

    void BeginInputHold(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* params,
                        const D3D12_RESOURCE_STATES* states);

    // Poll dlssnr-capture.trigger beside OptiScaler every 60 evaluations.
    void CheckCaptureTrigger();

    DlssNr::GpuLifetime lifetime;
    // Pins this State across the unlocked real Execute and re-entrant retirement.
    unsigned pendingSubmissions = 0;

    void ParkNrResource(ID3D12Resource*& resource);

    void ReleaseSurfacesIfFormatChanged(DXGI_FORMAT modelFormat, DXGI_FORMAT nativeFormat);
    bool PrepareSpatialResources(ID3D12Device* device, const DlssNr::Spatial::Layout& layout);
    void ReleaseSpatialResources();
    void ReleaseSupersamplers();

    ID3D12Resource* CreateScratch(ID3D12Device* device, DXGI_FORMAT format, unsigned int width, unsigned int height,
                                  D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    void Barrier(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* res, D3D12_RESOURCE_STATES from,
                 D3D12_RESOURCE_STATES to);

    // A typeless resource cannot be viewed, and NGX builds its own views with nothing to tell it which
    // format to use. Depth is very often declared typeless, so the typed member of the same family is
    // substituted; CopyResource accepts that as a destination for the typeless original.
    DXGI_FORMAT TypedGuideFormat(DXGI_FORMAT f);

    bool IsTypeless(DXGI_FORMAT f);

    // Creates a typed, single-mip clone of the guide's base mip.
    ID3D12Resource* CreateGuideClone(ID3D12Device* device, ID3D12Resource* source);

    // Typeless guides are copied into a typed resource for NGX. The clone rests in COPY_DEST.
    // Return the original typed resource when no conversion is required.
    ID3D12Resource* ReadableGuide(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList, ID3D12Resource* source,
                                  ID3D12Resource** clone);

    // Try both SR and ray-reconstruction parameter names; absent values return null.

    ID3D12Resource* GetResource(NVSDK_NGX_Parameter* params, const char* a, const char* b);

    bool TuningMatchesFeature(const Config& cfg, unsigned int requestedPasses);

    // Serialize rendering, presentation and submission callbacks; destruction can re-enter hooks.
    std::recursive_mutex mutex;

    // Restore the caller's compute bindings on every exit, without capturing NR's own state.
    struct ScopedNrStateEnvelope
    {
        ID3D12GraphicsCommandList* cmd;
        ScopedSkipHeapCapture skipHeap;

        bool tracking;
        explicit ScopedNrStateEnvelope(ID3D12GraphicsCommandList* c)
            : cmd(c), tracking(D3D12Hooks::IsRootSignatureTrackingEnabled())
        {
            D3D12Hooks::SetRootSignatureTracking(false);
        }

        ~ScopedNrStateEnvelope()
        {
            if (tracking)
                D3D12Hooks::RestoreRoot(cmd);
            D3D12Hooks::SetRootSignatureTracking(tracking);
        }
    };

    // Report each missing-input or readiness reason once per owner.
    void ReportSkipOnce(const char* reason);

    struct DeferredSrContext
    {
        State& owner;
        explicit DeferredSrContext(State& state) : owner(state) {}

        static constexpr unsigned MarkerCount = 16;
        struct Generation
        {
            ID3D12Device* device = nullptr;
            ID3D12CommandQueue* queue = nullptr; // identity/reference only; no private submissions
            unsigned w = 0, h = 0, outW = 0, outH = 0, flags = 0;
            DXGI_FORMAT inputFormat {}, outputFormat {};
            ID3D12Resource *edited = nullptr, *residualInput = nullptr, *residualOutput = nullptr, *clean = nullptr,
                           *composed = nullptr, *exposure = nullptr, *readback = nullptr;
            ID3D12QueryHeap* queries = nullptr;
            volatile UINT64* completed = nullptr;
            bool occupied[MarkerCount] {};
            unsigned nextMarker = 0;
            ID3D12Resource* accumulatedEdit[2] {};
            unsigned accumulatedIndex = 0;
            bool accumulationReadable = false, accumulationValid = false;
            float accumulationPreExposure = 1, accumulationJitterX = 0, accumulationJitterY = 0;
            bool accumulationJitterValid = false;
            unsigned long long accumulationSourceSequence = 0, historyGeneration = 0;
            unsigned long long lastEvaluatedSourceSequence = 0;
            bool smallReadable = false, reset = true, failed = false;
            bool rayReconstruction = false, finishedPicture = false, privateRr = false;
            DlssNr::PrivateUpscaler backend = DlssNr::PrivateUpscaler::DLSS;
            std::unique_ptr<DlssNr::PrivateUpscalerDx12> upscaler;
            DlssNr::PrivateUpscalerFrameDx12 frame;
            DlssNr::PrivateFeatureCreation creation;
            unsigned long long lastBeginEpoch = 0;
            bool began = false;
            std::unique_ptr<DlssNr_Dx12> codec;
            ~Generation()
            {
                DlssNr_Dx12::Retire(std::move(codec));
                upscaler.reset(); // Completion protects all four backend histories.
                if (readback && completed)
                    readback->Unmap(0, nullptr);
                for (auto* r : { edited, residualInput, residualOutput, clean, composed, exposure, readback })
                    if (r)
                        r->Release();
                for (auto* r : accumulatedEdit)
                    if (r)
                        r->Release();
                if (queries)
                    queries->Release();
                if (queue)
                    queue->Release();
                if (device)
                    device->Release();
            }
        };

        // Preserve v0.8.4's recording limit as well as GPU-safe generation retirement.
        struct Use
        {
            Generation& g;
            ID3D12GraphicsCommandList* cmd;
            unsigned slot;
            bool valid;
            Use(Generation& gen, ID3D12GraphicsCommandList* commands) : g(gen), cmd(commands), slot(g.nextMarker)
            {
                valid = !g.occupied[slot] || g.completed[slot] != 0;
                if (!valid)
                    return;
                g.completed[slot] = 0;
                g.occupied[slot] = true;
                g.nextMarker = (slot + 1) % MarkerCount;
            }
            ~Use()
            {
                if (!valid)
                    return;
                cmd->EndQuery(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, slot);
                cmd->ResolveQueryData(g.queries, D3D12_QUERY_TYPE_TIMESTAMP, slot, 1, g.readback,
                                      slot * sizeof(UINT64));
            }
        };

        std::unique_ptr<Generation> current;
        // Non-owning notification registry; lifetime retirement callbacks own deletion.
        std::vector<Generation*> retiredGenerations;
        unsigned retiredCount = 0;
        DlssNr::GpuLifetime lifetime;
        std::string status = "not started";
        struct Pending
        {
            ID3D12GraphicsCommandList* cmd = nullptr;
            NVSDK_NGX_Parameter* caller = nullptr;
            ID3D12Resource* output = nullptr;
            float scale = 1;
            unsigned long long sourceSequence = 0;
        } pending;

        void Say(const std::string& text);
        void Cancel();
        void RetireCurrent();

        unsigned UInt(NVSDK_NGX_Parameter* p, const char* key, unsigned fallback = 0);
        float Float(NVSDK_NGX_Parameter* p, const char* key, float fallback);

        bool Allocate(Generation& g);

        void Before(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* source, unsigned long long epoch,
                    unsigned long long submittedEpoch, ID3D12CommandQueue* queue, bool interop, bool rayReconstruction);

        void After(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* source, unsigned long long epoch);

        void ReleaseResources();
    };
    DeferredSrContext deferredSr { *this };

    // Denoise first. The game's upscaler (RR when the game runs RR, else DLSS SR) is created a second
    // time privately at a 1:1 ratio and evaluated on the raw render, which gives NR a clean, steady,
    // un-jittered image at render resolution. NR edits that image, and a second step decides how the
    // edit reaches the game's upscale. Exact creation submissions gate evaluation; generations,
    // including their timers, retire only after their recording/submission lifetimes finish.
    struct DenoiseFirstContext
    {
        State& owner;
        explicit DenoiseFirstContext(State& state) : owner(state) {}

        enum Step : int
        {
            GameUpscaler = 0, // hand the NR'd clean image to the game's upscale, jitter zeroed
            PrivateSr = 1,    // private plain DLSS SR on the NR'd clean image replaces the output
            EditOntoRaw = 2   // NR's edit, shifted by the jitter, added onto the raw render
        };

        struct Generation
        {
            ID3D12Device* device = nullptr;
            unsigned w = 0, h = 0, outW = 0, outH = 0, flags = 0;
            DXGI_FORMAT inputFormat {}, outputFormat {};
            // The game's own Color resource flags, so a texture lent to the game's upscale can sit in
            // whatever state the game declares for its colour (an Unreal title says RENDER_TARGET).
            unsigned colorFlags = 0;
            int step = EditOntoRaw; // the step whose resources exist; the generation survives a step change
            int quality = 0;
            bool rayReconstruction = false, privateRr = false, failed = false, reset = true, readable = false;
            // Scratch. clean: the 1:1 output. edited: a copy of clean that NR edits in place.
            // composite: raw render + edit (step 2). upscaled: the private SR output (step 1).
            // exposure: a unit exposure for upscalers that are given none and do not auto-expose.
            ID3D12Resource *clean = nullptr, *edited = nullptr, *composite = nullptr, *upscaled = nullptr,
                           *exposure = nullptr, *cleanMotion = nullptr;
            DlssNr::CleanMotionHistory motionHistory;
            unsigned long long historyGeneration = 0;
            unsigned long long lastDenoiseSequence = 0;
            bool denoiseSequenceValid = false;
            std::unique_ptr<DlssNr::PrivateUpscalerDx12> denoiser, enlarger;
            DlssNr::PrivateFeatureCreation denoiserCreation, enlargerCreation;
            std::unique_ptr<DlssNrGpuTime> denoiseTime, enlargeTime;
            DlssNr::PrivateRrInputsDx12 rr;
            ~Generation()
            {
                denoiser.reset(); // NGX features go before the textures they were last evaluated with.
                enlarger.reset();
                for (auto* r : { clean, edited, composite, upscaled, exposure, cleanMotion })
                    if (r)
                        r->Release();
                if (device)
                    device->Release();
            }
        };

        std::unique_ptr<Generation> current;
        // Resource lifetime owns these pointers; erase before its callback destroys a generation.
        std::vector<Generation*> retiredGenerations;
        unsigned retiredCount = 0;
        DlssNr::GpuLifetime lifetime;
        std::string status = "not started";
        std::optional<double> lastDenoiseTime, lastEnlargeTime;
        struct Pending
        {
            ID3D12GraphicsCommandList* cmd = nullptr;
            NVSDK_NGX_Parameter* caller = nullptr;
            ID3D12Resource* handedOff = nullptr; // texture lent to the game's upscale, to take back in After
            D3D12_RESOURCE_STATES handedState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            ID3D12Resource* handedMotion = nullptr;
            D3D12_RESOURCE_STATES motionState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            DlssNrFrameInfo motionFrame;
            bool commitMotion = false;
            bool replaceOutput = false;
        } pending;

        void Say(const std::string& text);
        void Cancel();
        void RetireCurrent();
        // Called from every seam: drops the generation when the mode is not the active one.
        void Idle(bool active);
        bool Allocate(Generation& g);

        DenoiseFirstHandoff Before(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* source, uint32_t featureFlags,
                                   unsigned long long submittedEpoch, ID3D12CommandQueue* queue,
                                   bool rayReconstruction);
        void After(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* source, ID3D12Resource* output, bool upscaled,
                   D3D12_RESOURCE_STATES outputState);
        void ReleaseResources();
    };
    DenoiseFirstContext denoiseFirst { *this };

    struct LateContext
    {
        State& owner;
        explicit LateContext(State& state) : owner(state) {}

        template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;
        struct Slot
        {
            DlssNr::GpuLifetime producerLifetime;
            ComPtr<ID3D12Resource> depth, motion, linear, encoded, residual, cleanScene;
            ComPtr<ID3D12Resource> appPicture;  // Retain the external image through asynchronous composition.
            ComPtr<ID3D12Resource> response[2]; // per-slot ping-pong; reused only after its GPU fence
            unsigned responseIndex = 0, responseWidth = 0, responseHeight = 0;
            uint64_t responseEpoch = 0;
            float responseExposure = 1.0f;
            DXGI_COLOR_SPACE_TYPE responseSpace = DXGI_COLOR_SPACE_CUSTOM;
            bool cleanSceneValid = false, responseValid = false;
            ComPtr<ID3D12Fence> fence;
            ComPtr<ID3D12CommandQueue> producerQueue;
            ComPtr<ID3D12CommandQueue> consumerQueue;
            uint64_t consumerReady = 0; // Only a successfully signalled late submission.
            ComPtr<ID3D12CommandAllocator> allocator;
            ComPtr<ID3D12GraphicsCommandList> commands;
            ID3D12CommandList* producer = nullptr; // identity only; never dereferenced
            DlssNrFrameInfo frame {};
            uint64_t ready = 0, done = 0, serial = 0;
            bool pending = false, submitted = false, residualOnly = false, sceneLinear = true;
            bool quarantined = false;
            unsigned pendingSubmissions = 0;
            bool dx11Bridge = false;
            uint64_t dx11Frame = 0;
            ComPtr<ID3D12Fence> dx11SubmissionFence;
            uint64_t dx11SubmissionValue = 0;
        };
        std::array<Slot, 4> slots;
        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12CommandQueue> producerQueue;
        Dx11FinishedPictureBridge dx11;
        // One clean presentation snapshot for the owner, never one per rotating backbuffer/slot.
        ComPtr<ID3D12Resource> heldFinished;
        ComPtr<ID3D12Fence> heldFence;
        ComPtr<ID3D12CommandQueue> heldQueue;
        uint64_t heldReady = 0, heldGeneration = 0;
        D3D12_RESOURCE_STATES heldState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        DXGI_COLOR_SPACE_TYPE heldSpace = DXGI_COLOR_SPACE_CUSTOM;
        bool heldValid = false, heldFailed = false;
        bool reportedQueueDelay = false;
        Slot* heldSlot = nullptr;
        uint64_t heldSlotSerial = 0;
        uint64_t serial = 0, successes = 0;
        bool faulted = false;
        std::string status = "Waiting for a finished picture.";
        bool reset = true;
        IDXGISwapChain* presentationChain = nullptr; // identity only; never dereferenced
        bool presentationPaused = false;
        ID3D12GraphicsCommandList* dx11Recording = nullptr;
        IDXGISwapChain* dx11Swapchain = nullptr; // identity only; never dereferenced
        uint64_t pendingDx11Frame = 0;
        uint64_t dx11FrameBoundary = 0;
        uint64_t dx11PresentationGeneration = 0;
        ComPtr<IUnknown> dx11ApplicationDevice;
        bool dx11BridgeOwner = false;
        std::atomic<bool> tracking { false };

        void Say(const char* message);

        bool Finished(Slot& slot);
        bool ReadyForHandoff(Slot& slot, ID3D12CommandQueue* queue);

        void DiscardUnsubmitted(Slot& slot);

        void Cancel();
        bool Presentation(IDXGISwapChain* chain, bool paused);

        bool Clone(ComPtr<ID3D12Resource>& copy, ID3D12Resource* source, bool allowMultiMip = false);

        Slot* Acquire(ID3D12GraphicsCommandList* cmd);

        void Arm(Slot& slot, ID3D12GraphicsCommandList* cmd);

        void Capture(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* params, bool rr);

        bool CaptureResidual(ID3D12GraphicsCommandList* cmd, ID3D12Resource* clean, ID3D12Resource* residual,
                             float scale, bool sceneLinear, bool reset, unsigned long long sourceSequence);
    };
    LateContext late { *this };

    void FinishedPictureResetCommandList(ID3D12CommandList* cmd);

    bool WaitForFinishedPicture();

    std::string FinishedPictureStatus();

    void FinishedPictureSubmitted(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists);
    DlssNr::GpuSubmission BeginFinishedPictureSubmission(UINT count, ID3D12CommandList* const* lists,
                                                         ID3D12CommandQueue* queue = nullptr);
    void PrepareFinishedPictureReplay(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists);
    void QuarantineFinishedPictureSubmission(UINT count, ID3D12CommandList* const* lists);

    DXGI_COLOR_SPACE_TYPE FinishedColorSpace(IDXGISwapChain* swapchain, DXGI_FORMAT format);

    void ApplyToFinishedPictureDx11(IDXGISwapChain* swapchain, uint64_t dx11Frame);

    bool ApplyFinishedColor(ID3D12Resource* color, ID3D12CommandQueue* queue, DXGI_COLOR_SPACE_TYPE colorSpace,
                            bool gameFrameHandoff = false, uint64_t dx11Frame = 0);

    bool PrepareRunModels(ID3D12GraphicsCommandList* cmdList, ID3D12Device* device, const DlssNrFrameInfo& frame,
                          const D3D12_RESOURCE_DESC& desc, DlssNr::ColorExtent native, DlssNr::ColorExtent work,
                          float workScale, unsigned int requestedPasses, bool spatial);
    struct EncodeContext
    {
        ID3D12GraphicsCommandList* cmdList;
        ID3D12Device* device;
        ID3D12Resource* target;
        D3D12_RESOURCE_STATES targetState;
        const DlssNrFrameInfo& frame;
        float workScale;
        bool targetSupportsUav;
        bool spatial = false;
        bool encodeSucceeded = false;
        float whitePoint = 1.0f;
        ID3D12Resource* modelInput = nullptr;
        ID3D12Resource* exposure = nullptr;
        DlssNrConstants exposureConstants {};
    };
    bool EncodeInput(EncodeContext& context);
    DlssNrConstants MakeResolveConstants(const EncodeContext& context, unsigned int effectivePasses);
    OptiScaler::RollingVitals vitals;
    void EndGpuTiming(ID3D12GraphicsCommandList* cmdList);

    void Run(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* colour, ID3D12Resource* depth, ID3D12Resource* motion,
             ID3D12Resource* output, const DlssNrFrameInfo& frame, ID3D12CommandQueue* timingQueue,
             bool* evaluatedModel = nullptr, bool separateColor = false);
    bool CanReadSeparateColor(ID3D12Resource* colour, ID3D12Resource* output, const DlssNrFrameInfo& frame) const;

    std::string DeferredDlssStatus();

    void RetryAfterFailure();

    // Adapt the game's NGX parameters into the explicit NR frame contract.
    void EvaluateInternal(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* params, bool beforeUpscale,
                          ID3D12CommandQueue* timingQueue, bool rayReconstruction, unsigned long long submissionEpoch,
                          bool interop);

    void ReleaseResources();
    void RetireModelResources();
    // Off intervals are local to this evaluating owner. A transient gate or
    // a user toggle that returns to On does not age this model's idle timer.
    std::optional<uint64_t> inactiveSince;
    uint64_t inactiveHistoryGeneration = 0;
    bool inactiveResourcesRetired = false;
    bool inactiveRetirementsPending = false;
    void MaintainInactiveResources(const std::optional<uint64_t>& now);

    struct GuideReport
    {
        bool valid;
        bool depthInverted;
        float mvScaleX;
        float mvScaleY;
        unsigned int guideW;
        unsigned int guideH;
        unsigned int frameW;
        unsigned int frameH;
        bool operator==(const GuideReport&) const = default;
    };
    GuideReport loggedGuides {};
    struct ComposeReport
    {
        bool valid;
        float whitePoint;
        float transfer;
        float colour;
        float maxRatio;
        unsigned int passthrough;
        unsigned int debugView;
        unsigned int compareMode;
        unsigned int residual;
        unsigned int workW;
        unsigned int workH;
        unsigned int passes;
        bool operator==(const ComposeReport&) const = default;
    };
    ComposeReport loggedCompose {};

    std::set<std::string> seen;
    unsigned long long resets = 0;
    bool reportedHdr = false;
    bool reportedHdrValue = false;
    bool reportedBefore = false;
    bool warnedSuper = false;
    unsigned int loggedConfigured = 0;
    unsigned int loggedEffective = 0;
    unsigned int lastSuper = 0;
    unsigned long long lastSplitLog = 0;
    unsigned lastFinishedMode = 0;

    bool modelRunning = false;
    ID3D12Resource* buffer = nullptr;
    D3D12_RESOURCE_STATES bufferState = D3D12_RESOURCE_STATE_COMMON;
    uint32_t featureFlags = 0;
    DlssNr::ControlRequests controls = DlssNr::ReadControlRequests();
    explicit State(DlssNr_Dx12& owner) : shader(owner) {}
    void ConsumeControls();
    void Publish();
    ~State()
    {
        WaitForFinishedPicture();
        ReleaseInputHold();
        ReleaseResources();
        SAFE_RELEASE(buffer);
    }
};
