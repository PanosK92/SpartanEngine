/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common_resources.hlsl"

// Normalized scene-linear lens scattering. No threshold or luminance-dependent
// weights: a subpixel emitter must not change bloom energy as its coverage moves
// between pixels. Input has already passed through temporal reconstruction.
// Pyramid filtering: Jimenez, "Next Generation Post Processing", SIGGRAPH 2014.
// Reconstruction: positive cubic B-spline, evaluated with four bilinear taps.

float3 bloom_sample(float2 uv, bool prefilter)
{
    float3 color = tex.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0).rgb;
    if (prefilter)
    {
        // Both frame buffers are RGBA16F, so finite samples already fit the
        // pyramid. Reject invalid channels before they spread to other texels.
        color = max(select(isfinite(color), color, 0.0f), 0.0f);
    }
    return color;
}

float3 bloom_downsample(float2 uv, float2 texel, bool prefilter)
{
    // Five overlapping boxes, 13 bilinear taps, sum of weights = 1.
    // Axial taps fill the sparse diagonal footprint of the old nine-tap kernel.
    float3 center = bloom_sample(uv, prefilter);
    float3 axial = bloom_sample(uv + texel * float2(-2, 0), prefilter)
                 + bloom_sample(uv + texel * float2( 2, 0), prefilter)
                 + bloom_sample(uv + texel * float2( 0,-2), prefilter)
                 + bloom_sample(uv + texel * float2( 0, 2), prefilter);
    float3 outer = bloom_sample(uv + texel * float2(-2,-2), prefilter)
                 + bloom_sample(uv + texel * float2( 2,-2), prefilter)
                 + bloom_sample(uv + texel * float2(-2, 2), prefilter)
                 + bloom_sample(uv + texel * float2( 2, 2), prefilter);
    float3 inner = bloom_sample(uv + texel * float2(-1,-1), prefilter)
                 + bloom_sample(uv + texel * float2( 1,-1), prefilter)
                 + bloom_sample(uv + texel * float2(-1, 1), prefilter)
                 + bloom_sample(uv + texel * float2( 1, 1), prefilter);
    return center * 0.125f + axial * 0.0625f + outer * 0.03125f + inner * 0.125f;
}

float3 bloom_upsample(float2 uv)
{
    uint width, height;
    tex.GetDimensions(width, height);
    float2 size = float2(width, height);
    float2 position = uv * size - 0.5f;
    float2 base = floor(position);
    float2 f = position - base;

    float2 f2 = f * f;
    float2 f3 = f2 * f;
    float2 w0 = (1.0f - 3.0f * f + 3.0f * f2 - f3) / 6.0f;
    float2 w1 = (4.0f - 6.0f * f2 + 3.0f * f3) / 6.0f;
    float2 w2 = (1.0f + 3.0f * f + 3.0f * f2 - 3.0f * f3) / 6.0f;
    float2 w3 = f3 / 6.0f;
    float2 g0 = w0 + w1;
    float2 g1 = w2 + w3;
    float2 p0 = (base - 0.5f + w1 / g0) / size;
    float2 p1 = (base + 1.5f + w3 / g1) / size;
    float3 a = bloom_sample(p0, false);
    float3 b = bloom_sample(float2(p1.x, p0.y), false);
    float3 c = bloom_sample(float2(p0.x, p1.y), false);
    float3 d = bloom_sample(p1, false);
    // Positive weights: no ringing, negative colors or bilinear cell boundaries.
    return lerp(lerp(a, b, g1.x), lerp(c, d, g1.x), g1.y);
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 pixel = thread_id.xy;
    uint2 size;
    tex_uav.GetDimensions(size.x, size.y);
    if (any(pixel >= size))
        return;

    float2 uv = (float2(pixel) + 0.5f) / float2(size);
#ifdef UPSAMPLE
    // Reconstruct each pyramid level in place, then blend into a separate
    // frame target. Only the final composite takes its alpha from the scene.
    float3 low = bloom_upsample(uv);
    float4 high;
    [branch]
    if (pass_bool(pass_bloom::composite))
        high = tex2[pixel];
    else
        high = float4(tex_uav[pixel].rgb, 1.0f);

    float3 color = lerp(high.rgb, low, pass_float(pass_bloom::weight));
    tex_uav[pixel] = float4(color, high.a);
#else
    uint2 source_size;
    tex.GetDimensions(source_size.x, source_size.y);
    float2 texel = 1.0f / float2(source_size);

    // Choose once per dispatch. Subsequent mips need no per-tap validation.
    float3 color;
    [branch]
    if (pass_bool(pass_bloom::prefilter))
        color = bloom_downsample(uv, texel, true);
    else
        color = bloom_downsample(uv, texel, false);

    tex_uav[pixel] = float4(min(color, 65504.0f), 1.0f);
#endif
}
