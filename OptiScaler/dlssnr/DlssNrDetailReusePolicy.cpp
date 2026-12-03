#include "pch.h"
#include "DlssNrDetailReusePolicy.h"
#include <State.h>
#include <Config.h>
#include <framegen/smoothmotion/NVSmooth30Loader.h>

bool DlssNrDetailReuse::FrameGenerationInUse()
{
    const auto& state = State::Instance();
    const auto smooth = NVSmooth30Loader::GetStatus();
    return Config::Instance()->FGDLSSGSmoothMotion.value_or_default() || smooth.SmoothMotionActive ||
           smooth.SwapchainAttached || state.externalFrameGeneration || state.dlssgLastSetMode != sl::DLSSGMode::eOff ||
           state.dlssgDetectedInterpolationCount > 0 ||
           (state.currentFG && state.currentFG->IsActive() && !state.currentFG->IsPaused());
}
