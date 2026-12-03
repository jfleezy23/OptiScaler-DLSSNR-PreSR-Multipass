// Match the existing private clean-guide raster exactly, but preserve invalidity for ghost evidence.
#include "../precompile/dlssnr.hlsl"
[numthreads(8, 8, 1)] void GhostGuides(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gWidth || id.y >= gHeight)
        return;
    float2 uv = (float2(id.xy) + .5) / float2(gWidth, gHeight) + float2(gCompareSplit, gCompareZoom);
    int2 dp = int2(clamp(floor(uv * uint2(gGuideWidth, gGuideHeight)), 0,
                        float2(gGuideWidth, gGuideHeight) - 1)) + int2(gDebugView, gCompareMode);
    uint2 size = uint2(gTransferStrength, gColourStrength);
    int2 mp = int2(clamp(floor(uv * size), 0, float2(size) - 1)) + int2(gCompareSwap, gTransfer);
    float z = gSource.Load(int3(dp, 0)).r;
    float2 raw = gModel.Load(int3(mp, 0)).xy;
    float2 motion = raw * float2(gMvScaleX, gMvScaleY) - float2(gWhitePoint, gMaxRatio);
    bool valid = isfinite(z) && z >= 0 && z <= 1 && all(isfinite(raw)) && all(isfinite(motion)) &&
                 all(abs(motion) < 65504);
    gTarget[id.xy] = float4(valid ? z : -1, 0, 0, 1);
    gKeep[id.xy] = float4(valid ? motion : float2(0, 0), 0, 1);
}
