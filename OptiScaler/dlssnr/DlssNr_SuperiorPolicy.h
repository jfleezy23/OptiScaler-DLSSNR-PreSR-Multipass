#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

// Selective private port of mattjaas v59 / janblade F5 v0.1.34 Superior reconstruction.
// Only the ordinary reduced, single-pass post-SR route is qualified here. Packed and
// multipass reconstruction retain Matched fallback until their separate contracts are ported.
namespace DlssNr::Superior
{
constexpr uint32_t Transfer = 11;
inline bool Enabled(uint32_t transfer) { return transfer == Transfer; }
inline unsigned Preset(unsigned preset) { return preset == 11 ? 11u : 1u; }
inline unsigned LowExtent(unsigned extent) { return std::max(1u, extent / 8u + (extent % 8u != 0)); }
inline bool Eligible(unsigned nativeW, unsigned nativeH, unsigned workW, unsigned workH, bool before, bool compressed,
                     unsigned passes)
{
    return nativeW && nativeH && workW && workH && workW <= nativeW && workH <= nativeH &&
           (workW < nativeW || workH < nativeH) && !before && !compressed && passes == 1;
}
struct BandGains
{
    float high = 1, low = 1;
};
inline BandGains Gains(unsigned style, unsigned preset, bool mainOnly, float scale, float structure, float intensity)
{
    const float highMain[] = { .800f, .750f, .950f }, lowMain[] = { .661f, .787f, .784f };
    const float highSmall[] = { .950f, .925f, .955f }, lowSmall[] = { .861f, .838f, .861f };
    style = std::min(style, 2u);
    preset = std::min(preset, 3u);
    const bool smallModel = !mainOnly && preset != 1;
    scale = std::isfinite(scale) ? std::clamp(scale, .25f, 1.f) : 1.f;
    const float exponent = std::log2(1.f / scale);
    const auto strength = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.f, 1.f) : 1.f; };
    const float factor = strength(structure) * strength(intensity);
    const auto gain = [=](float base) { return 1.f + factor * (std::pow(base, exponent) - 1.f); };
    return { gain((smallModel ? highSmall : highMain)[style]), gain((smallModel ? lowSmall : lowMain)[style]) };
}
} // namespace DlssNr::Superior
