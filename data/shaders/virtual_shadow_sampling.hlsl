/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "virtual_shadow.hlsl"

Texture2D<float>        tex_vsm_depth : register(t97);
StructuredBuffer<uint4> vsm_table     : register(t98);

// A separable 1:2:1 tent. Pair adjacent texels along each axis so four bilinear
// comparisons reproduce all nine filtered taps, including at subtexel positions.
float vsm_filter(float2 pixel, float depth)
{
    float2 f    = frac(pixel - 0.5f);
    float2 base = pixel - f;
    float2 w0   = 3.0f - 2.0f * f;
    float2 w1   = 1.0f + 2.0f * f;
    float2 uv0  = (base - (1.0f - f) / w0) / float(vsm_atlas_size);
    float2 uv1  = (base + 1.0f + f / w1) / float(vsm_atlas_size);
    float a = tex_vsm_depth.SampleCmpLevelZero(samplers_comparison[sampler_compare_depth], uv0, depth);
    float b = tex_vsm_depth.SampleCmpLevelZero(samplers_comparison[sampler_compare_depth], float2(uv1.x, uv0.y), depth);
    float c = tex_vsm_depth.SampleCmpLevelZero(samplers_comparison[sampler_compare_depth], float2(uv0.x, uv1.y), depth);
    float d = tex_vsm_depth.SampleCmpLevelZero(samplers_comparison[sampler_compare_depth], uv1, depth);
    return ((a * w0.x + b * w1.x) * w0.y + (c * w0.x + d * w1.x) * w1.y) * (1.0f / 16.0f);
}

float3 sample_virtual_shadow(Surface surface, Light light, out float fallback)
{
    fallback = 1.0f;
    uint level = vsm_level(surface.position);
    if (level >= vsm_levels)
        return 1.0f;

    // Resolve the same unmodified receiver position used to request the page.
    float3 projected = vsm_project(surface.position, light.index);
    float page_size  = vsm_page_size(level);
    float2 grid      = projected.xy / page_size;
    int2 page        = int2(floor(grid));
    uint4 entry      = vsm_table[vsm_address(page, level)];
    if (entry.x == 0u || projected.z <= 0.0f || projected.z > 1.0f)
        return 1.0f;

    fallback = 0.0f;
    uint debug = pass_uint(pass_light::virtual_debug);
    if (debug == 1u)
    {
        float t = float(level) / float(vsm_levels - 1u);
        float3 tint = saturate(float3(2.0f * t, 2.0f - abs(4.0f * t - 2.0f), 2.0f - 2.0f * t));
        return tint * (((page.x ^ page.y) & 1) != 0 ? 0.65f : 1.0f);
    }
    if (debug == 2u)
        return entry.w != 0u ? float3(1.0f, 0.08f, 0.03f) : float3(0.04f, 1.0f, 0.1f);

    // Bias toward the light-facing side of the receiver. The four-texel border
    // covers two texels of normal offset plus the filter, even at a page corner.
    float cosine  = dot(surface.normal, -light.forward);
    float3 normal = cosine < 0.0f ? -surface.normal : surface.normal;
    float offset  = 2.0f * sqrt(saturate(1.0f - cosine * cosine));
    float2 pixel  = vsm_pool_origin(entry.x - 1u) + vsm_border + frac(grid) * vsm_page_texels;
    pixel        += vsm_project(normal, light.index).xy * offset;
    float texel   = page_size / float(vsm_page_texels);
    float bias    = (0.5f + abs(cosine) * offset) * texel * vsm_depth_scale;

    if (level == vsm_levels - 1u)
    {
        float end = vsm_level_end(level);
        fallback = smoothstep(0.9f * end, end, surface.camera_to_pixel_length);
    }
    return vsm_filter(pixel, projected.z + max(bias, 1.2e-7f));
}
