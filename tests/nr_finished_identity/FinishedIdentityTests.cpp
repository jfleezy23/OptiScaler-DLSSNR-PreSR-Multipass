// CPU-only behavioral reproducer. Production selection, readiness and recording ownership stay real.
#include "../nr_cpu_timing_audit/CpuD3d12.h"
#include "../../OptiScaler/dlssnr/DlssNr_GpuLifetime.cpp"
#include "../../OptiScaler/dlssnr/DlssNr_FinishedReady.h"
#include "../../OptiScaler/dlssnr/DlssNr_Placement.h"
#include <atomic>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "dx11-ticket-available.inc"

using Microsoft::WRL::ComPtr;
#if NR_DX11_TICKET
struct IDXGISwapChain {}; // The ticket methods compare chain addresses without dereferencing them.
#include "dx11-generation-state.inc"
namespace DlssNr
{
#include "dx11-generation-api.inc"
}
#endif
static unsigned statusLogs = 0;
template <class Interface> struct CpuObject : Interface
{
    ULONG references = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override
    {
        if (!out)
            return E_POINTER;
        *out = static_cast<Interface*>(this);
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
    HRESULT CreateQueryHeap(const D3D12_QUERY_HEAP_DESC*, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT CreateCommittedResource(const CD3DX12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const CD3DX12_RESOURCE_DESC*,
                                    D3D12_RESOURCE_STATES, const void*, REFIID, void**) override
    {
        return E_NOTIMPL;
    }
    HRESULT CreateFence(UINT64 value, D3D12_FENCE_FLAGS, REFIID, void** out) override
    {
        auto* fence = new CpuFence;
        fence->completed = value;
        *out = static_cast<ID3D12Fence*>(fence);
        return S_OK;
    }
};
struct CpuQueue final : CpuObject<ID3D12CommandQueue>
{
    struct SignalPoint
    {
        ComPtr<ID3D12Fence> fence;
        UINT64 value;
    };
    ComPtr<ID3D12Device> device;
    std::vector<SignalPoint> signals;
    bool failSignal = false;
    explicit CpuQueue(ID3D12Device* value) : device(value) {}
    HRESULT GetDevice(REFIID, void** out) override
    {
        *out = device.Get();
        device->AddRef();
        return S_OK;
    }
    HRESULT GetTimestampFrequency(UINT64* out) override
    {
        *out = 1000000;
        return S_OK;
    }
    HRESULT Signal(ID3D12Fence* fence, UINT64 value) override
    {
        if (failSignal)
            return E_FAIL;
        signals.push_back({ fence, value });
        return S_OK;
    }
    void CompleteThrough(size_t signalCount)
    {
        const auto end = signals.begin() + signalCount;
        for (auto signal = signals.begin(); signal != end; ++signal)
            static_cast<CpuFence*>(signal->fence.Get())->completed = signal->value;
        signals.erase(signals.begin(), end);
    }
    void Complete() { CompleteThrough(signals.size()); }
};
struct CpuCommands final : CpuObject<ID3D12GraphicsCommandList>
{
    std::vector<std::pair<GUID, ComPtr<IUnknown>>> watches;
    HRESULT SetPrivateDataInterface(REFGUID key, const IUnknown* value) override
    {
        for (auto& entry : watches)
            if (std::memcmp(&entry.first, &key, sizeof(GUID)) == 0)
            {
                entry.second = const_cast<IUnknown*>(value);
                return S_OK;
            }
        watches.push_back({ key, const_cast<IUnknown*>(value) });
        return S_OK;
    }
    void EndQuery(ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT) override {}
    void ResolveQueryData(ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT, UINT, ID3D12Resource*, UINT64) override {}
};

struct CpuOption
{
    bool value;
    bool value_or_default() const { return value; }
    bool value_for_config_or(bool) const { return value; }
};
struct Config
{
    CpuOption DlssNrRunBeforeSr { true }, DlssNrDeferredDlss { true }, DlssNrResidualAcrossRr { false };
    CpuOption DlssNrHoldFrame { false };
    CpuOption DlssNrEnabled { true }, DlssNrDenoiseFirst { false };
    static Config* Instance()
    {
        static Config value;
        return &value;
    }
};
namespace DlssNr
{
inline bool OwnNrEnabled() { return Config::Instance()->DlssNrEnabled.value_or_default(); }
bool CanRunBeforeUpscale_Dx12(const bool* params, int = 0) { return *params; }
} // namespace DlssNr
struct State
{
    uint64_t frameCount = 0, swapchainFrameCount = 0;
    static State& Instance()
    {
        static State value;
        return value;
    }
};

// Extracted Evaluate stamping and wrapped Present advancement expose the startup epoch alias.
static uint64_t EvaluateStamp(uint64_t submissionEpoch = 0)
{
    const bool interop = false;
#include "evaluate-stamp.inc"
    return submissionEpoch;
}
static void WrappedPresentAdvance(uint64_t& _frameCounter)
{
#include "wrapped-present-advance.inc"
}

struct DlssNr_Dx12
{
    struct State
    {
        DlssNr::GpuLifetime lifetime;
#if NR_DX11_TICKET
        std::recursive_mutex mutex;
        struct
        {
            bool reset = false;
        } nr;
        void FinishedPictureResetCommandList(ID3D12CommandList* commands)
        {
            lifetime.ResetRecording(commands);
            for (auto& slot : late.slots)
            {
                slot.producerLifetime.ResetRecording(commands);
                late.DiscardUnsubmitted(slot);
            }
        }
#endif
        unsigned long long sourceSequence = 0;
        int featureExtent = 0;
        struct
        {
            void Idle(bool) {}
        } denoiseFirst;
        // Idle retirement is covered by the retained-resource fixture. Keep the real source-seam entry here.
        void MaintainInactiveResources(const std::optional<uint64_t>&) {}
        void ObserveSource(bool beforeUpscale)
        {
            auto* seamState = this;
            const auto& cfg = *Config::Instance();
            const auto placement = DlssNr::ResolvePlacement(cfg.DlssNrRunBeforeSr.value_or_default(),
                                                            cfg.DlssNrDeferredDlss.value_or_default(),
                                                            cfg.DlssNrResidualAcrossRr.value_or_default(), false);
            const bool special = placement.finished || placement.deferred;
            const bool interop = false, admissible = true;
            const auto* params = &admissible;
#define _state seamState
#include "source-sequence-seam.inc"
#undef _state
        }
        struct Hold
        {
            bool active = false;
            uint64_t generation = 0;
        } inputHold;
        struct LateContext
        {
            State& owner;
            explicit LateContext(State& value) : owner(value) {}
            struct Slot
            {
                DlssNr::GpuLifetime producerLifetime;
                ComPtr<IUnknown> appPicture;
                ComPtr<ID3D12Fence> fence;
                ComPtr<ID3D12CommandQueue> producerQueue;
                ComPtr<ID3D12CommandQueue> consumerQueue;
                uint64_t consumerReady = 0;
                ID3D12GraphicsCommandList* producer = nullptr;
                struct Frame
                {
                    unsigned OutputWidth = 4, OutputHeight = 1;
                    uint64_t SubmissionEpoch = 0;
                    unsigned long long SourceSequence = 0;
                } frame;
                int depth = 0, motion = 0; // CPU clone boundary: unsupported guide allocation.
                uint64_t ready = 0, done = 0, serial = 0, dx11Frame = 0;
                ComPtr<ID3D12Fence> dx11SubmissionFence;
                uint64_t dx11SubmissionValue = 0;
                bool pending = false, submitted = false, residualOnly = true;
                bool dx11Bridge = false;
#if NR_DX11_TICKET
                ComPtr<ID3D12GraphicsCommandList> commands;
                bool responseValid = false, cleanSceneValid = false;
#endif
                bool quarantined = false;
                unsigned pendingSubmissions = 0;
            };
            std::array<Slot, 4> slots;
            ID3D12GraphicsCommandList* dx11Recording = nullptr;
#if NR_DX11_TICKET
            IDXGISwapChain* dx11Swapchain = nullptr;
            IDXGISwapChain* presentationChain = nullptr;
            uint64_t pendingDx11Frame = 0, dx11PresentationGeneration = 0;
            uint64_t dx11FrameBoundary = 0;
            ComPtr<IUnknown> dx11ApplicationDevice;
            bool dx11BridgeOwner = false, presentationPaused = false;
            void Cancel();
            bool Presentation(IDXGISwapChain*, bool);
#endif
            uint64_t serial = 0;
            bool faulted = false;
            bool reset = false, heldValid = false;
            uint64_t heldGeneration = 0, heldSlotSerial = 0;
            Slot* heldSlot = nullptr;
            std::string status;
            void Say(const char* message);
            void Arm(Slot&, ID3D12GraphicsCommandList*);
            bool Finished(Slot&);
            bool ReadyForHandoff(Slot&, ID3D12CommandQueue*);
            void DiscardUnsubmitted(Slot&);
            Slot* AcquireRing()
            {
#include "late-acquire-ring.inc"
                return next;
            }
            Slot* Acquire(ID3D12GraphicsCommandList*) { return &slots[1]; }
            bool Clone(int&, const int*, bool = false) { return false; }
            void CaptureUnsupportedGuides(ID3D12GraphicsCommandList* cmd)
            {
                const int guide = 0;
                const auto* depth = &guide;
                const auto* motion = &guide;
#include "late-capture-admission.inc"
            }
        } late { *this };
        bool SelectCurrent(ID3D12CommandQueue* realQueue, bool gameFrameHandoff,
                           [[maybe_unused]] uint64_t dx11Frame, LateContext::Slot*& selected)
        {
            struct
            {
                unsigned Width = 4, Height = 1;
            } desc;
#include "finished-selection.inc"
            selected = latest;
            return true;
        }
        LateContext::Slot* Select(ID3D12CommandQueue* queue, bool handoff = false, uint64_t dx11Frame = 0)
        {
            LateContext::Slot* selected = nullptr;
            SelectCurrent(queue, handoff, dx11Frame, selected);
            return selected;
        }
    };
#if NR_DX11_TICKET
    State* _state;
    void ResetFinishedCommands(ID3D12CommandList* commands) { _state->FinishedPictureResetCommandList(commands); }
    bool ResetStaleDx11Presentation();
    void BeginDx11Finished(ID3D12GraphicsCommandList*);
    void CompleteDx11Finished(ID3D12GraphicsCommandList*, ID3D12CommandQueue*, ID3D12Fence*, uint64_t, bool,
                             IDXGISwapChain*, IUnknown*, uint64_t, uint64_t);
    uint64_t TakeDx11Finished(IDXGISwapChain*, IUnknown*, bool, uint64_t);
#endif
};
#if NR_DX11_TICKET
#include "late-Cancel.inc"
#include "late-Presentation.inc"
#include "dx11-ticket-reset.inc"
#include "dx11-ticket-begin.inc"
#include "dx11-ticket-complete.inc"
#include "dx11-ticket-take.inc"
#endif
#include "late-Arm.inc"
#include "late-Finished.inc"
#include "late-ReadyForHandoff.inc"
#include "late-DiscardUnsubmitted.inc"
#define LOG_INFO(...) (++statusLogs)
#include "late-Say.inc"
#undef LOG_INFO

struct Fixture
{
    ComPtr<CpuDevice> device;
    ComPtr<CpuQueue> queue, otherQueue;
    ComPtr<CpuCommands> commandsA, commandsB;
    DlssNr_Dx12::State state;
#if NR_DX11_TICKET
    DlssNr_Dx12 renderer { &state };
#endif
    Fixture()
    {
        device.Attach(new CpuDevice);
        queue.Attach(new CpuQueue(device.Get()));
        otherQueue.Attach(new CpuQueue(device.Get()));
        commandsA.Attach(new CpuCommands);
        commandsB.Attach(new CpuCommands);
        for (auto& slot : state.late.slots)
            slot.fence.Attach(new CpuFence);
    }
    ~Fixture()
    {
        Reset(0, commandsA.Get());
        Reset(1, commandsB.Get());
        queue->Complete();
        otherQueue->Complete();
    }
    void Capture(unsigned index, CpuCommands* commands, uint64_t epoch, bool dx11Bridge = false)
    {
        state.ObserveSource(true);
        auto& slot = state.late.slots[index];
        auto& frame = slot.frame;
        const auto& owner = state;
        const auto previousEpoch = ::State::Instance().frameCount;
        ::State::Instance().frameCount = epoch;
#include "late-source-identity.inc"
        ::State::Instance().frameCount = previousEpoch;
        const auto recording = state.late.dx11Recording;
        if (dx11Bridge)
            state.late.dx11Recording = commands;
        state.late.Arm(slot, commands);
        state.late.dx11Recording = recording;
    }
    void Submit(unsigned index, CpuCommands* commands)
    {
        auto& slot = state.late.slots[index];
        ID3D12CommandList* lists[] { commands };
        state.lifetime.BeginSubmission(1, lists).Complete(queue.Get());
        slot.producerLifetime.BeginSubmission(1, lists).Complete(queue.Get());
        queue->Signal(slot.fence.Get(), slot.ready);
        slot.producerQueue = queue;
        slot.submitted = true;
    }
#if NR_DX11_TICKET
    void CompleteDx11(CpuCommands* commands, IDXGISwapChain* chain, uint64_t generation, uint64_t boundary)
    {
        ComPtr<CpuFence> featureFence;
        featureFence.Attach(new CpuFence);
        queue->Signal(featureFence.Get(), 1);
        renderer.CompleteDx11Finished(commands, queue.Get(), featureFence.Get(), 1, true, chain, device.Get(),
                                       generation, boundary);
    }
    void PublishDx11(unsigned index, IDXGISwapChain* chain, uint64_t generation)
    {
        const auto boundary = DlssNr::Dx11FinishedEvaluationBoundary();
        auto* commands = index % 2 ? commandsB.Get() : commandsA.Get();
        renderer.BeginDx11Finished(nullptr);
        renderer.BeginDx11Finished(commands);
        Capture(index, commands, 70);
        Submit(index, commands);
        CompleteDx11(commands, chain, generation, boundary);
    }
    uint64_t TakeDx11(IDXGISwapChain* chain, IUnknown* presentDevice, bool allowed)
    {
        // Model entry to the public Present hook, before any matching-owner checks.
        return renderer.TakeDx11Finished(chain, presentDevice, allowed, ++dx11PresentBoundary);
    }
#endif
    void Reset(unsigned index, CpuCommands* commands)
    {
        state.lifetime.ResetRecording(commands);
        state.late.slots[index].producerLifetime.ResetRecording(commands);
    }
};

static unsigned failures = 0, checks = 0;
static void Expect(const char* name, bool passed)
{
    ++checks;
    if (!passed)
        ++failures;
    std::printf("%s %s\n", passed ? "PASS" : "FAIL", name);
}

static void CheckDx11Handoff()
{
    constexpr uint64_t frame = 42;
    ::State::Instance().frameCount = 70;
    {
        Fixture f;
        f.Capture(0, f.commandsA.Get(), 70, true);
        f.Submit(0, f.commandsA.Get());
        auto& slot = f.state.late.slots[0];
        slot.dx11Frame = frame; // The DX11 bridge publishes this after successful copy-back.
        Expect("exact committed DX11 picture can use its submitted open producer on the bridge queue",
               f.state.Select(f.queue.Get(), false, frame) == &slot);
        Expect("DX11 presentation leaves the open producer storage unavailable for reuse",
               f.state.late.AcquireRing() == &f.state.late.slots[1]);
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        Expect("a repeated DX11 presentation cannot use an already consumed frame",
               f.state.Select(f.queue.Get(), false, frame) == nullptr);
    }
    {
        Fixture f;
        f.Capture(0, f.commandsA.Get(), 70, true);
        f.Submit(0, f.commandsA.Get());
        auto& slot = f.state.late.slots[0];
        // The bridge closes replay ownership at publication while its producer fence can still be pending.
        slot.producerLifetime.ResetRecording(f.commandsA.Get());
        slot.dx11Frame = frame;
        Expect("exact DX11 presentation can use a sealed producer before the GPU fence completes",
               f.state.Select(f.queue.Get(), false, frame) == &slot);
        Expect("sealing a DX11 producer does not free storage before GPU completion",
               f.state.late.AcquireRing() == &f.state.late.slots[1]);
    }
    {
        Fixture f;
        f.Capture(0, f.commandsA.Get(), 70, true);
        f.Submit(0, f.commandsA.Get());
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        Expect("DX11 presentation rejects a completed producer without copy-back commitment",
               f.state.Select(f.queue.Get(), false, frame) == nullptr);
        Expect("ordinary presentation cannot select a completed unpublished DX11 capture",
               f.state.Select(f.queue.Get()) == nullptr);
    }
    {
        Fixture f;
        f.Capture(0, f.commandsA.Get(), 70, true);
        f.state.late.slots[0].dx11Frame = frame;
        Expect("DX11 presentation requires a submitted producer even with a matching frame marker",
               f.state.Select(f.queue.Get(), false, frame) == nullptr);
    }
    {
        Fixture f;
        f.Capture(0, f.commandsA.Get(), 70, true);
        f.Submit(0, f.commandsA.Get());
        f.state.late.slots[0].dx11Frame = frame;
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        Expect("DX11 presentation rejects the prior bridge frame even with matching ordinary epoch",
               f.state.Select(f.queue.Get(), false, frame + 1) == nullptr);
    }
    {
        Fixture f;
        f.Capture(0, f.commandsA.Get(), 70, true);
        f.Submit(0, f.commandsA.Get());
        f.state.late.slots[0].dx11Frame = frame;
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        Expect("DX11 presentation rejects a foreign queue even after the exact producer completes",
               f.state.Select(f.otherQueue.Get(), false, frame) == nullptr);
    }
    {
        Fixture f;
        f.Capture(0, f.commandsA.Get(), 70);
        f.Submit(0, f.commandsA.Get());
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        Expect("DX11 presentation cannot substitute a completed ordinary capture",
               f.state.Select(f.queue.Get(), false, frame) == nullptr);
        Expect("ordinary presentation still selects that completed ordinary capture",
               f.state.Select(f.queue.Get()) == &f.state.late.slots[0]);
    }
}

#if NR_DX11_TICKET
static void CheckDx11Ticket()
{
    IDXGISwapChain chain, otherChain;
    {
        Fixture f;
        f.PublishDx11(0, &chain, DlssNr::Dx11FinishedPresentationGeneration());
        auto& slot = f.state.late.slots[0];
        Expect("matching DX11 publication seals the recording while its GPU use remains in flight",
               slot.dx11Frame && !slot.producerLifetime.HasOpenRecording(f.commandsA.Get()) &&
                   !f.state.late.Finished(slot));
        const auto frame = f.TakeDx11(&chain, f.device.Get(), true);
        Expect("the matching presentation takes its current ticket exactly once",
               frame && frame == slot.dx11Frame && f.TakeDx11(&chain, f.device.Get(), true) == 0);
        Expect("the production-issued DX11 ticket selects the sealed producer before GPU completion",
               frame && f.state.Select(f.queue.Get(), false, frame) == &slot);
    }
    {
        Fixture f;
        f.PublishDx11(0, &chain, DlssNr::Dx11FinishedPresentationGeneration());
        Expect("a foreign swapchain cannot take the ticket",
               f.TakeDx11(&otherChain, f.device.Get(), true) == 0);
    }
    {
        Fixture f;
        const auto generation = DlssNr::Dx11FinishedPresentationGeneration();
        f.PublishDx11(0, &chain, generation);
        Expect("initial allowed presentation establishes the DX11 handoff",
               f.TakeDx11(&chain, f.device.Get(), true) != 0);
        f.PublishDx11(1, &chain, generation);
        Expect("a denied matching presentation consumes the ticket and retires that capture",
               f.TakeDx11(&chain, f.device.Get(), false) == 0 &&
                   !f.state.late.slots[1].pending);
        Expect("lifting the presentation denial cannot revive the consumed ticket",
               f.TakeDx11(&chain, f.device.Get(), true) == 0);
        f.PublishDx11(2, &chain, generation);
        Expect("a fresh DX11 ticket is eligible after presentation resumes",
               f.TakeDx11(&chain, f.device.Get(), true) != 0);
    }
    {
        Fixture f;
        const auto oldGeneration = DlssNr::Dx11FinishedPresentationGeneration();
        f.PublishDx11(0, &chain, oldGeneration);
        DlssNr::InvalidateDx11FinishedPresentation();
        Expect("generation invalidation cancels a pending ticket before it can be taken",
               f.TakeDx11(&chain, f.device.Get(), true) == 0 && !f.state.late.slots[0].pending);
        const auto recordingGeneration = DlssNr::Dx11FinishedPresentationGeneration();
        const auto boundary = DlssNr::Dx11FinishedEvaluationBoundary();
        auto* commands = f.commandsB.Get();
        f.renderer.BeginDx11Finished(nullptr);
        f.renderer.BeginDx11Finished(commands);
        f.Capture(1, commands, 70);
        f.Submit(1, commands);
        DlssNr::InvalidateDx11FinishedPresentation();
        f.CompleteDx11(commands, &chain, recordingGeneration, boundary);
        Expect("resize during recording seals the old generation without publishing a ticket",
               f.state.late.slots[1].dx11Frame == 0 &&
                   !f.state.late.slots[1].producerLifetime.HasOpenRecording(f.commandsB.Get()));
        f.PublishDx11(2, &chain, DlssNr::Dx11FinishedPresentationGeneration());
        Expect("the current presentation generation can publish and take a new ticket",
               f.TakeDx11(&chain, f.device.Get(), true) != 0);
    }
    {
        Fixture f;
        const auto generation = DlssNr::Dx11FinishedPresentationGeneration();
        f.PublishDx11(0, &chain, generation);
        const auto first = f.TakeDx11(&chain, f.device.Get(), true);
        const auto boundary = DlssNr::Dx11FinishedEvaluationBoundary();
        auto* commands = f.commandsB.Get();
        f.renderer.BeginDx11Finished(nullptr);
        f.renderer.BeginDx11Finished(commands);
        f.Capture(1, commands, 70);
        f.Submit(1, commands);
        const auto earlyPresent = f.TakeDx11(&chain, f.device.Get(), true);
        f.CompleteDx11(commands, &chain, generation, boundary);
        Expect("successful copy-back cannot publish a capture after its presentation boundary passed",
               first && !earlyPresent && !f.state.late.slots[1].dx11Frame &&
                   f.TakeDx11(&chain, f.device.Get(), true) == 0);
    }
    {
        Fixture f;
        const auto generation = DlssNr::Dx11FinishedPresentationGeneration();
        f.PublishDx11(0, &chain, generation);
        const auto first = f.TakeDx11(&chain, f.device.Get(), true);
        const auto boundary = DlssNr::Dx11FinishedEvaluationBoundary();
        auto* commands = f.commandsB.Get();
        f.renderer.BeginDx11Finished(nullptr);
        const auto earlyPresent = f.TakeDx11(&chain, f.device.Get(), true);
        f.renderer.BeginDx11Finished(commands);
        f.Capture(1, commands, 70);
        f.Submit(1, commands);
        f.CompleteDx11(commands, &chain, generation, boundary);
        Expect("Present between evaluation entry and command recording makes the pending evaluation stale",
               first && !earlyPresent && !f.state.late.slots[1].dx11Frame &&
                   f.TakeDx11(&chain, f.device.Get(), true) == 0);
    }
    {
        Fixture f;
        f.PublishDx11(0, &chain, DlssNr::Dx11FinishedPresentationGeneration());
        const auto first = f.TakeDx11(&chain, f.device.Get(), true);
        auto& late = f.state.late;
        auto& oldSlot = late.slots[0];
        // Seed the held and transfer history produced by composition after the first handoff.
        late.heldValid = oldSlot.responseValid = oldSlot.cleanSceneValid = true;
        late.heldSlot = &oldSlot;
        late.heldSlotSerial = oldSlot.serial;

        DlssNr::InvalidateDx11FinishedPresentation();
        const auto generation = DlssNr::Dx11FinishedPresentationGeneration();
        const auto boundary = DlssNr::Dx11FinishedEvaluationBoundary();
        f.renderer.BeginDx11Finished(nullptr);
        const bool clearedBeforePublication =
            !late.presentationChain && !late.presentationPaused && !late.dx11PresentationGeneration &&
            !late.heldValid && !late.heldSlot && !late.heldSlotSerial && !oldSlot.responseValid &&
            !oldSlot.cleanSceneValid && f.state.nr.reset;

        auto* commands = f.commandsB.Get();
        f.renderer.BeginDx11Finished(commands);
        f.Capture(1, commands, 70);
        f.Submit(1, commands);
        f.CompleteDx11(commands, &chain, generation, boundary);
        const auto next = f.TakeDx11(&chain, f.device.Get(), true);
        Expect("reusing the swapchain address clears old history before the first new-generation publication",
               first && clearedBeforePublication && next && next != first);
    }
    {
        Fixture f;
        ComPtr<CpuDevice> otherDevice;
        otherDevice.Attach(new CpuDevice);
        f.PublishDx11(0, &chain, DlssNr::Dx11FinishedPresentationGeneration());
        Expect("a matching swapchain with a different device cannot take or later retry the ticket",
               f.TakeDx11(&chain, otherDevice.Get(), true) == 0 &&
                   f.TakeDx11(&chain, f.device.Get(), true) == 0);
    }
}
#endif

static void CheckRingBackPressure()
{
    Fixture f;
    size_t firstProducerSignals = 0, firstConsumerSignals = 0;
    bool acquiredEachSlot = true;
    for (unsigned index = 0; index < 4; ++index)
    {
        auto& slot = f.state.late.slots[index];
        acquiredEachSlot &= f.state.late.AcquireRing() == &slot;
        ::State::Instance().frameCount = 80 + index;
        f.Capture(index, f.commandsA.Get(), 80 + index);
        f.Submit(index, f.commandsA.Get());
        if (index == 0)
            firstProducerSignals = f.queue->signals.size();
        // Model a successful composition's fence, leaving its work in flight when the producer list resets.
        Expect("current source can be selected while previous compositions are in flight",
               f.state.Select(f.queue.Get(), true) == &slot);
        slot.consumerReady = slot.done = slot.ready + 1;
        f.queue->Signal(slot.fence.Get(), slot.consumerReady);
        if (index == 0)
            firstConsumerSignals = f.queue->signals.size() - firstProducerSignals;
        f.Reset(index, f.commandsA.Get());
    }
    Expect("four-slot ring accepts a current capture with three prior pictures in flight", acquiredEachSlot);
    Expect("saturated ring skips acquisition while all slots are in flight", f.state.late.AcquireRing() == nullptr);
    f.queue->CompleteThrough(firstProducerSignals);
    Expect("producer completion alone cannot recycle the outstanding composition slot",
           f.state.late.AcquireRing() == nullptr);
    f.queue->CompleteThrough(firstConsumerSignals);
    Expect("only the first fully completed slot is reusable while three later pictures remain in flight",
           f.state.late.AcquireRing() == &f.state.late.slots[0] && !f.state.late.Finished(f.state.late.slots[1]) &&
               !f.state.late.Finished(f.state.late.slots[2]) && !f.state.late.Finished(f.state.late.slots[3]));
}

int main()
{
    CheckDx11Handoff();
#if NR_DX11_TICKET
    CheckDx11Ticket();
#endif
    CheckRingBackPressure();
    {
        Fixture f;
        ::State::Instance().frameCount = 70;
        f.Capture(0, f.commandsA.Get(), 70);
        f.Submit(0, f.commandsA.Get());
        Expect("open producer cannot cross a foreign presentation queue",
               f.state.Select(f.otherQueue.Get(), true) == nullptr);
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        Expect("a skipped handoff cannot resurrect A on a later picture without a new Evaluate",
               f.state.Select(f.queue.Get(), true) == nullptr);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 70;
        f.Capture(0, f.commandsA.Get(), 70);
        Expect("unsubmitted source is not a current handoff", f.state.Select(f.queue.Get(), true) == nullptr);
        f.Submit(0, f.commandsA.Get());
        f.queue->Complete();
        f.Reset(0, f.commandsA.Get());
        Expect("a late initial submission does not resurrect an already skipped app picture",
               f.state.Select(f.queue.Get(), true) == nullptr);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 70;
        f.Capture(0, f.commandsA.Get(), 70);
        f.Submit(0, f.commandsA.Get());
        auto& slot = f.state.late.slots[0];
        ID3D12CommandList* lists[] { f.commandsA.Get() };
        auto replay = slot.producerLifetime.BeginSubmission(1, lists);
        Expect("pending replay cannot authorize ordered reads", !f.state.late.ReadyForHandoff(slot, f.queue.Get()));
        replay.Complete(f.queue.Get());
        Expect("completed submission notification restores same-queue ordering",
               f.state.late.ReadyForHandoff(slot, f.queue.Get()));
        slot.consumerReady = slot.done = slot.ready + 1;
        Expect("owned allocator remains protected while a prior consumer is in flight",
               !f.state.late.ReadyForHandoff(slot, f.queue.Get()));
        f.queue->Signal(slot.fence.Get(), slot.consumerReady);
        f.queue->Complete();
        Expect("consumer completion is separate from replayable producer closure",
               f.state.late.ReadyForHandoff(slot, f.queue.Get()) && !f.state.late.Finished(slot));
        slot.quarantined = true;
        Expect("quarantined source cannot authorize either consumption or reuse",
               !f.state.late.ReadyForHandoff(slot, f.queue.Get()) && !f.state.late.Finished(slot));
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 70;
        f.Capture(0, f.commandsA.Get(), 70);
        f.queue->failSignal = true;
        f.Submit(0, f.commandsA.Get());
        Expect("failed tracker signal cannot authorize a trusted handoff",
               f.state.Select(f.queue.Get(), true) == nullptr);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 70;
        f.Capture(0, f.commandsA.Get(), 70);
        f.Submit(0, f.commandsA.Get());
        static_cast<CpuFence*>(f.state.late.slots[0].fence.Get())->completed = UINT64_MAX;
        Expect("device-removed slot fence cannot authorize a trusted handoff",
               f.state.Select(f.queue.Get(), true) == nullptr);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 70;
        f.Capture(0, f.commandsA.Get(), 70);
        f.Submit(0, f.commandsA.Get());
        Expect("trusted game handoff consumes current input ordered on the render queue without a CPU wait",
               f.state.Select(f.queue.Get(), true) == &f.state.late.slots[0]);
        Expect("ordered handoff does not make the replayable producer storage reusable",
               !f.state.late.Finished(f.state.late.slots[0]) && f.state.late.AcquireRing() != &f.state.late.slots[0]);
        Expect("generic display Present cannot consume the same open recording",
               f.state.Select(f.queue.Get(), false) == nullptr);
        f.queue->Complete();
        Expect("a second handoff cannot apply the already-consumed capture again",
               f.state.Select(f.queue.Get(), true) == nullptr);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 70;
        f.Capture(0, f.commandsA.Get(), 70);
        f.Submit(0, f.commandsA.Get());
        f.queue->Complete();
        Expect("trusted handoff after GPU completion still does not require producer Reset",
               f.state.Select(f.queue.Get(), true) == &f.state.late.slots[0]);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 11;
        f.Capture(0, f.commandsA.Get(), 11);
        f.Submit(0, f.commandsA.Get());
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        f.state.sourceSequence = f.state.late.slots[0].frame.SourceSequence = 0;
        Expect("unknown zero source identity cannot authorize a live correction",
               f.state.Select(f.queue.Get()) == nullptr);
        f.Capture(0, f.commandsA.Get(), 11);
        f.Submit(0, f.commandsA.Get());
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        Expect("known matching source identity preserves current completed correction",
               f.state.Select(f.queue.Get()) == &f.state.late.slots[0]);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 11;
        f.Capture(0, f.commandsA.Get(), 11);
        f.Submit(0, f.commandsA.Get());
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        f.Capture(1, f.commandsB.Get(), 11);
        f.state.late.Say("Applying NR to the finished picture.");
        const auto logs = statusLogs;
        Expect("unsubmitted current source leaves picture without a correction",
               f.state.Select(f.queue.Get()) == nullptr);
        Expect("unsubmitted current source replaces prior running status with waiting",
               f.state.late.status.find("Waiting") != std::string::npos && statusLogs == logs + 1);
        f.state.Select(f.queue.Get());
        Expect("repeated unavailable current source does not repeat status logs", statusLogs == logs + 1);
        Expect("identity filtering retires submitted metadata but retains current producer ownership",
               !f.state.late.slots[0].pending && f.state.late.slots[1].pending && f.state.late.reset &&
                   !f.state.late.slots[1].producerLifetime.Idle() && !f.state.lifetime.Idle());
        f.Submit(1, f.commandsB.Get());
        f.queue->Complete();
        f.state.Select(f.queue.Get());
        Expect("submitted open current producer retains specific reset/completion waiting reason",
               f.state.late.status.find("producer") != std::string::npos);
        const auto producerLogs = statusLogs;
        f.state.Select(f.queue.Get());
        Expect("repeated producer waiting does not toggle a generic status", statusLogs == producerLogs);
        f.Reset(1, f.commandsB.Get());
        f.state.late.Say("Applying NR to the finished picture.");
        const auto runningLogs = statusLogs;
        Expect("completed current source selected without a transient waiting status",
               f.state.Select(f.queue.Get()) == &f.state.late.slots[1] && statusLogs == runningLogs);
        f.state.Select(f.queue.Get());
        Expect("repeated eligible current source never toggles running to waiting", statusLogs == runningLogs);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 100;
        f.Capture(0, f.commandsA.Get(), 1);
        f.Submit(0, f.commandsA.Get());
        f.Capture(1, f.commandsB.Get(), 100);
        Expect("stale submitted retirement retains in-flight producer ownership",
               f.state.Select(f.queue.Get()) == nullptr && !f.state.late.slots[0].pending &&
                   !f.state.late.slots[0].producerLifetime.Idle() && !f.state.lifetime.Idle());
        Expect("retired in-flight source remains unavailable for storage reuse",
               f.state.late.AcquireRing() == &f.state.late.slots[2]);
    }
    {
        Fixture f;
        for (unsigned index = 0; index < 4; ++index)
        {
            auto* cmd = index % 2 ? f.commandsB.Get() : f.commandsA.Get();
            ::State::Instance().frameCount = 50 + index;
            f.Capture(index, cmd, 50 + index);
            f.Submit(index, cmd);
        }
        Expect("replayable submitted captures fill the ring before reset", f.state.late.AcquireRing() == nullptr);
        Expect("latest unready source cannot consume older ring entries", f.state.Select(f.queue.Get()) == nullptr);
        for (unsigned index = 0; index < 4; ++index)
            f.Reset(index, index % 2 ? f.commandsB.Get() : f.commandsA.Get());
        Expect("retired submitted ring entries remain unavailable until GPU completion",
               f.state.late.AcquireRing() == nullptr);
        f.queue->Complete();
        Expect("stale submitted metadata retirement restores ring acquisition after reset and completion",
               f.state.late.AcquireRing() == &f.state.late.slots[0]);
        Expect("skipped source histories reset without retiring the latest pending capture",
               f.state.late.reset && f.state.late.slots[3].pending);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 11;
        f.Capture(0, f.commandsA.Get(), 11);
        f.Capture(1, f.commandsB.Get(), 11);
        f.state.Select(f.queue.Get());
        Expect("stale unsubmitted recording keeps pending and unsignalled completion metadata",
               f.state.late.slots[0].pending && f.state.late.slots[0].done == f.state.late.slots[0].ready &&
                   !f.state.late.slots[0].producerLifetime.Idle());
        f.Reset(0, f.commandsA.Get());
        Expect("discarded unsubmitted recording recovers through production DiscardUnsubmitted",
               f.state.late.AcquireRing() == &f.state.late.slots[0] && !f.state.late.slots[0].pending &&
                   f.state.late.slots[0].done == f.state.late.slots[0].ready - 1);
    }
    // Distinct app scenes A/B carry literal identity, independent of the counter under test.
    // The first Evaluate fallback and the next swapchain-derived stamp both produce epoch 1.
    {
        ::State::Instance() = {};
        uint64_t wrapperCounter = 0;
        Fixture f;
        const auto stampA = EvaluateStamp();
        f.Capture(0, f.commandsA.Get(), stampA);
        f.Submit(0, f.commandsA.Get());
        f.queue->Complete();
        Expect("current A is unready before producer reset", f.state.Select(f.queue.Get()) == nullptr);
        WrappedPresentAdvance(wrapperCounter);
        f.Reset(0, f.commandsA.Get());
        const auto stampB = EvaluateStamp();
        Expect("production counters alias two distinct startup app frames", stampA == 1 && stampB == 1);
        f.Capture(1, f.commandsB.Get(), stampB);
        f.Submit(1, f.commandsB.Get());
        f.queue->Complete();
        Expect("current B remains unready despite completed GPU work", !f.state.late.Finished(f.state.late.slots[1]));
        const auto* selected = f.state.Select(f.queue.Get());
        Expect("same epoch must not authorize prior scene A on current scene B", selected == nullptr);
        if (selected == &f.state.late.slots[0])
            std::puts("WITNESS A selected for B even under strict numeric epoch equality; A gain at x=1 would be "
                      "applied to B at x=1, not moved to x=2.");
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 41;
        Config::Instance()->DlssNrRunBeforeSr.value = false;
        Config::Instance()->DlssNrDeferredDlss.value = false;
        f.Capture(0, f.commandsA.Get(), 41);
        f.state.late.slots[0].residualOnly = false;
        f.Submit(0, f.commandsA.Get());
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        Expect("current source A is eligible before another source evaluation",
               f.state.Select(f.queue.Get()) == &f.state.late.slots[0]);
        f.state.ObserveSource(false);
        Expect("after seam retains live source A identity", f.state.Select(f.queue.Get()) == &f.state.late.slots[0]);
        // Actual before-seam clock advances before Late::Capture reaches its actual
        // unsupported-clone early return. No Arm runs and no new captured serial exists.
        f.state.ObserveSource(true);
        f.state.late.CaptureUnsupportedGuides(f.commandsB.Get());
        const auto& old = f.state.late.slots[0];
        Expect("failed pre-Arm source B advances identity without changing captured serial",
               f.state.sourceSequence == 2 && old.frame.SourceSequence == 1 && old.serial == 1 &&
                   f.state.late.serial == 1 && old.pending);
        Expect("failed newer source B must not receive the latest-serial correction from A",
               f.state.Select(f.queue.Get()) == nullptr);
        Expect("native handoff must also reject latest-serial A after source B fails pre-Arm",
               f.state.Select(f.queue.Get(), true) == nullptr);
        Config::Instance()->DlssNrDeferredDlss.value = true;
        Config::Instance()->DlssNrRunBeforeSr.value = true;
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 11;
        f.Capture(0, f.commandsA.Get(), 10);
        f.Submit(0, f.commandsA.Get());
        f.Reset(0, f.commandsA.Get());
        f.Capture(1, f.commandsB.Get(), 11);
        f.Submit(1, f.commandsB.Get());
        f.queue->Complete();
        Expect("prior epoch A must not substitute for unready current B", f.state.Select(f.queue.Get()) == nullptr);
        f.Reset(1, f.commandsB.Get());
        Expect("completed current B is selected when its producer is reset",
               f.state.Select(f.queue.Get()) == &f.state.late.slots[1]);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 30;
        f.Capture(0, f.commandsA.Get(), 20);
        f.Submit(0, f.commandsA.Get());
        f.Reset(0, f.commandsA.Get());
        f.Capture(1, f.commandsB.Get(), 30);
        f.Submit(1, f.commandsB.Get());
        f.queue->Complete();
        Expect("native handoff consumes ordered current B rather than old A",
               f.state.Select(f.queue.Get(), true) == &f.state.late.slots[1]);
        f.Reset(1, f.commandsB.Get());
        ::State::Instance().frameCount = 99;
        Expect("unrelated generated-frame counters do not re-admit already consumed B",
               f.state.Select(f.queue.Get(), true) == nullptr);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 11;
        f.Capture(0, f.commandsA.Get(), 11);
        f.Submit(0, f.commandsA.Get());
        f.Reset(0, f.commandsA.Get());
        Expect("current capture is unready until its producer fence completes",
               f.state.Select(f.queue.Get()) == nullptr);
        f.queue->Complete();
        Expect("completed current capture works across a different composition queue",
               f.state.Select(f.otherQueue.Get()) == &f.state.late.slots[0]);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 11;
        f.Capture(0, f.commandsA.Get(), 10);
        f.Submit(0, f.commandsA.Get());
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        f.Capture(1, f.commandsB.Get(), 11);
        Expect("newer unsubmitted capture must block old completed fallback", f.state.Select(f.queue.Get()) == nullptr);
        // Cancel/quarantine may invalidate a capture without making its in-flight storage reusable.
        // Its newer captured-render serial still cannot make old A the correction for current B.
        f.state.late.slots[1].frame.OutputWidth = 0;
        Expect("newer invalidated capture must not make old A current", f.state.Select(f.queue.Get()) == nullptr);
    }
    {
        Fixture f;
        ::State::Instance().frameCount = 11;
        f.Capture(0, f.commandsA.Get(), 10);
        f.Submit(0, f.commandsA.Get());
        f.Reset(0, f.commandsA.Get());
        f.queue->Complete();
        f.state.late.slots[0].pending = false;
        f.Capture(1, f.commandsB.Get(), 11);
        Config::Instance()->DlssNrHoldFrame.value = true;
        f.state.inputHold.active = true;
        f.state.inputHold.generation = 7;
        f.state.late.heldValid = true;
        f.state.late.heldGeneration = 7;
        f.state.late.heldSlot = &f.state.late.slots[0];
        f.state.late.heldSlotSerial = f.state.late.slots[0].serial;
        f.Submit(1, f.commandsB.Get());
        f.queue->Complete();
        f.state.late.Say("Applying pre-SR changes to the finished picture.");
        const auto heldLogs = statusLogs;
        Expect("explicit same-generation held-picture fallback remains eligible",
               f.state.Select(f.queue.Get()) == &f.state.late.slots[0]);
        Expect("paired held fallback does not temporarily report live producer waiting", statusLogs == heldLogs);
        f.state.late.heldGeneration = 6;
        Expect("held fallback rejects a different held-picture generation", f.state.Select(f.queue.Get()) == nullptr);
        Config::Instance()->DlssNrHoldFrame.value = false;
    }
    std::printf("%u checks, %u failures; CPU production-backed selection only, no graphics runtime.\n", checks,
                failures);
    return failures ? 1 : 0;
}
