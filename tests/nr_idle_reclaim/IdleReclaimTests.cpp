#include "DlssNr_GpuLifetime.h"
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>

struct NVSDK_NGX_Parameter;
struct ID3D12Resource
{
    unsigned releases = 0;
    void Release() { ++releases; }
};

using Microsoft::WRL::ComPtr;

template <typename Interface> class CpuObject : public Interface
{
    ULONG references = 1;

  public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** output) override
    {
        if (!output)
            return E_POINTER;
        *output = static_cast<Interface*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto remaining = --references;
        if (!remaining)
            delete this;
        return remaining;
    }
    virtual ~CpuObject() = default;
};

struct CpuFence final : CpuObject<ID3D12Fence>
{
    UINT64 completed = 0;
    UINT64 GetCompletedValue() override { return completed; }
};
struct CpuDevice final : CpuObject<ID3D12Device>
{
    HRESULT CreateFence(UINT64, D3D12_FENCE_FLAGS, REFIID, void** output) override
    {
        *output = static_cast<ID3D12Fence*>(new CpuFence);
        return S_OK;
    }
};
struct CpuQueue final : CpuObject<ID3D12CommandQueue>
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    UINT64 signal = 0;
    CpuQueue() { device.Attach(new CpuDevice); }
    HRESULT GetDevice(REFIID, void** output) override
    {
        *output = device.Get();
        device->AddRef();
        return S_OK;
    }
    HRESULT Signal(ID3D12Fence* value, UINT64 target) override
    {
        fence = value;
        signal = target;
        return S_OK;
    }
    void Complete() { static_cast<CpuFence*>(fence.Get())->completed = signal; }
};
struct CpuCommands final : CpuObject<ID3D12GraphicsCommandList>
{
    ComPtr<IUnknown> watch;
    HRESULT SetPrivateDataInterface(REFGUID, const IUnknown* value) override
    {
        watch = const_cast<IUnknown*>(value);
        return S_OK;
    }
};

struct Setting
{
    bool value = false;
    bool saved = false;
    bool value_or_default() const { return value; }
    bool value_for_config_or(bool) const { return saved; }
};

struct Config
{
    Setting DlssNrEnabled, DlssNrRunBeforeSr, DlssNrDeferredDlss, DlssNrResidualAcrossRr, DlssNrFinishedPicture,
        DlssNrDenoiseFirst;
    static Config* Instance()
    {
        static Config settings;
        return &settings;
    }
};

std::uint64_t ClockTick;
std::uint64_t HistoryGeneration;
bool OwnNrAllowed = true;
std::uint64_t FixtureTick() { return ClockTick; }

namespace DlssNr
{
struct ColorExtent
{
};
struct Placement
{
    bool finished;
    bool deferred;
};
Placement ResolvePlacement(bool, bool deferred, bool residual, bool finished)
{
    return { finished, deferred || residual };
}
bool OwnNrEnabled() { return Config::Instance()->DlssNrEnabled.value_or_default() && OwnNrAllowed; }
bool CanRunBeforeUpscale_Dx12(NVSDK_NGX_Parameter*, ColorExtent) { return true; }
} // namespace DlssNr

template <typename Tracker> bool CollectPending(Tracker& tracker, const unsigned& pending)
{
    if constexpr (requires { tracker.CollectRetired(); })
        return tracker.CollectRetired();
    else
    {
        tracker.Collect();
        return pending != 0;
    }
}

struct Lifetime
{
    DlssNr::GpuLifetime tracker;
    unsigned collections = 0, pending = 0;
    void Retire(std::function<void()> destroy)
    {
        ++pending;
        tracker.Retire(
            [this, release = std::move(destroy)]
            {
                release();
                --pending;
            });
    }
    void Collect()
    {
        ++collections;
        tracker.Collect();
    }
    bool CollectRetired()
    {
        ++collections;
        return CollectPending(tracker, pending);
    }
};

struct Deferred
{
    Lifetime lifetime;
    bool allocated = true;
    unsigned retirements = 0, destructions = 0;
    void Cancel() {}
    void ReleaseResources()
    {
        if (allocated)
        {
            ++retirements;
            allocated = false;
            lifetime.Retire([this] { ++destructions; });
            lifetime.tracker.BeginGeneration();
        }
        lifetime.Collect();
    }
};

struct Timer
{
    void ClearLast() {}
};

class DlssNr_Dx12
{
  public:
    struct State
    {
        std::recursive_mutex mutex;
        struct Tracked
        {
            bool allocated = true;
            unsigned releases = 0, destructions = 0;
            Lifetime lifetime;
            void Release()
            {
                if (allocated)
                {
                    allocated = false;
                    ++releases;
                    lifetime.Retire([this] { ++destructions; });
                    lifetime.tracker.BeginGeneration();
                }
            }
            void Collect() { lifetime.Collect(); }
            bool CollectRetired() { return lifetime.CollectRetired(); }
        };
        struct Surfaces
        {
            ID3D12Resource *output = nullptr, *passScratch = nullptr, *passClamp = nullptr, *colorCopy = nullptr,
                           *hdrCopy = nullptr, *activeColor = nullptr, *colorSmall = nullptr, *outputNative = nullptr;
        };
        struct ModelState : Surfaces
        {
            bool reset = false, failed = false;
            bool passCreateFailed[2] { false, true };
            bool spatialSignatureValid = false, spatialFallback = false, spatialActive = false;
            bool passScratchFailed = false, outputNativeFailed = false, exposureReadable = false, heldActive = false;
            ID3D12Resource *exposureMeter = nullptr, *exposure = nullptr, *heldColor = nullptr, *depthClone = nullptr,
                           *motionClone = nullptr;
            Surfaces altSurfaces;
            std::array<Tracked, 2> models;
            auto& TrackedModels() { return models; }
        } nr;
        bool modelRunning = true;
        struct ControlRequests
        {
            std::uint64_t historyGeneration = 0;
        } controls;
        struct Denoise
        {
            void Idle(bool) {}
        } denoiseFirst;
        struct Late
        {
            void Cancel() {}
        } late;
        std::optional<std::uint64_t> inactiveSince;
        std::uint64_t inactiveHistoryGeneration = 0;
        bool inactiveResourcesRetired = false;
        bool inactiveRetirementsPending = false;
        Lifetime lifetime;
        ID3D12Resource *buffer = nullptr, *detailReuseScratch = nullptr;
        Deferred deferredSr;
        unsigned featureFlags = 0;
        unsigned lastFinishedMode = 0;
        unsigned long long sourceSequence = 0;
        DlssNr::ColorExtent featureExtent;
        std::unique_ptr<Timer> gpuTime, ngxTime;
        std::optional<double> lastGpuTime, lastNgxTime;
        void ConsumeControls() { controls.historyGeneration = HistoryGeneration; }
        void EvaluateInternal(ID3D12GraphicsCommandList*, NVSDK_NGX_Parameter*, bool, ID3D12CommandQueue*, bool,
                              unsigned long long, bool)
        {
        }
        void Publish() {}
        void ParkNrResource(ID3D12Resource*& resource);
        void ReleaseSpatialResources() {}
        void ReleaseSupersamplers() {}
        void ReleaseDetailReuse() { ParkNrResource(detailReuseScratch); } // Representative pool image.
        void RetireModelResources();
        void MaintainInactiveResources(const std::optional<std::uint64_t>& now);
    };
    std::unique_ptr<State> _state = std::make_unique<State>();
    bool ProcessSeam(ID3D12GraphicsCommandList*, NVSDK_NGX_Parameter*, bool, ID3D12CommandQueue*, bool,
                     unsigned long long, bool, uint32_t, DlssNr::ColorExtent);
};

std::recursive_mutex nrOwnersMutex;
void ActivateNrOwner(DlssNr_Dx12*) {}
#include "park-under-test.inc"
#include "retire-under-test.inc"
#include "idle-under-test.inc"
#define GetTickCount64 FixtureTick
#include "seam-under-test.inc"
#undef GetTickCount64

unsigned Checks, Failures;

void Expect(bool condition, const char* description)
{
    ++Checks;
    if (!condition)
    {
        ++Failures;
        std::printf("FAIL: %s\n", description);
    }
}

void Evaluate(DlssNr_Dx12& owner, std::uint64_t at, bool before = true, bool interop = false)
{
    ClockTick = at;
    owner.ProcessSeam(nullptr, nullptr, before, nullptr, false, 0, interop, 0, {});
}

int main()
{
    auto& cfg = *Config::Instance();
    // Preserve warm resources during quick toggles; history controls account
    // for an enable/disable round trip entirely between pre-seam calls.
    DlssNr_Dx12 ordinary;
    Evaluate(ordinary, 0);
    Evaluate(ordinary, 9'999);
    Expect(ordinary._state->nr.models.front().allocated, "9,999 ms off leaves the ordinary model available");
    Expect(ordinary._state->nr.passCreateFailed[1], "A brief toggle preserves the optional-pass failure latch");
    ++HistoryGeneration;
    Evaluate(ordinary, 10'000);
    Expect(ordinary._state->nr.models.front().allocated, "A missed UI round trip begins a fresh interval");
    Evaluate(ordinary, 19'999);
    Expect(ordinary._state->nr.models.front().allocated, "Fresh off interval protects the warm model");
    Evaluate(ordinary, 20'000);
    Expect(!ordinary._state->nr.models.front().allocated,
           "Continuous master off for 10 seconds retires the ordinary model");
    Expect(!ordinary._state->nr.passCreateFailed[1],
           "Cold recreation reconsiders the optional pass with new model settings");
    Expect(ordinary._state->nr.models.front().releases == 1, "Ordinary retirement is once per disabled interval");
    const auto collections = ordinary._state->lifetime.collections;
    Evaluate(ordinary, 20'001);
    Expect(ordinary._state->nr.models.front().releases == 1, "Repeated disabled frames do not re-retire");
    Expect(ordinary._state->lifetime.collections == collections,
           "Disabled ticks stop collecting once retirement is drained");

    ordinary._state->nr.models.front().allocated = true; // Simulate a normal successful model rebuild.
    cfg.DlssNrEnabled = { true, true };
    Evaluate(ordinary, 20'002);
    cfg.DlssNrEnabled = {};
    Evaluate(ordinary, 21'000);
    Evaluate(ordinary, 31'000);
    Expect(ordinary._state->nr.models.front().releases == 2,
           "Re-enable followed by a new sustained off allows next retirement");

    DlssNr_Dx12 hardFailure;
    hardFailure._state->nr.failed = true;
    hardFailure._state->nr.passCreateFailed[0] = true;
    Evaluate(hardFailure, 0);
    Evaluate(hardFailure, 10'000);
    Expect(hardFailure._state->nr.failed, "Cold retirement preserves the game-visible first-pass hard failure");

    DlssNr_Dx12 takeover;
    cfg.DlssNrEnabled = { false, true };
    OwnNrAllowed = false;
    Evaluate(takeover, 0);
    Evaluate(takeover, 20'000);
    Expect(takeover._state->nr.models.front().allocated,
           "Native NR volatile suppression preserves the user's warm model");

    DlssNr_Dx12 deferred;
    cfg.DlssNrEnabled = {};
    cfg.DlssNrDeferredDlss.value = true;
    Evaluate(deferred, 0, false);
    Evaluate(deferred, 20'000, false);
    Expect(deferred._state->nr.models.front().allocated, "Post-seam calls leave the deferred owner warm");
    Evaluate(deferred, 21'000);
    Evaluate(deferred, 30'999);
    Expect(deferred._state->deferredSr.allocated, "Deferred generation holds through a brief toggle");
    Evaluate(deferred, 31'000);
    Expect(deferred._state->deferredSr.retirements == 1, "Sustained off retires the deferred generation");
    Expect(!deferred._state->deferredSr.allocated, "The owner will create a fresh deferred generation on re-enable");
    const auto deferredCollections = deferred._state->deferredSr.lifetime.collections;
    Evaluate(deferred, 31'001);
    Expect(deferred._state->deferredSr.lifetime.collections == deferredCollections,
           "Disabled ticks stop polling an already drained deferred retirement");

    struct IdleRoute
    {
        bool finished, interop;
        const char* retirement;
    };
    const IdleRoute routes[] {
        { false, false, "Native DX12 ordinary pre-seam retires the model and scratch after a sustained Off" },
        { true, false, "Native DX12 Finished Picture pre-seam retires the model and scratch after a sustained Off" },
        { false, true, "Bridge ordinary pre-seam retires the model and scratch after a sustained Off" },
        { true, true, "Bridge Finished Picture pre-seam retires the model and scratch after a sustained Off" },
    };
    cfg.DlssNrDeferredDlss.value = false;
    for (const auto& route : routes)
    {
        cfg.DlssNrFinishedPicture.value = route.finished;
        cfg.DlssNrEnabled = {};
        OwnNrAllowed = true;
        ID3D12Resource scratch;
        DlssNr_Dx12 owner;
        auto& state = *owner._state;
        state.nr.output = &scratch;

        Evaluate(owner, 0, false, route.interop);
        Evaluate(owner, 20'000, true, route.interop);
        Expect(!state.nr.models.front().releases && state.nr.output == &scratch && !scratch.releases,
               "Post-seam time does not start the off interval");
        Evaluate(owner, 29'999, true, route.interop);
        Expect(!state.nr.models.front().releases && state.nr.output == &scratch && !scratch.releases,
               "A 9,999 ms off interval leaves the route warm");
        Evaluate(owner, 30'000, false, route.interop);
        Expect(!state.nr.models.front().releases && state.nr.output == &scratch && !scratch.releases,
               "The post-seam cannot retire a route after the off interval elapses");
        Evaluate(owner, 30'000, true, route.interop);
        Expect(state.nr.models.front().releases == 1 && !state.nr.output && scratch.releases == 1,
               route.retirement);

        cfg.DlssNrEnabled = { false, true };
        OwnNrAllowed = false;
        DlssNr_Dx12 volatileTakeover;
        Evaluate(volatileTakeover, 0, true, route.interop);
        Evaluate(volatileTakeover, 20'000, true, route.interop);
        Expect(volatileTakeover._state->nr.models.front().allocated,
               "Volatile native takeover preserves warm resources with a saved enabled preference");
    }
    OwnNrAllowed = true;
    // The three production lifetime trackers see an actual pending recording, not a
    // fake "pending collection" counter. Keep the recorded work in flight across reset.
    for (const bool finish : { false, true })
    {
        cfg.DlssNrFinishedPicture.value = false;
        cfg.DlssNrDeferredDlss.value = true;
        cfg.DlssNrEnabled = {};
        ID3D12Resource scratch, buffer, reuseScratch;
        DlssNr_Dx12 owner;
        auto& state = *owner._state;
        state.nr.output = &scratch;
        state.buffer = &buffer;
        state.detailReuseScratch = &reuseScratch;
        auto& model = state.nr.models.front();
        std::array<Lifetime*, 3> trackers { &state.lifetime, &model.lifetime, &state.deferredSr.lifetime };
        ComPtr<CpuCommands> commands;
        commands.Attach(new CpuCommands);
        std::array<ComPtr<CpuQueue>, 3> queues;
        ID3D12CommandList* lists[] { commands.Get() };
        std::array<DlssNr::GpuSubmission, 3> submissions;
        for (size_t i = 0; i < trackers.size(); ++i)
        {
            queues[i].Attach(new CpuQueue);
            trackers[i]->tracker.Record(commands.Get());
            submissions[i] = trackers[i]->tracker.BeginSubmission(1, lists);
        }
        Evaluate(owner, 0);
        Evaluate(owner, 10'000);
        Expect(state.nr.output == nullptr, "Long Off detaches scratch without destroying its in-flight allocation");
        Expect(!state.buffer && !state.detailReuseScratch,
               "Long Off detaches the ordinary buffer and Detail Reuse scratch");
        Expect(scratch.releases == 0 && buffer.releases == 0 && reuseScratch.releases == 0 &&
                   model.destructions == 0 && state.deferredSr.destructions == 0,
               "The timer cannot free resources in an unresolved submission");

        cfg.DlssNrDeferredDlss.value = false;
        cfg.DlssNrEnabled = { !finish, !finish };
        cfg.DlssNrFinishedPicture.value = finish;
        Evaluate(owner, 10'001);
        for (size_t i = 0; i < trackers.size(); ++i)
        {
            trackers[i]->tracker.ResetRecording(commands.Get());
            submissions[i].Complete(queues[i].Get());
        }
        Evaluate(owner, 10'002);
        Expect(scratch.releases == 0 && buffer.releases == 0 && reuseScratch.releases == 0 &&
                   model.destructions == 0 && state.deferredSr.destructions == 0,
               "Reset and submission notification do not replace exact fence completion");

        for (auto& queue : queues)
            queue->Complete();
        Evaluate(owner, 10'020);
        Expect(scratch.releases == 1 && model.destructions == 1 && state.deferredSr.destructions == 1,
               finish ? "A switch to Finished Picture keeps collecting pending retirements"
                      : "Re-enable on ordinary NR keeps collecting pending retirements");
        Expect(buffer.releases == 1 && reuseScratch.releases == 1,
               "Exact fence completion releases the ordinary buffer and Detail Reuse scratch once");
        const auto checked = state.lifetime.collections;
        Evaluate(owner, 10'021);
        Expect(state.lifetime.collections == checked, "Fully drained retirement stops polling the tracker");
    }

    std::printf("CHECKS=%u FAILURES=%u\n", Checks, Failures);
    return Failures ? 1 : 0;
}
