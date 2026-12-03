#pragma once
#include "DlssNr_GpuLifetime.h"
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <memory>

namespace DlssNr
{
// Caller serializes every method with the owning State mutex, including the
// completion-query -> CPU copy interval. There are no inter-frame GPU reads.
class LightingHistoryDx12
{
  public:
    struct Key
    {
        uint64_t epoch = 0, source = 0;
        uint32_t width = 0, height = 0;
    };
    struct Frame
    {
        GpuLifetime lifetime;
        Microsoft::WRL::ComPtr<ID3D12Resource> incoming, payload, upload, readback;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint {};
        void* uploadBytes = nullptr;
        const void* readbackBytes = nullptr;
        uint64_t copyBytes = 0, allocationBytes = 0;
        uint32_t gridWidth = 0, gridHeight = 0, textureHeight = 0;
        bool sourceDistribution = false;
        Key key;
        Frame* predecessor = nullptr;
        unsigned cpuPins = 0;
        bool pending = false, frozen = false;
        ID3D12CommandList* commands = nullptr; // identity only, never dereferenced
        std::function<bool()> current, produced;
        float jitterX = 0, jitterY = 0;
        bool jitterValid = false, jittered = false;
        void RecordInput(ID3D12GraphicsCommandList* cmd) const;
        // Payload enters readable after extraction; incoming enters readable after RecordInput.
        void RecordReadback(ID3D12GraphicsCommandList* cmd) const;
        void RestoreWithoutReadback(ID3D12GraphicsCommandList* cmd, bool payloadReadable) const;
    };
    static constexpr unsigned MaxSlots = 8;
    static constexpr uint64_t ByteBudget = 128ULL * 1024 * 1024;
    static constexpr bool SourceDistributionFits(uint64_t textureBytes, uint64_t bufferBytes)
    {
        // Two generations, each with two textures and two buffers. Bound before adding
        // so an invalid UINT64_MAX allocation query cannot wrap into an admission.
        return textureBytes && bufferBytes && textureBytes <= ByteBudget / 4 && bufferBytes <= ByteBudget / 4 &&
               textureBytes + bufferBytes <= ByteBudget / 4;
    }
    ~LightingHistoryDx12();
    Frame* Acquire(ID3D12Device* device, ID3D12GraphicsCommandList* cmd, Key key);
    void Publish(Frame* frame) { latest = frame; }
    void DropLatest() { latest = nullptr; }
    GpuSubmission BeginSubmission(UINT count, ID3D12CommandList* const* lists);
    void ResetRecording(ID3D12CommandList* cmd);
    void QuarantineSubmission(UINT count, ID3D12CommandList* const* lists);
    bool Idle();
    void FinishSubmitted();
    uint64_t AllocatedBytes() const { return allocated; }
    uint64_t admitted = 0, unavailable = 0, exhausted = 0;

  private:
    std::array<std::unique_ptr<Frame>, MaxSlots> frames;
    Frame* latest = nullptr;
    uint64_t allocated = 0;
    static void ReleasePin(Frame& frame);
    void Freeze(Frame& frame);
};
} // namespace DlssNr
