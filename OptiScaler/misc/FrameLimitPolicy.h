#pragma once

// Backported from ShyVortex e717c0d0: the game's external FG provider owns presentation pacing.
namespace FrameLimitPolicy
{
constexpr bool AppliesInMode(bool externalFrameGeneration) { return !externalFrameGeneration; }
inline constexpr const char* ExternalModeMethod = "None (External FG mode)";
inline constexpr const char* ExternalModeMessage =
    "OptiScaler's FPS limit is not available in External FG mode.\nUse RTSS or the game's own frame limit.";
} // namespace FrameLimitPolicy
