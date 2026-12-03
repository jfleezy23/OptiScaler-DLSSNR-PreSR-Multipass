#pragma once
#include <cstdint>

// Separate shader/CB layout. Never reinterpret the shared NR composition constants.
struct alignas(256) DlssNrLightingConstants
{
    uint32_t Mode, Width, Height, GridWidth;
    uint32_t GridHeight, DepthWidth, DepthHeight, DepthBaseX;
    uint32_t DepthBaseY, MotionWidth, MotionHeight, MotionBaseX;
    uint32_t MotionBaseY, RenderWidth, RenderHeight, OutputHalf;
    float MvScaleX, MvScaleY, GuideOffsetX, GuideOffsetY;
    float CancelJitterX, CancelJitterY, PreExposure, HistoryWeight;
    float MaxStops, SourceFull, SourceZero, LowSignal;
    float DepthTolerance, Epsilon;
    uint32_t ResolvedSource;
    uint32_t SourceDistribution;
};
static_assert(sizeof(DlssNrLightingConstants) == 256);
