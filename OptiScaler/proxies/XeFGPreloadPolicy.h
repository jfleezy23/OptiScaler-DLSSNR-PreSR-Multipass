#pragma once

// Backported from ShyVortex 44fb95cb. Preloading OptiScaler's cross-vendor XeFG can replace a game's
// own Intel-only module and insert another swapchain wrapper ahead of external NVIDIA FG.
// On-demand/menu initialization and non-external XeMFG sessions retain their existing behavior.
namespace XeFGPreloadPolicy
{
constexpr bool ShouldPreloadAtStartup(bool externalFrameGeneration) { return !externalFrameGeneration; }
} // namespace XeFGPreloadPolicy
