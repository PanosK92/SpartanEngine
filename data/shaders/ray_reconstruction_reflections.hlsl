/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================
#include "common_reflections.hlsl"
//=============================

// limits lone bright rays before dlss ray reconstruction, it keeps a sample thousands of times brighter than its
// neighbours as a white dot, only lamp hits on rough surfaces are shared, other noise spread over neighbours reads as detail
// tex     = shaded reflections, hit distance in alpha, negative for a mesh emitter
// tex_uav = the same with outliers limited and a positive hit distance

// the normal under the bumps, grain in leather must not make every pixel its own surface
float3 get_surface_normal(float2 uv)
{
    float3 normal    = get_normal(uv);
    float3 geometric = get_geometric_normal(uv);
    if (dot(geometric, geometric) < 0.25f)
        return normal;

    return normalize(dot(geometric, normal) < 0.0f ? -geometric : geometric);
}

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    int2 active_resolution = max(int2(floor(float2(resolution) * buffer_frame.resolution_scale)), 1);
    int2 pixel             = int2(thread_id.xy);
    if (any(pixel >= active_resolution))
        return;

    float4 reflection = tex[pixel];
    float3 radiance   = max(reflection.rgb, 0.0f);
    float2 uv         = (float2(pixel) + 0.5f) / float2(resolution);
    float  depth      = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
    float  coat, alpha;
    float  roughness  = get_rt_reflection_roughness(uv, coat, alpha);

    // a perfect mirror has no noise, a lone bright pixel in it is a distant lamp
    if (depth <= 0.0f || alpha <= 0.0f)
    {
        tex_uav[thread_id.xy] = float4(radiance, abs(reflection.a));
        return;
    }

    float  view_z       = linearize_depth(depth);
    float3 normal       = get_surface_normal(uv);
    bool   emitter      = reflection.a < 0.0f;
    float3 emitter_sum  = emitter ? radiance : 0.0f;
    float  emitter_hits = emitter ? 1.0f : 0.0f;
    float  weight       = 1.0f;
    float  luma_sum     = 0.0f;
    float  luma_max     = 0.0f;
    float  luma_second  = 0.0f;
    float  luma_count   = 0.0f;
    float  wide_sum     = 0.0f; // the same with a second ring three pixels out
    float  wide_max     = 0.0f;
    float  wide_second  = 0.0f;
    float  near_sum     = 0.0f;
    float  near_max     = 0.0f;
    float  near_count   = 0.0f;
    float  wide_count   = 0.0f;
    [loop]
    for (int ring = 0; ring < 2; ring++)
    {
        [loop]
        for (int y = -1; y <= 1; y++)
        {
            [loop]
            for (int x = -1; x <= 1; x++)
            {
                int2 tap = pixel + int2(x, y) * (ring == 0 ? 1 : 3);
                if ((x == 0 && y == 0) || any(tap < 0) || any(tap >= active_resolution))
                    continue;

                float2 tap_uv    = (float2(tap) + 0.5f) / float2(resolution);
                float  tap_depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), tap_uv, 0).r;
                if (tap_depth <= 0.0f || abs(linearize_depth(tap_depth) - view_z) > view_z * 0.08f + 0.02f)
                    continue;

                // whatever faces another way still tells how bright it is around here
                float4 ray = tex[tap];
                if (ray.a >= 0.0f && ring == 0)
                {
                    float near_luma = luminance(max(ray.rgb, 0.0f));
                    near_sum       += near_luma;
                    near_max        = max(near_max, near_luma);
                    near_count     += 1.0f;
                }
                if (dot(get_surface_normal(tap_uv), normal) < 0.88f)
                    continue;

                float luma = luminance(max(ray.rgb, 0.0f));
                if (ray.a >= 0.0f)
                {
                    wide_second = luma >= wide_max ? wide_max : max(wide_second, luma);
                    wide_max    = max(wide_max, luma);
                    wide_sum   += luma;
                    wide_count += 1.0f;
                }
                if (ring > 0)
                    continue;

                weight    += 1.0f;
                if (ray.a < 0.0f)
                {
                    emitter_hits += 1.0f;
                    emitter_sum  += max(ray.rgb, 0.0f);
                    continue;
                }

                luma_second = luma >= luma_max ? luma_max : max(luma_second, luma);
                luma_max    = max(luma_max, luma);
                luma_sum   += luma;
                luma_count += 1.0f;
            }
        }
    }

    float limit = reflections_ray_limit(uv, get_position(depth, render_uv_to_screen_uv(uv)), roughness, coat, alpha) * 0.5f;
    float white = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
    // a hair or a grain of leather has no neighbour of its own kind, it is judged by everything next to it,
    // a limit that does not follow the light around the pixel leaves white dots all over a dark cabin
    if (luma_count < 2.0f && near_count >= 2.0f)
    {
        luma_sum    = near_sum;
        luma_max    = near_max;
        luma_second = 0.0f;
        luma_count  = near_count;
    }
    if (!emitter && luma_count >= 2.0f)
    {
        // a line one pixel wide has two bright neighbours, so the second brightest counts on glossy surfaces
        float rough     = smoothstep(0.03f, 0.2f, roughness);
        float mean      = (luma_sum - luma_max) / (luma_count - 1.0f);
        // two stray rays often land next to each other, without the brightest two of a wider area neither vouches for the other
        if (wide_count >= 6.0f)
            mean = lerp(mean, min(mean, (wide_sum - wide_max - wide_second) / (wide_count - 2.0f)), rough);
        float reference = lerp(max(mean, luma_second), mean, rough);
        float knee      = reference * lerp(3.5f, 1.5f, rough) + white * lerp(0.12f, 0.0005f, sqrt(rough));
        radiance        = reflections_compress_luminance(radiance, knee, knee * 0.5f);
    }
    else if (!emitter)
    {
        float knee = min(limit * 0.05f, white * 0.002f);
        radiance   = reflections_compress_luminance(radiance, knee, knee);
    }

    if (emitter_hits > 0.0f)
    {
        // a lamp most rays around here meet is resolved and keeps its brightness, one met by a stray ray does not,
        // out of all nine pixels, on a thin slat without neighbours one stray ray would otherwise count as every ray
        float  share    = emitter_hits / 9.0f;
        float  resolved = smoothstep(0.3f, 0.8f, share);
        float  stray    = limit * share * 0.15f;
        float  blur     = smoothstep(0.055f, 0.18f, roughness);

        // a dark cabin shows even a dim stray hit, so the limit follows the light around it, only near mirrors keep their glints
        float  around   = luma_sum / max(luma_count, 1.0f) * 2.0f + white * 0.002f;
        stray           = lerp(stray, min(stray, around), smoothstep(k_ray_limit_alpha_start, k_ray_limit_alpha_start * 4.0f, alpha));
        float3 own      = emitter ? lerp(reflections_compress_luminance(radiance, stray, stray), radiance, resolved) : radiance;

        // a rough surface shows no outline of the lamp, so the hits around a pixel share their light
        float3 spread   = emitter_sum / weight;
        spread          = lerp(reflections_compress_luminance(spread, stray, stray), spread, resolved) + (emitter ? 0.0f : radiance);
        radiance        = lerp(own, spread, blur);
    }

    tex_uav[thread_id.xy] = validate_output(float4(radiance, abs(reflection.a)));
}
