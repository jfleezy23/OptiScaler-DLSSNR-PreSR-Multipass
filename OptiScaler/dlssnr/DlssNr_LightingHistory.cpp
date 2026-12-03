#include "pch.h"
#include "DlssNr_LightingHistory.h"
#include <Util.h>
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace
{
template <class T> T* Identity(T* object)
{
    T* real = nullptr;
    return object && Util::CheckForRealObject(__FUNCTION__, object, (IUnknown**) &real) ? real : object;
}
void Check(HRESULT result)
{
    if (FAILED(result))
        throw std::runtime_error("Private NR lighting resource allocation failed");
}
void Barrier(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
             D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = { resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after };
    cmd->ResourceBarrier(1, &barrier);
}
void Copy(ID3D12GraphicsCommandList* cmd, ID3D12Resource* texture, ID3D12Resource* buffer,
          const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint, bool toTexture)
{
    D3D12_TEXTURE_COPY_LOCATION tex {}, buf {};
    tex.pResource = texture;
    tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    buf.pResource = buffer;
    buf.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    buf.PlacedFootprint = footprint;
    cmd->CopyTextureRegion(toTexture ? &tex : &buf, 0, 0, 0, toTexture ? &buf : &tex, nullptr);
}
D3D12_RESOURCE_DESC Texture(unsigned w, unsigned h)
{
    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = w;
    desc.Height = h;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R32_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return desc;
}
D3D12_RESOURCE_DESC Buffer(uint64_t bytes)
{
    auto desc = Texture(1, 1);
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    return desc;
}
uint64_t Charge(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc)
{
    const auto info = device->GetResourceAllocationInfo(0, 1, &desc);
    if (!info.SizeInBytes || info.SizeInBytes > DlssNr::LightingHistoryDx12::ByteBudget)
        throw std::runtime_error("Private NR lighting allocation exceeds budget");
    return info.SizeInBytes;
}
Microsoft::WRL::ComPtr<ID3D12Resource> Create(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc,
                                              D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    Microsoft::WRL::ComPtr<ID3D12Resource> result;
    Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&result)));
    return result;
}
} // namespace

namespace DlssNr
{
void LightingHistoryDx12::Frame::RecordInput(ID3D12GraphicsCommandList* cmd) const
{
    Copy(cmd, incoming.Get(), upload.Get(), footprint, true);
    Barrier(cmd, incoming.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}
void LightingHistoryDx12::Frame::RecordReadback(ID3D12GraphicsCommandList* cmd) const
{
    Barrier(cmd, payload.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Copy(cmd, payload.Get(), readback.Get(), footprint, false);
    Barrier(cmd, payload.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(cmd, incoming.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
}
void LightingHistoryDx12::Frame::RestoreWithoutReadback(ID3D12GraphicsCommandList* cmd, bool payloadReadable) const
{
    if (payloadReadable)
        Barrier(cmd, payload.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(cmd, incoming.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
}
LightingHistoryDx12::~LightingHistoryDx12()
{
    // Same fail-safe policy as NR ownership: an unresolved driver recording is
    // not permission to release mapped inputs/resources still referenced by it.
    if (!Idle())
        for (auto& frame : frames)
            frame.release();
}
void LightingHistoryDx12::ReleasePin(Frame& frame)
{
    if (frame.predecessor)
    {
        --frame.predecessor->cpuPins;
        frame.predecessor = nullptr;
    }
}
auto LightingHistoryDx12::Acquire(ID3D12Device* device, ID3D12GraphicsCommandList* cmd, Key key) -> Frame*
{
    if (!device || !cmd || !key.epoch || !key.source || !key.width || !key.height || key.width > 16384 ||
        key.height > 16384)
        return nullptr;
    const auto gridW = (key.width + 7) / 8, gridH = (key.height + 7) / 8;
    if (gridW * 3 > 16384 || gridH * 3 + 1 > 16384)
        return nullptr;
    // Select from actual device allocation charges, never transient pool occupancy.
    // Reuse the resolution's deterministic decision; avoid allocation queries each frame.
    const auto known = std::find_if(frames.begin(), frames.end(), [=](const auto& slot)
                                    { return slot && slot->gridWidth == gridW && slot->gridHeight == gridH; });
    bool distribution = known != frames.end() && (*known)->sourceDistribution;
    if (known == frames.end())
    {
        const auto candidate = Texture(gridW * 3, gridH * 3 + 1);
        uint64_t bytes = 0;
        device->GetCopyableFootprints(&candidate, 0, 1, 0, nullptr, nullptr, nullptr, &bytes);
        if (bytes && bytes <= ByteBudget)
        {
            // This is an optional capability probe, not a committed allocation. A rejected
            // nine-field query must still allow the original eight-field allocation attempt.
            const auto buffer = Buffer(bytes);
            distribution = SourceDistributionFits(device->GetResourceAllocationInfo(0, 1, &candidate).SizeInBytes,
                                                  device->GetResourceAllocationInfo(0, 1, &buffer).SizeInBytes);
        }
    }
    std::unique_ptr<Frame>* available = nullptr;
    for (auto& slot : frames)
        if (!slot || (slot.get() != latest && !slot->cpuPins && !slot->pending && slot->lifetime.Idle()))
        {
            available = &slot;
            if (slot && slot->gridWidth == gridW && slot->gridHeight == gridH)
                break;
        }
    if (!available)
    {
        ++exhausted;
        DropLatest();
        return nullptr;
    }
    if (!*available || (*available)->gridWidth != gridW || (*available)->gridHeight != gridH)
    {
        auto frame = std::make_unique<Frame>();
        frame->gridWidth = gridW;
        frame->gridHeight = gridH;
        // Nine scalars use 3x3 R32 cells. If two such generations cannot fit, 4x2
        // R32 cells retain the original eight fields, row bytes and history behavior.
        // Row zero is reserved for the immutable predecessor-admission flag.
        frame->sourceDistribution = distribution;
        frame->textureHeight = gridH * (distribution ? 3 : 2) + 1;
        const auto texture = Texture(gridW * (distribution ? 3 : 4), frame->textureHeight);
        device->GetCopyableFootprints(&texture, 0, 1, 0, &frame->footprint, nullptr, nullptr, &frame->copyBytes);
        if (!frame->copyBytes || frame->copyBytes > ByteBudget)
            return nullptr;
        const auto buffer = Buffer(frame->copyBytes);
        frame->allocationBytes = 2 * Charge(device, texture) + 2 * Charge(device, buffer);
        if (*available)
        {
            allocated -= (*available)->allocationBytes;
            available->reset(); // Proven idle/unpinned; never destroy unresolved GPU resources to make room.
        }
        // Resolution growth may need more than one old slot's allocation. A
        // trailing empty slot must not trap the pool at its old high-water mark.
        for (auto& old : frames)
            if (frame->allocationBytes > ByteBudget - allocated && &old != available && old && old.get() != latest &&
                !old->pending && !old->cpuPins && old->lifetime.Idle())
            {
                allocated -= old->allocationBytes;
                old.reset();
            }
        if (frame->allocationBytes > ByteBudget - allocated)
        {
            ++exhausted;
            DropLatest();
            return nullptr;
        }
        frame->incoming = Create(device, texture, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
        frame->payload = Create(device, texture, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        frame->upload = Create(device, buffer, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        frame->readback = Create(device, buffer, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_RANGE empty { 0, 0 }, read { 0, static_cast<SIZE_T>(frame->copyBytes) };
        Check(frame->upload->Map(0, &empty, &frame->uploadBytes));
        void* mapped = nullptr;
        Check(frame->readback->Map(0, &read, &mapped));
        frame->readbackBytes = mapped;
        std::memset(frame->uploadBytes, 0, static_cast<size_t>(frame->copyBytes));
        allocated += frame->allocationBytes;
        *available = std::move(frame);
    }
    auto& frame = **available;
    frame.lifetime.BeginGeneration();
    frame.lifetime.Record(cmd);
    frame.current = frame.lifetime.UnsubmittedRecordingProbe(cmd);
    frame.produced = frame.lifetime.SingleSubmissionCompletionProbe(cmd);
    if (!frame.current())
    {
        frame.lifetime.ResetRecording(cmd);
        DropLatest();
        return nullptr;
    }
    frame.key = key;
    frame.commands = Identity(static_cast<ID3D12CommandList*>(cmd));
    frame.pending = true;
    frame.frozen = false;
    frame.jitterX = frame.jitterY = 0;
    frame.jitterValid = frame.jittered = false;
    *static_cast<float*>(frame.uploadBytes) = 0;
    if (latest && latest->key.epoch == key.epoch && latest->key.source < key.source &&
        key.source - latest->key.source == 1 && latest->key.width == key.width && latest->key.height == key.height &&
        latest->sourceDistribution == frame.sourceDistribution)
    {
        frame.predecessor = latest;
        ++latest->cpuPins;
    }
    return &frame;
}
void LightingHistoryDx12::Freeze(Frame& frame)
{
    if (frame.frozen)
        return;
    frame.frozen = true;
    frame.pending = false;
    auto* previous = frame.predecessor;
    // Inert completion -> memcpy interval under the caller's State lock. No
    // allocation/collection, GPU work, logging or releasing COM ownership here.
    const bool ready = previous && previous->produced && previous->produced();
    if (ready)
    {
        std::memcpy(frame.uploadBytes, previous->readbackBytes, static_cast<size_t>(frame.copyBytes));
        *static_cast<float*>(frame.uploadBytes) = 1;
        ++admitted;
    }
    else
        ++unavailable;
    ReleasePin(frame);
    frame.current = {};
}
GpuSubmission LightingHistoryDx12::BeginSubmission(UINT count, ID3D12CommandList* const* lists)
{
    if (!count || !lists)
        return {};
    for (auto& frame : frames)
        if (frame && frame->pending)
        {
            if (!frame->current || !frame->current())
            {
                frame->pending = false;
                frame->frozen = true; // Keep initialized flag0; discarded work must never mutate another generation.
                ReleasePin(*frame);
                frame->current = {};
                continue;
            }
            for (UINT i = 0; i < count; ++i)
                if (Identity(lists[i]) == frame->commands)
                {
                    Freeze(*frame);
                    break;
                }
        }
    std::array<GpuSubmission, MaxSlots> captured;
    bool any = false;
    for (unsigned i = 0; i < MaxSlots; ++i)
        if (frames[i])
        {
            captured[i] = frames[i]->lifetime.BeginSubmission(count, lists);
            any |= bool(captured[i]);
        }
    if (!any)
        return {};
    auto pending = std::make_shared<std::array<GpuSubmission, MaxSlots>>(std::move(captured));
    return GpuSubmission(
        [pending](ID3D12CommandQueue* queue)
        {
            for (auto& item : *pending)
                item.CompleteNoThrow(queue);
        });
}
void LightingHistoryDx12::ResetRecording(ID3D12CommandList* cmd)
{
    const auto* identity = Identity(cmd);
    for (auto& frame : frames)
        if (frame)
        {
            frame->lifetime.ResetRecording(cmd);
            if (frame->pending && frame->commands == identity)
            {
                frame->pending = false;
                frame->frozen = true;
                ReleasePin(*frame);
                frame->current = {};
            }
        }
}
void LightingHistoryDx12::QuarantineSubmission(UINT count, ID3D12CommandList* const* lists)
{
    for (auto& frame : frames)
        if (frame)
        {
            frame->lifetime.QuarantineSubmission(count, lists);
            if (frame->pending && frame->current && !frame->current())
            {
                frame->pending = false;
                frame->frozen = true; // NO upload rewrite after failed preparation.
                ReleasePin(*frame);
                frame->current = {};
            }
        }
}
bool LightingHistoryDx12::Idle()
{
    // A destroyed unsubmitted list may have no later Begin/Reset notification.
    // Retire only its exact watched generation; never alter frozen GPU inputs.
    for (auto& frame : frames)
        if (frame && frame->pending && (!frame->current || !frame->current()))
        {
            frame->pending = false;
            frame->frozen = true;
            ReleasePin(*frame);
            frame->current = {};
        }
    return std::all_of(frames.begin(), frames.end(), [](const auto& frame)
                       { return !frame || (!frame->pending && !frame->cpuPins && frame->lifetime.Idle()); });
}
void LightingHistoryDx12::FinishSubmitted()
{
    for (auto& frame : frames)
        if (frame)
            frame->lifetime.FinishSubmitted();
}
} // namespace DlssNr
