/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common.hlsl"

// Normalized scene-linear lens scattering, without a threshold. The halo is a sum
// of octaves that falls off like the glare of a real eye or lens, a power of the
// distance: Spencer et al., "Physically-Based Glare Effects", SIGGRAPH 1995.
// Pyramid filtering: Jimenez, "Next Generation Post Processing", SIGGRAPH 2014.
// Reconstruction: positive cubic B-spline, evaluated with four bilinear taps.

// Multiples of paper white that scatter in full. A lamp at night is 100,000 times
// over white, its halo would clip as well and read as a solid disc. Above the knee
// the scattered light follows a power curve, so the halo keeps its gradient and a
// stop lamp still glows more than a tail lamp.
static const float bloom_knee       = 4.0f;
static const float bloom_highlights = 0.5f;

float3 bloom_compress(float3 color, float exposure)
{
    // One scale for all channels, the halo keeps the hue of the lamp.
    float peak = max(color.r, max(color.g, color.b)) * exposure;
    return peak > bloom_knee ? color * pow(peak / bloom_knee, bloom_highlights - 1.0f) : color;
}

float3 bloom_validate(float3 color, float exposure)
{
    if (exposure > 0.0f)
    {
        // Both frame buffers are RGBA16F, so finite samples already fit the
        // pyramid. Reject invalid channels before they spread to other texels.
        // Compress every tap before the average, or one hot texel fills its block.
        color = bloom_compress(max(select(isfinite(color), color, 0.0f), 0.0f), exposure);
    }
    return color;
}

// a macro since wgsl only takes a literal offset, not one that went through a parameter
#define bloom_sample(uv, exposure, x, y) bloom_validate(tex.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0, int2(x, y)).rgb, exposure)

// exposure is zero past the first level, the pyramid is already clean and compressed
float3 bloom_downsample(float2 uv, float exposure)
{
    // Five overlapping boxes, 13 bilinear taps, sum of weights = 1.
    // Axial taps fill the sparse diagonal footprint of the old nine-tap kernel.
    float3 center = bloom_sample(uv, exposure, 0, 0);
    float3 axial = bloom_sample(uv, exposure, -2, 0)
                 + bloom_sample(uv, exposure, 2, 0)
                 + bloom_sample(uv, exposure, 0, -2)
                 + bloom_sample(uv, exposure, 0, 2);
    float3 outer = bloom_sample(uv, exposure, -2, -2)
                 + bloom_sample(uv, exposure, 2, -2)
                 + bloom_sample(uv, exposure, -2, 2)
                 + bloom_sample(uv, exposure, 2, 2);
    float3 inner = bloom_sample(uv, exposure, -1, -1)
                 + bloom_sample(uv, exposure, 1, -1)
                 + bloom_sample(uv, exposure, -1, 1)
                 + bloom_sample(uv, exposure, 1, 1);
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
    // Combine adjacent cubic weights before normalizing. The common 1/6
    // cancels in each bilinear coordinate and the pair sums add up to six.
    float2 w1 = 4.0f - 6.0f * f2 + 3.0f * f3;
    float2 right = 1.0f + 3.0f * f + 3.0f * f2 - 2.0f * f3;
    float2 p0 = (base - 0.5f + w1 / (6.0f - right)) / size;
    float2 p1 = (base + 1.5f + f3 / right) / size;
    float2 g1 = right / 6.0f;
    float3 a = bloom_sample(p0, 0.0f, 0, 0);
    float3 b = bloom_sample(float2(p1.x, p0.y), 0.0f, 0, 0);
    float3 c = bloom_sample(float2(p0.x, p1.y), 0.0f, 0, 0);
    float3 d = bloom_sample(p1, 0.0f, 0, 0);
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
    uint phase = pass_uint(pass_bloom::phase);
#ifndef BLOOM_UPSAMPLE
    // Only validate the scene once, before invalid channels reach other mips.
    float3 filtered;
    [branch]
    if (phase == pass_bloom::prefilter)
        filtered = bloom_downsample(uv, LUMINOUS_EFFICACY_MAX * get_effective_exposure());
    else
        filtered = bloom_downsample(uv, 0.0f);
    tex_uav[pixel] = float4(min(filtered, 65504.0f), 1.0f);
#else
    // Reconstruct each pyramid level in place, then blend into a separate
    // frame target. Only the final composite takes its alpha from the scene.
    float3 low = bloom_upsample(uv);
    float4 high;
    [branch]
    if (phase == pass_bloom::composite)
        high = tex2[pixel];
    else
        high = float4(tex_uav[pixel].rgb, 1.0f);

    float3 color = lerp(high.rgb, low, pass_float(pass_bloom::weight));
    tex_uav[pixel] = float4(color, high.a);
#endif
}
