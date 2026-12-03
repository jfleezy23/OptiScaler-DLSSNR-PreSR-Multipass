#pragma once

namespace DlssNrDetailReuse
{
struct PolicyFacts
{
    bool enabled = false;
    bool internalFg = false, nativeFg = false, externalFg = false;
    bool beforeUpscale = false, finishedPicture = false, denoiseFirst = false;
    bool deferred = false, spatial = false, vulkan = false, motionValid = true;
};

constexpr const char* BlockReason(const PolicyFacts& f)
{
    if (!f.enabled)
        return "Off";
    if (f.internalFg || f.nativeFg || f.externalFg)
        return "Disabled while frame generation owns the frames";
    if (f.vulkan || f.beforeUpscale || f.finishedPicture || f.denoiseFirst || f.deferred || f.spatial)
        return "Requires ordinary post-upscale DirectX 12 NR";
    if (!f.motionValid)
        return "Requires valid game motion vectors and jitter metadata";
    return nullptr;
}
// Conservative shared menu/runtime observation. External ownership is startup-only;
// a provider whose off state cannot be established remains excluded.
bool FrameGenerationInUse();

// Detail invalidation alone cannot erase the fact that the temporal model missed a frame.
constexpr bool NeedsModelReset(bool modelSkipped, bool reused, bool composed, bool reset)
{
    return !reused && modelSkipped && !composed && !reset;
}
} // namespace DlssNrDetailReuse
