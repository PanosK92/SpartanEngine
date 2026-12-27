/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ====================
#include "common.hlsl"
#include "nrd/NRD.hlsli"
//===============================

// unpacks nrd reblur specular into reflections
// tex     = out_spec_radiance_hitdist, or the packed input when nrd could not run
// tex2    = the packed input
// tex_uav = reflections

float3 unpack_radiance(float4 packed)
{
    return max(REBLUR_BackEnd_UnpackRadianceAndNormHitDist(packed).xyz, 0.0f);
}

bool is_perfect_mirror(uint2 pixel, uint2 resolution)
{
    float coat, alpha;
    get_rt_reflection_roughness((pixel + 0.5f) / float2(resolution), coat, alpha);
    return alpha <= 0.0f;
}

// the traced radiance of a perfect mirror, it has no noise and the denoiser would only smear it, a pixel
// the checkerboard skipped takes its four neighbours, all of them traced
float3 mirror_radiance(uint2 pixel, uint2 resolution, uint2 active_resolution, bool checkerboard, float3 fallback)
{
    if (!checkerboard)
        return unpack_radiance(tex2[pixel]);

    uint2 packed = uint2(pixel.x / 2u, pixel.y);
    if (reflections_checkerboard_pixel(packed).x == pixel.x)
        return unpack_radiance(tex2[packed]);

    const int2 offsets[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    float3 sum      = 0.0f;
    float3 darkest  = 0.0f;
    float3 lightest = 0.0f;
    float  luma_min = FLT_MAX_16U;
    float  luma_max = -1.0f;
    float  count    = 0.0f;
    [unroll]
    for (uint i = 0u; i < 4u; i++)
    {
        int2 neighbour = int2(pixel) + offsets[i];
        if (any(neighbour < 0) || any(neighbour >= int2(active_resolution)) || !is_perfect_mirror(uint2(neighbour), resolution))
            continue;

        float3 radiance = unpack_radiance(tex2[uint2(neighbour.x / 2, neighbour.y)]);
        float  luma     = luminance(radiance);
        if (luma < luma_min)
        {
            luma_min = luma;
            darkest  = radiance;
        }
        if (luma > luma_max)
        {
            luma_max = luma;
            lightest = radiance;
        }
        sum   += radiance;
        count += 1.0f;
    }

    // the middle two, or one glint fills all four gaps around it
    if (count > 2.0f)
    {
        sum   -= darkest + lightest;
        count -= 2.0f;
    }
    return count > 0.0f ? max(sum, 0.0f) / count : fallback;
}

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    uint2 active_resolution = max(uint2(floor(float2(resolution) * buffer_frame.resolution_scale)), uint2(1u, 1u));
    if (any(thread_id.xy >= active_resolution))
    {
        return;
    }

    // an undenoised checkerboard signal, each pixel takes the traced pixel of its horizontal pair
    uint2 source    = pass_bool(pass_nrd_reflections::checkerboard) ? uint2(thread_id.x / 2u, thread_id.y) : thread_id.xy;
    float3 radiance = unpack_radiance(tex[source]);
    if (is_perfect_mirror(thread_id.xy, resolution))
        radiance = mirror_radiance(thread_id.xy, resolution, active_resolution, pass_bool(pass_nrd_reflections::packed_input), radiance);
    tex_uav[thread_id.xy] = float4(radiance, 1.0f);
}
