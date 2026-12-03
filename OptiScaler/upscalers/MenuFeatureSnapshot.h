#pragma once
#include "IFeature.h"

// Value-only view published after initialization and evaluation, while the producer owns the feature.
struct MenuFeatureSnapshot
{
    API api {};
    Upscaler backend {};
    feature_version version {};
    bool frozen {};
    bool withDx12 {};
    bool inited {};
    unsigned renderWidth {};
    unsigned renderHeight {};
    unsigned targetWidth {};
    unsigned targetHeight {};
    unsigned displayWidth {};
    unsigned displayHeight {};
    long frameCount {};
    size_t jitterCount {};
    float sharpness {};
    bool reactiveMask {};
    bool depthLinear {};
    bool depthInverted {};
    bool autoExposure {};
    bool hdr {};
    bool lowResMV {};
    bool jitteredMV {};

    std::string Name() const { return UpscalerDisplayName(backend); }
    std::string ShortName() const { return UpscalerShortName(backend); }

    static MenuFeatureSnapshot Capture(IFeature& feature)
    {
        MenuFeatureSnapshot snapshot;
        snapshot.api = feature.Api();
        snapshot.backend = feature.GetUpscalerType();
        snapshot.version = feature.Version();
        snapshot.withDx12 = feature.IsWithDx12();
        snapshot.inited = feature.IsInited();
        snapshot.hdr = feature.IsHdr();

        if (snapshot.inited)
        {
            snapshot.renderWidth = feature.RenderWidth();
            snapshot.renderHeight = feature.RenderHeight();
            snapshot.targetWidth = feature.TargetWidth();
            snapshot.targetHeight = feature.TargetHeight();
            snapshot.displayWidth = feature.DisplayWidth();
            snapshot.displayHeight = feature.DisplayHeight();
            snapshot.frameCount = feature.FrameCount();
            snapshot.jitterCount = feature.JitterCount();
            snapshot.sharpness = feature.Sharpness();
            snapshot.reactiveMask = feature.AccessToReactiveMask();
            snapshot.depthLinear = feature.DepthLinear();
            snapshot.depthInverted = feature.DepthInverted();
            snapshot.autoExposure = feature.AutoExposure();
            snapshot.lowResMV = feature.LowResMV();
            snapshot.jitteredMV = feature.JitteredMV();
        }

        return snapshot;
    }
};
