#pragma once
#include <cstdint>
#include <cstddef>
#include <shaders/dlssnr/DlssNr_Common.h>

namespace DlssNr::SuperiorGhost
{
enum Mode : uint32_t
{
    Guides = 17,
    Clear,
    Scatter,
    Age,
    Reference,
    Dilate,
    Bias,
    Decode,
    Rings,
    Feather
};
constexpr unsigned Count = Feather - Guides + 1;
inline bool IsMode(uint32_t mode) { return mode >= Guides && mode <= Feather; }
inline bool Enabled(bool requested, unsigned transfer, unsigned preset)
{
    return requested && transfer == 11 && preset == 11;
}
inline bool Consecutive(bool valid, uint64_t previous, uint64_t current, bool reset, bool held)
{
    return valid && previous && current > previous && current - previous == 1 && !reset && !held;
}
inline void FieldConstants(DlssNrConstants& c, unsigned w, unsigned h, bool inverted, bool previous, float precision)
{
    c.Width = (w + 3) / 4;
    c.Height = (h + 3) / 4;
    c.GuideWidth = w;
    c.GuideHeight = h;
    c.WhitePoint = 18;
    c.TransferStrength = 6;
    c.ColourStrength = .05f;
    c.DebugView = previous;
    c.MaxRatio = 2.5f;
    c.Passthrough = inverted;
    c.MvScaleX = precision;
}
static_assert(offsetof(DlssNrConstants, Width) == 8 && offsetof(DlssNrConstants, TransferStrength) == 16 &&
              offsetof(DlssNrConstants, DebugView) == 24 && offsetof(DlssNrConstants, Passthrough) == 32 &&
              offsetof(DlssNrConstants, MvScaleX) == 36 && offsetof(DlssNrConstants, GuideWidth) == 44);
} // namespace DlssNr::SuperiorGhost
