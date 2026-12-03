#pragma once
#include <cmath>
namespace DlssNr
{
struct LightingFacts
{
    bool supportedRoute = false, typedUav = false, guides = false;
    unsigned renderWidth = 0, renderHeight = 0, width = 0, height = 0;
    float frameTimeMs = 0, preExposure = 0;
};
inline bool LightingSupported(const LightingFacts& f)
{
    return f.supportedRoute && f.typedUav && f.guides && f.width && f.height && f.renderWidth == f.width &&
           f.renderHeight == f.height && std::isfinite(f.frameTimeMs) && f.frameTimeMs > 0 && f.frameTimeMs <= 100 &&
           std::isfinite(f.preExposure) && f.preExposure >= 1e-6f && f.preExposure <= 1e6f;
}
// Provenance is supplied only by the successful ordinary native DLSS/DLSSD pipeline.
// Neither raw jitter equality nor a zero motion vector establishes this contract.
inline bool LightingResolvedSource(bool nativeDlss, bool beforeUpscale, bool interop, bool outputScaled)
{
    return nativeDlss && !beforeUpscale && !interop && !outputScaled;
}
} // namespace DlssNr
