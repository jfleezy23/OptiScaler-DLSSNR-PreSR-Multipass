#pragma once

#include <OptiTypes.h>
#include <cstdint>

template <typename FeatureType> struct ContextData
{
    std::unique_ptr<FeatureType> feature;
    NVSDK_NGX_Parameter* createParams = nullptr;
    int changeBackendCounter = 0;
    // A recreation spans several evaluations; another handle may change the UI request meanwhile.
    Upscaler pendingBackend = Upscaler::Reset;
    uint64_t backendRequestGeneration = 0;
    bool keepNvidiaBackend = false;
    bool ownsCreateParams = false;
};
