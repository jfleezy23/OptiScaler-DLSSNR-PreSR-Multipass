// The v59 Low64 kernel, using an 8x8 cooperative tile instead of 8x16.
// Per-output footprint, tap ordering and weights are unchanged. A separate entry
// point keeps this shared-memory allocation out of all ordinary NR dispatches.
#include "dlssnr.hlsl"
groupshared float3 gSuperiorLowTile[36 * 36];
[numthreads(8, 8, 1)]
void SuperiorLowMain(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID)
{
    uint w, h;
    gSource.GetDimensions(w, h);
    const float2 size = float2(w, h);
    const float2 footprint = size / float2(gWidth, gHeight);
    const float2 center = (float2(group.xy * 8u) + .5) * footprint;
    const float2 step = .25 * footprint;
    const uint lane = local.y * 8u + local.x;
    [loop] for (uint i = lane; i < 36u * 36u; i += 64u)
    {
        const float2 uv = clamp(center + (float2(i % 36u, i / 36u) - 3.5) * step, .5, size - .5) / size;
        gSuperiorLowTile[i] = SanitizeFinite3(gSource.SampleLevel(gLinear, uv, 0).rgb, 0.0);
    }
    GroupMemoryBarrierWithGroupSync();
    if (id.x >= gWidth || id.y >= gHeight)
        return;
    static const float weights[8] = { 7, 11, 15, 17, 17, 15, 11, 7 };
    float3 sum = 0;
    [unroll] for (uint y = 0; y < 8; ++y)
    [unroll] for (uint x = 0; x < 8; ++x)
    {
        const uint2 p = local.xy * 4u + uint2(x, y);
        sum += SanitizeFinite3(gSuperiorLowTile[p.y * 36u + p.x], 0.0) * (weights[x] * weights[y]);
    }
    gTarget[id.xy] = float4(sum * (1.0 / 10000.0), 1.0);
}
