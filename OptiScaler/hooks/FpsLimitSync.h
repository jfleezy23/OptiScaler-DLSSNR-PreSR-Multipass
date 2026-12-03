#pragma once
#include <cstdint>

// Backported from ShyVortex f732bbe2: games that never sent async markers have none to stop.
namespace FpsLimitSync
{
constexpr bool AsyncMarkersStopped(bool isRtssMarker, uint64_t lastAsyncMarkerFrameId, uint64_t markerFrameId)
{
    if (isRtssMarker || lastAsyncMarkerFrameId == 0)
        return false;
    return lastAsyncMarkerFrameId + 10 < markerFrameId;
}
} // namespace FpsLimitSync
