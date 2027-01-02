/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ====================
#include "common_reflections.hlsl"
#include "nrd/NRD.hlsli"
//===============================

// unpacks nrd reblur specular into reflections
// tex     = out_spec_radiance_hitdist, or the packed input when nrd could not run
// tex2    = the packed input
// tex_uav = reflections, with mix_rays it holds the traced rays when this starts, hit distance in alpha

float3 unpack_radiance(float4 packed)
{
    return max(REBLUR_BackEnd_UnpackRadianceAndNormHitDist(packed).xyz, 0.0f);
}

float get_reflection_alpha(uint2 pixel, uint2 resolution)
{
    float coat, alpha;
    get_rt_reflection_roughness((pixel + 0.5f) / float2(resolution), coat, alpha);
    return alpha;
}

bool is_perfect_mirror(uint2 pixel, uint2 resolution)
{
    return get_reflection_alpha(pixel, resolution) <= 0.0f;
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

// pixels the surface moved on screen since the last frame, and the pixels it would have moved if it stood still in the world
void get_motion(uint2 pixel, uint2 resolution, uint2 active_resolution, float depth, out float2 moved, out float2 moved_static)
{
    float2 uv          = (pixel + 0.5f) / float2(resolution);
    float2 screen_uv   = render_uv_to_screen_uv(uv);
    float4 velocity    = tex_velocity.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0);
    moved              = velocity.xy * float2(-0.5f, 0.5f) * float2(active_resolution);
    moved_static       = moved;
    float4 prev_clip   = mul(float4(get_position(depth, screen_uv), 1.0f), get_view_projection_previous_unjittered());
    if (prev_clip.w <= 1e-4f)
        return;

    float2 prev_uv_static = prev_clip.xy / prev_clip.w * float2(0.5f, -0.5f) + 0.5f;
    moved_static          = (prev_uv_static - (screen_uv - buffer_frame.taa_jitter_current * float2(0.5f, -0.5f))) * float2(active_resolution);
}

// A driven car or a cabin sits still on screen while the light around it changes, so the denoiser keeps averaging
// light that is long gone. nrd_pack_reflections.hlsl marks the same pixels as camera attached.
bool rides_with_camera(uint2 pixel, uint2 resolution, uint2 active_resolution, float depth)
{
    float2 moved, moved_static;
    get_motion(pixel, resolution, active_resolution, depth, moved, moved_static);
    return length(moved - moved_static) > 0.6f && length(moved) < 2.0f;
}

// limits the denoised radiance to the range of the rays traced around the pixel this frame, steady light stays
// inside that range and keeps its history, light that went away does not
float3 limit_to_current_rays(uint2 pixel, uint2 resolution, uint2 active_resolution, bool checkerboard, float3 radiance)
{
    float2 uv    = (pixel + 0.5f) / float2(resolution);
    float  depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
    if (depth <= 0.0f || !rides_with_camera(pixel, resolution, active_resolution, depth))
        return radiance;

    float  view_z  = linearize_depth(depth);
    float3 normal  = get_normal(uv);
    int2   source  = checkerboard ? int2(pixel.x / 2u, pixel.y) : int2(pixel);
    int2   spacing = checkerboard ? int2(1, 2) : int2(2, 2);
    int2   limit   = int2(checkerboard ? (active_resolution.x + 1u) / 2u : active_resolution.x, active_resolution.y) - 1;
    float3 sum     = 0.0f;
    float3 squares = 0.0f;
    float  count   = 0.0f;
    [loop]
    for (int y = -2; y <= 2; y++)
    {
        [loop]
        for (int x = -2; x <= 2; x++)
        {
            int2  tap    = clamp(source + int2(x, y) * spacing, int2(0, 0), limit);
            uint2 tap_px = checkerboard ? reflections_checkerboard_pixel(uint2(tap)) : uint2(tap);
            if (any(tap_px >= active_resolution))
                continue;

            float2 tap_uv    = (tap_px + 0.5f) / float2(resolution);
            float  tap_depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), tap_uv, 0).r;
            if (tap_depth <= 0.0f || abs(linearize_depth(tap_depth) - view_z) > view_z * 0.05f || dot(get_normal(tap_uv), normal) < 0.9f)
                continue;

            float3 ray = unpack_radiance(tex2[uint2(tap)]);
            sum       += ray;
            squares   += ray * ray;
            count     += 1.0f;
        }
    }
    if (count < 6.0f)
        return radiance;

    float3 mean  = sum / count;
    float3 range = sqrt(max(squares / count - mean * mean, 0.0f)) * 2.0f + mean * 0.25f;
    return clamp(radiance, max(mean - range, 0.0f), mean + range);
}

// Ray Reconstruction averages the traced rays into more detail than nrd keeps, but only where the image holds still.
// In motion it has no time to average and draws the noise as detail, so there it gets the denoised light instead.
// Both have the same average, the mix never changes how bright a reflection is.
float4 mix_traced_rays(uint2 pixel, uint2 resolution, uint2 active_resolution, float3 denoised, float normalized_distance)
{
    float4 traced = tex_uav[pixel];
    float3 rays   = max(traced.rgb, 0.0f);
    float  depth  = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), (pixel + 0.5f) / float2(resolution), 0).r;
    float  alpha  = get_reflection_alpha(pixel, resolution);
    if (depth <= 0.0f || alpha <= 0.0f)
        return validate_output(float4(rays, abs(traced.a)));

    // a cabin holds still on screen while the world it reflects streams past, so either motion counts
    float2 moved, moved_static;
    get_motion(pixel, resolution, active_resolution, depth, moved, moved_static);
    float motion = smoothstep(0.05f, 0.5f, max(length(moved), length(moved_static)));
    // the rays of water, glazed tiles and polished stone barely scatter, they have little noise and nrd would smear their glints
    float noise  = smoothstep(0.005f, 0.0095f, alpha);

    // a ray that met a lamp the rays around it missed stays a white dot for many frames
    float limit = luminance(denoised) * 8.0f;
    rays        = lerp(rays, reflections_compress_luminance(rays, limit, limit), noise);

    // the distance of a single ray is as noisy as its light and would scatter the motion of the reflection
    float hit_distance = REBLUR_GetHitDist(normalized_distance, linearize_depth(depth), k_reblur_hit_dist_params, sqrt(alpha));
    hit_distance       = lerp(abs(traced.a), hit_distance, noise);
    return validate_output(float4(lerp(rays, denoised, motion * noise), hit_distance));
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
    else if (!pass_bool(pass_nrd_reflections::checkerboard))
        radiance = limit_to_current_rays(thread_id.xy, resolution, active_resolution, pass_bool(pass_nrd_reflections::packed_input), radiance);

    if (pass_bool(pass_nrd_reflections::mix_rays))
        tex_uav[thread_id.xy] = mix_traced_rays(thread_id.xy, resolution, active_resolution, radiance, tex[source].a);
    else
        tex_uav[thread_id.xy] = float4(radiance, 1.0f);
}
