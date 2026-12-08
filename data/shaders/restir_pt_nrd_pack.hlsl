/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ====================
#include "common.hlsl"
#include "nrd/NRD.hlsli"
#include "restir_material_factors.hlsl"
[[vk::image_format("unknown")]] RWTexture2D<float4> restir_specular_input : register(u68);
//===============================

// packs unified restir radiance + gbuffer guides into nrd reblur diffuse/specular inputs
// tex_uav  = in_mv (prev_uv - curr_uv)
// tex_uav2 = in_normal_roughness
// tex_uav3 = in_viewz
// tex_uav4 = in_diff_radiance_hitdist
// tex       = restir_output (combined diffuse and specular radiance)

// Match nrd_common::get_gi_grid_axis, including uniform active rectangles
// within allocations whose full guide/sample ratio is noninteger.
float2 nrd_guide_grid_axis(uint size, uint guide_size, float scale)
{
    if (guide_size < size)
        return float2(1.0f, 0.0f);
    uint stride = guide_size / size;
    float active = max(floor(float(guide_size) * scale), 1.0f);
    uint rect = uint(float(size) * (active / float(guide_size)));
    if (rect == 0u)
        return float2(1.0f, 0.0f);
    uint first = guide_size / (2u * size);
    uint last = ((2u * rect - 1u) * guide_size) / (2u * size);
    if (last - first != (rect - 1u) * stride)
        return float2(1.0f, 0.0f);
    return float2(float(rect * stride) / active,
        (float(first) + 0.5f - 0.5f * float(stride)) / active);
}

float3 restir_compress_firefly(float3 c, float knee, float ceiling)
{
    if (!all(isfinite(c)))
    {
        return 0.0f;
    }
    c = max(c, 0.0f);
    float l = luminance(c);
    if (l <= knee)
    {
        return c;
    }
    float excess = l - knee;
    float span = max(ceiling - knee, 1e-3f);
    float compressed = knee + span * (excess / (excess + span));
    return c * (compressed / l);
}

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    if (any(thread_id.xy >= resolution))
    {
        return;
    }

    // Use the same full-resolution surface texel as all reservoir passes.
    uint2 guide_size;
    tex_depth.GetDimensions(guide_size.x, guide_size.y);
    uint2 guide_pixel = restir_guide_pixel(thread_id.xy, resolution, guide_size);
    const float2 uv = (float2(guide_pixel) + 0.5f) / float2(guide_size);

    // Match the primary ray's point-sampled surface. Filtering depth blends unrelated
    // surfaces at edges; a world-space round trip also loses precision far from the origin.
    uint2 active_size = uint2(float2(resolution) * get_render_uv_scale());
    float depth = 0.0f;
    if (all(thread_id.xy < active_size))
        depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
    float view_z = linearize_depth(depth);
    const float denoising_range = max(buffer_frame.camera_far * 0.99f, 1.0f);

    // Sky and untraced allocation padding are invalid for NRD; reverse-Z clears far to 0.
    if (depth <= 0.0f || view_z >= denoising_range)
    {
        tex_uav[thread_id.xy]  = float4(0.0f, 0.0f, 0.0f, 0.0f);
        // a raw zero here decodes to a degenerate normal, pack a unit one so nrd's guide
        // fetches stay finite even though the view z already marks the texel out of range
        tex_uav2[thread_id.xy] = NRD_FrontEnd_PackNormalAndRoughness(float3(0.0f, 0.0f, 1.0f), 1.0f, 0.0f);
        tex_uav3[thread_id.xy] = float4(denoising_range * 2.0f, 0.0f, 0.0f, 0.0f);
        tex_uav4[thread_id.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        restir_specular_input[thread_id.xy] = 0.0f;
        return;
    }

    float3 normal_ws = get_normal(uv);
    float4 material = get_material(uv);
    float raw_roughness = material.r;
    float metallic = material.g;

    // engine velocity is unjittered ndc delta (curr - prev), nrd wants uv motion as prev = curr + mv
    float4 velocity = tex_velocity.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0);
    float2 mv = velocity.xy * float2(-0.5f, 0.5f);
    float2 grid_x = nrd_guide_grid_axis(resolution.x, guide_size.x, buffer_frame.resolution_scale);
    float2 grid_y = nrd_guide_grid_axis(resolution.y, guide_size.y, buffer_frame.resolution_scale);
    float2 grid_x_prev = nrd_guide_grid_axis(resolution.x, guide_size.x, buffer_frame.resolution_scale_previous);
    float2 grid_y_prev = nrd_guide_grid_axis(resolution.y, guide_size.y, buffer_frame.resolution_scale_previous);
    float2 grid_scale = float2(grid_x.x, grid_y.x);
    float2 grid_offset = float2(grid_x.y, grid_y.y);
    float2 grid_scale_prev = float2(grid_x_prev.x, grid_y_prev.x);
    float2 grid_offset_prev = float2(grid_x_prev.y, grid_y_prev.y);
    float2 unjittered_uv = render_uv_to_screen_uv(uv) - buffer_frame.taa_jitter_current * float2(0.5f, -0.5f);
    mv = (unjittered_uv + mv - grid_offset_prev) / grid_scale_prev -
         (unjittered_uv - grid_offset) / grid_scale;

    float3 total_radiance = all(isfinite(tex[thread_id.xy].rgb)) ? max(tex[thread_id.xy].rgb, 0.0f) : 0.0f;
    float3 spec_raw = all(isfinite(tex2[thread_id.xy].rgb)) ? clamp(max(tex2[thread_id.xy].rgb, 0.0f), 0.0f, total_radiance) : 0.0f;
    float3 diff_raw = max(total_radiance - spec_raw, 0.0f);

    float3 albedo = saturate(tex_albedo.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).rgb);
    // Remove the view/roughness-dependent environment BRDF as well as colour.
    // The unpack pass restores it from full-resolution guides after upsampling.
    float3 position_ws = get_position(depth, render_uv_to_screen_uv(uv));
    // NRD reconstructs previous view depth as view_z + mv.z. A camera-only
    // estimate loses object motion along the view axis. The sign of velocity.w
    // marks cutout coverage; its magnitude stores the actual previous depth.
    float previous_view_z = abs(velocity.w);
    if (!isfinite(previous_view_z) || previous_view_z <= 0.0f || previous_view_z >= FLT_MAX_16U)
        previous_view_z = abs(mul(float4(position_ws, 1.0f), buffer_frame.view_previous).z);
    float depth_motion = previous_view_z - view_z;
    float3 view_dir = normalize(get_camera_position() - position_ws);
    float3 diffuse_factor, specular_factor;
    float roughness;
    restir_nrd_material_factors_full(uv, albedo, metallic, raw_roughness,
        saturate(dot(normal_ws, view_dir)), diffuse_factor, specular_factor, roughness);

    // Neighborhood-relative firefly clamp using a 12-tap r=1..2 ring with top-2 trimming.
    // Kills both isolated and small spatial-reuse cluster fireflies before NRD without
    // dimming real bright sunlit surfaces or lamp highlights.
    {
        const int2 ff_offsets[12] = {
            int2(-1, -1), int2( 1, -1), int2(-1,  1), int2( 1,  1),
            int2(-2,  0), int2( 2,  0), int2( 0, -2), int2( 0,  2),
            int2(-2, -2), int2( 2, -2), int2(-2,  2), int2( 2,  2)
        };
        int2 p_center = int2(thread_id.xy);
        int2 p_max    = max(int2(active_size) - 1, int2(0, 0));
        float diff_sum = 0.0f, diff_max1 = 0.0f, diff_max2 = 0.0f;
        float spec_sum = 0.0f, spec_max1 = 0.0f, spec_max2 = 0.0f;
        float count    = 0.0f;
        [unroll] for (uint k = 0u; k < 12u; ++k)
        {
            int2 np = clamp(p_center + ff_offsets[k], int2(0, 0), p_max);
            float3 nt = tex[np].rgb;
            float3 ns = tex2[np].rgb;
            if (!all(isfinite(nt)) || !all(isfinite(ns)))
            {
                continue;
            }
            nt = max(nt, 0.0f);
            ns = clamp(max(ns, 0.0f), 0.0f, nt);
            float3 nd = max(nt - ns, 0.0f);
            float ld = luminance(nd);
            float ls = luminance(ns);
            diff_sum += ld;
            if (ld >= diff_max1)
            {
                diff_max2 = diff_max1;
                diff_max1 = ld;
            }
            else if (ld > diff_max2)
            {
                diff_max2 = ld;
            }
            spec_sum += ls;
            if (ls >= spec_max1)
            {
                spec_max2 = spec_max1;
                spec_max1 = ls;
            }
            else if (ls > spec_max2)
            {
                spec_max2 = ls;
            }
            count += 1.0f;
        }
        if (count > 2.0f)
        {
            float diff_ref = (diff_sum - diff_max1 - diff_max2) / (count - 2.0f);
            float spec_ref = (spec_sum - spec_max1 - spec_max2) / (count - 2.0f);
            float diff_cap = max(diff_ref * 3.5f + 0.15f, 0.35f);
            float rough_t  = saturate((roughness - 0.08f) / 0.35f);
            float spec_cap = max(spec_ref * lerp(6.0f, 3.5f, rough_t) + lerp(0.4f, 0.15f, rough_t), lerp(0.9f, 0.35f, rough_t));
            float ld_cur = luminance(diff_raw);
            if (ld_cur > diff_cap && ld_cur > 1e-6f)
            {
                diff_raw *= diff_cap / ld_cur;
            }
            float ls_cur = luminance(spec_raw);
            if (ls_cur > spec_cap && ls_cur > 1e-6f)
            {
                spec_raw *= spec_cap / ls_cur;
            }
        }
    }

    // Demodulate each separated primary lobe independently so glossy specular
    // reflections are denoised purely by NRD's tight specular channel and never
    // smeared through the wide diffuse filter.
    float3 diff_radiance = float3(
        diffuse_factor.x > 1e-4f ? diff_raw.x / diffuse_factor.x : 0.0f,
        diffuse_factor.y > 1e-4f ? diff_raw.y / diffuse_factor.y : 0.0f,
        diffuse_factor.z > 1e-4f ? diff_raw.z / diffuse_factor.z : 0.0f
    );
    float3 spec_radiance = spec_raw / specular_factor;
    diff_radiance = restir_compress_firefly(diff_radiance, 20.0f, 50.0f);
    spec_radiance = restir_compress_firefly(spec_radiance, 25.0f, 60.0f);
    float hit_dist = max(tex[thread_id.xy].a, 0.0f);
    float spec_hit_dist = max(tex2[thread_id.xy].a, 0.0f);
    if (restir_nrd_glass(uv))
    {
        hit_dist = max(hit_dist, 0.1f);
        spec_hit_dist = max(spec_hit_dist, 0.1f);
    }

    tex_uav[thread_id.xy]  = float4(mv, depth_motion, 0.0f);
    tex_uav2[thread_id.xy] = NRD_FrontEnd_PackNormalAndRoughness(normal_ws, roughness, restir_nrd_glass(uv) ? 1.0f : 0.0f);
    tex_uav3[thread_id.xy] = float4(view_z, 0.0f, 0.0f, 0.0f);
    tex_uav4[thread_id.xy] = RELAX_FrontEnd_PackRadianceAndHitDist(diff_radiance, hit_dist, true);
    restir_specular_input[thread_id.xy] = RELAX_FrontEnd_PackRadianceAndHitDist(spec_radiance, spec_hit_dist, true);
}
