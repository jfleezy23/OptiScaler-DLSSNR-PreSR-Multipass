// Radius-one guided reconstruction from mattjaas v59 / janblade F5 v0.1.34.
// The proxy and signed edit are in the model's ENCODED domain. The result enters
// the live composition through an encoded proxy/answer pair, never as linear HDR.
float3 NrSuperiorGuidedEdit(float2 uv, float3 nativeGuide)
{
    uint w, h;
    gSource.GetDimensions(w, h);
    const float2 position = uv * float2(w, h) - 0.5;
    const int2 center = int2(floor(position + 0.5));
    const float3 fallback = SanitizeFinite3(gModel.SampleLevel(gLinear, saturate(uv), 0).rgb, 0.0);
    float3 weighted = 0.0;
    float total = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
    {
        const int2 p = clamp(center + int2(x, y), int2(0, 0), int2(w, h) - 1);
        const float3 proxy = SanitizeFinite3(gSource.Load(int3(p, 0)).rgb, 1e4);
        const float3 edit = SanitizeFinite3(gModel.Load(int3(p, 0)).rgb, 0.0);
        const float3 colour = proxy - nativeGuide;
        const float2 distance = float2(p) - position;
        const float rangeWeight = exp2(-0.7213475204444817 * dot(colour, colour) / (3.0 * 0.015 * 0.015));
        const float spatialWeight = exp2(-0.7213475204444817 * dot(distance, distance) / 9.0);
        const float weight = rangeWeight * spatialWeight;
        weighted += edit * weight;
        total += weight;
    }
    const float3 reconstructed = total > 1e-8 ? weighted / total : fallback;
    return gMvScaleX * reconstructed + (gMvScaleY - gMvScaleX) * gSuperiorLow.SampleLevel(gLinear, uv, 0).rgb;
}
