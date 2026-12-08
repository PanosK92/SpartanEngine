/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================
#include "common.hlsl"
#include "common_ray_surface.hlsl"
#include "rt_gi_common.hlsl"
//=============================

// tex  = skysphere
// tex2 = rt_gi_prev_frame_lit (half-res previous frame lit opaque color)
// tex3 = gbuffer_depth_previous
// tex6 = cloud_shadow (expected by common_ray_surface.hlsl -> ray_trace_shadow)
// tex_uav = rt_gi_probe_radiance (rgb = radiance, a = signed hit distance: < 0 screen-space hit, >= 0 hwrt/sky)

static const uint  k_ss_steps               = 16u;
static const float k_ss_max_dist_base       = 2.5f;
static const uint  k_cache_feedback_divisor = 4u;

// short-range screen-space trace against current depth, sampling previous frame's lit scene color
// returns true only on a confident, front-facing, non-disoccluded hit; uncertain cases fall back to hwrt
bool rt_gi_screen_trace(float3 origin, float3 probe_normal, float3 dir, float cam_dist, float jitter, float2 full_res, out float3 out_radiance, out float out_dist)
{
    out_radiance = 0.0f;
    out_dist     = 0.0f;

    float  start_offset = max(0.04f, cam_dist * 0.01f);
    float  trace_dist   = min(4.0f, k_ss_max_dist_base + cam_dist * 0.10f);
    float3 p_start      = origin + dir * start_offset;
    float3 p_end        = p_start + dir * trace_dist;

    float4 clip0 = mul(float4(p_start, 1.0f), get_view_projection());
    float4 clip1 = mul(float4(p_end,   1.0f), get_view_projection());
    if (clip0.w <= 1e-4f)
        return false;

    // clip end point against near plane so clip1.w stays positive
    if (clip1.w <= 0.05f)
    {
        float t_clip = (clip0.w - 0.05f) / max(clip0.w - clip1.w, 1e-5f);
        p_end = lerp(p_start, p_end, saturate(t_clip));
        clip1 = mul(float4(p_end, 1.0f), get_view_projection());
        trace_dist *= saturate(t_clip);
        if (clip1.w <= 0.05f || trace_dist < 0.15f)
            return false;
    }

    float3 ndc0   = clip0.xyz / clip0.w;
    float3 ndc1   = clip1.xyz / clip1.w;
    float2 uv0    = ndc0.xy * float2(0.5f, -0.5f) + 0.5f;
    float2 uv1    = ndc1.xy * float2(0.5f, -0.5f) + 0.5f;
    float  inv_w0 = rcp(clip0.w);
    float  inv_w1 = rcp(clip1.w);

    // screen travel too short to leave the probe's own pixel neighborhood: let hwrt handle it cleanly
    float2 pixel_delta = (uv1 - uv0) * full_res;
    if (dot(pixel_delta, pixel_delta) < 16.0f)
        return false;

    float prev_t        = 0.0f;
    bool  prev_in_front = true;

    [loop]
    for (uint s = 1u; s <= k_ss_steps; s++)
    {
        float t = saturate((float(s) - 0.5f + (jitter - 0.5f)) / float(k_ss_steps));

        float2 screen_uv = lerp(uv0, uv1, t);
        if (any(screen_uv < 0.01f) || any(screen_uv > 0.99f))
            return false;

        // skip samples still within 3 pixels of the probe origin to guarantee zero self-intersection
        float2 travel_px = (screen_uv - uv0) * full_res;
        if (dot(travel_px, travel_px) < 9.0f)
        {
            prev_t = t;
            continue;
        }

        float2 render_uv = screen_uv_to_render_uv(screen_uv);
        float  scene_z   = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), render_uv, 0.0f).r;
        if (scene_z <= 0.0f)
        {
            prev_t        = t;
            prev_in_front = true;
            continue;
        }

        // ndc.z is already z/w, which is exactly affine in screen-space uv (reversed-z: larger = closer)
        float ray_z = lerp(ndc0.z, ndc1.z, t);
        if (ray_z >= scene_z)
        {
            prev_t        = t;
            prev_in_front = true;
            continue;
        }

        // only accept a crossing from in front of geometry to behind it within a tight linear depth thickness
        float lin_ray   = linearize_depth(saturate(ray_z));
        float lin_scene = linearize_depth(scene_z);
        float thickness = max(0.12f, lin_scene * 0.04f);

        if (!prev_in_front || (lin_ray - lin_scene) > thickness * 2.0f)
        {
            prev_t        = t;
            prev_in_front = false;
            continue;
        }

        // binary refine crossing interval [prev_t, t]
        float lo = prev_t;
        float hi = t;
        [unroll]
        for (uint b = 0u; b < 3u; b++)
        {
            float  mid     = 0.5f * (lo + hi);
            float2 mid_suv = lerp(uv0, uv1, mid);
            float  mid_sz  = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), screen_uv_to_render_uv(mid_suv), 0.0f).r;
            float  mid_rz  = lerp(ndc0.z, ndc1.z, mid);
            if (mid_sz > 0.0f && mid_rz < mid_sz)
                hi = mid;
            else
                lo = mid;
        }

        float2 hit_suv   = lerp(uv0, uv1, hi);
        float2 hit_ruv   = screen_uv_to_render_uv(hit_suv);
        float  hit_depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), hit_ruv, 0.0f).r;
        if (hit_depth <= 0.0f)
            return false;

        // exact world-space fraction along ray corresponding to screen-space fraction hi
        float  t_world = (hi * inv_w1) / max(lerp(inv_w0, inv_w1, hi), 1e-6f);
        float3 ray_pos = p_start + dir * (t_world * trace_dist);
        float3 hit_pos = get_position(hit_depth, hit_suv);
        float  hit_len = length(hit_pos - origin);

        float hit_thickness = max(0.12f, length(hit_pos - get_camera_position()) * 0.035f);
        if (length(hit_pos - ray_pos) > hit_thickness || hit_len < max(0.08f, cam_dist * 0.02f))
            return false;

        uint2  hit_px     = min(uint2(hit_ruv * full_res), uint2(full_res) - 1u);
        uint2  hit_npack  = tex_normal[hit_px];
        float3 hit_geo    = gbuffer_unpack_geometric_normal(hit_npack);
        float3 hit_normal = dot(hit_geo, hit_geo) > 0.25f ? hit_geo : gbuffer_unpack_normal(hit_npack);
        if (dot(hit_normal, get_camera_position() - hit_pos) < 0.0f)
        {
            hit_normal = -hit_normal;
        }

        // reject back-face hits and near-coplanar self-hits (a flat surface cannot light itself)
        if (dot(hit_normal, -dir) <= 0.12f)
            return false;
        if (dot(hit_pos - origin, probe_normal) < max(0.08f, cam_dist * 0.02f))
            return false;

        // reproject hit point into previous frame lit color and verify against previous depth
        float4 prev_clip = mul(float4(hit_pos, 1.0f), get_view_projection_previous());
        if (prev_clip.w <= 1e-4f)
            return false;
        float3 prev_ndc = prev_clip.xyz / prev_clip.w;
        float2 prev_suv = prev_ndc.xy * float2(0.5f, -0.5f) + 0.5f;
        if (any(prev_suv < 0.01f) || any(prev_suv > 0.99f))
            return false;

        float2 prev_ruv   = screen_uv_to_render_uv(prev_suv);
        float  prev_depth = tex3.SampleLevel(GET_SAMPLER(sampler_point_clamp), prev_ruv, 0.0f).r;
        if (prev_depth <= 0.0f)
            return false;

        float linear_expected = linearize_depth(saturate(prev_ndc.z));
        float linear_prev     = linearize_depth(prev_depth);
        if (abs(linear_expected - linear_prev) > max(0.15f, linear_expected * 0.05f))
            return false;

        float3 lit = tex2.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), prev_ruv, 0.0f).rgb;
        if (any(isnan(lit)) || any(isinf(lit)))
            return false;

        // compress extreme specular glints and thin emissives so one lucky ray does not firefly a probe
        out_radiance = rt_gi_compress_radiance(max(lit, 0.0f), 4.0f, 8.0f);
        out_dist     = hit_len;
        return true;
    }

    return false;
}

[numthreads(8, 8, 1)]
void main_cs(uint3 group_id : SV_GroupID, uint3 local_id : SV_GroupThreadID)
{
    uint grid_w           = pass_uint(pass_rt_gi::grid_width);
    uint grid_h           = pass_uint(pass_rt_gi::grid_height);
    uint max_adaptive     = pass_uint(pass_rt_gi::max_adaptive_probes);
    uint atlas_probes_x   = pass_uint(pass_rt_gi::atlas_probes_x);
    uint light_count      = pass_uint(pass_rt_gi::light_count);
    float mip_count       = pass_float(pass_rt_gi::mip_count);
    bool prev_frame_valid = pass_bool(pass_rt_gi::prev_frame_valid);

    uint uniform_count  = grid_w * grid_h;
    uint adaptive_count = min(rt_gi_adaptive_grid[0], max_adaptive);
    uint active_probes  = uniform_count + adaptive_count;

    uint probe_index = group_id.y * atlas_probes_x + group_id.x;
    uint2 atlas_px   = rt_gi_probe_atlas_origin(probe_index, atlas_probes_x) + local_id.xy;

    if (probe_index >= active_probes)
    {
        tex_uav[atlas_px] = 0.0f;
        return;
    }

    RtGiProbe probe = rt_gi_probes[probe_index];
    if (!rt_gi_probe_is_valid(probe))
    {
        tex_uav[atlas_px] = 0.0f;
        return;
    }

    // world-space octahedral ray direction with spatially-stratified progressive low-discrepancy jitter
    // covers the full octahedral cell over time so temporal accumulation converges smoothly instead of repeating 8 fixed angles
    uint2  probe_px    = rt_gi_unpack_pixel(probe.screen_packed);
    uint2  probe_tile  = probe_px / rt_gi_tile_size;
    uint   spatial_idx = (probe_tile.x & 7u) + ((probe_tile.y & 7u) << 3u);
    uint   cell_idx    = local_id.y * 8u + local_id.x;
    uint   seq_idx     = (buffer_frame.frame & 1023u) * 64u + spatial_idx + cell_idx * 17u;
    uint   seed        = (probe_index * 1973u + cell_idx * 9277u + buffer_frame.frame * 26699u) | 1u;
    float2 jitter      = rt_gi_r2(seq_idx);
    float2 oct_uv      = ((float2(local_id.xy) + lerp(0.03f, 0.97f, jitter)) / float(rt_gi_oct_res)) * 2.0f - 1.0f;
    float3 dir         = rt_gi_oct_decode(oct_uv);
    float2 ray_seed_px = float2(probe_px) + float2(local_id.xy) * float2(13.0f, 29.0f);

    // skip lower-hemisphere rays; world-space octahedral mapping keeps all probes direction-aligned
    // and tracing only the upper hemisphere halves the ray count (~32 rays per probe = ~0.13 rays/pixel)
    float n_dot_d = dot(dir, probe.normal);
    if (n_dot_d <= 0.02f)
    {
        tex_uav[atlas_px] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    float2 full_res;
    tex_depth.GetDimensions(full_res.x, full_res.y);

    float  cam_dist     = length(probe.position - get_camera_position());
    float  origin_bias  = max(0.025f, max(cam_dist * 0.0025f, rt_lod_shadow_offset(cam_dist)));
    float3 ray_origin   = probe.position + probe.normal * origin_bias;

    // stage a: fast short-range screen-space trace against previous lit frame
    if (prev_frame_valid)
    {
        float3 ss_radiance;
        float  ss_dist;
        if (rt_gi_screen_trace(ray_origin, probe.normal, dir, cam_dist, jitter.x, full_res, ss_radiance, ss_dist))
        {
            // negative alpha flags a screen-space hit for debug view 4
            tex_uav[atlas_px] = validate_output(float4(ss_radiance, -ss_dist));
            return;
        }
    }

    // stage b: hardware rt inline ray query against tlas
    // ensure geometry_infos is referenced in pipeline layout
    if (geometry_infos[0].vertex_offset == 0xFFFFFFFFu)
    {
        tex_uav[atlas_px] = 0.0f;
        return;
    }

    RayDesc ray;
    ray.Origin    = ray_origin;
    ray.Direction = dir;
    ray.TMin      = 0.01f;
    ray.TMax      = rt_gi_max_trace_dist;

    // wide diffuse ray cone keeps texture lookups at coarse mips for cache efficiency
    float2 cone = float2(origin_bias, 0.28f);
    RaySurface hit = ray_surface_trace(ray, cone);

    float3 radiance = 0.0f;
    float  hit_dist = rt_gi_max_trace_dist;

    if (!hit.hit)
    {
        // sky miss: sample prefiltered skysphere mip matching octahedral texel solid angle
        float sky_mip = clamp(mip_count * 0.35f, 0.0f, max(mip_count - 1.0f, 0.0f));
        radiance      = tex.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(dir), sky_mip).rgb;
    }
    else
    {
        hit_dist = hit.hit_distance;

        // far-field converged radiance cache shortcut avoids extra shadow rays on distant hits
        float3 lookup_jitter = (float3(rt_gi_hash_float(seed), rt_gi_hash_float(seed), rt_gi_hash_float(seed)) - 0.5f) * 0.4f;
        float  cache_conf;
        float  cache_open;
        float3 cache_direct;
        float3 cache_bounced = radiance_cache_lookup(hit.position, hit.normal, lookup_jitter, cache_conf, cache_open, cache_direct);

        if (cache_conf >= 0.95f && hit_dist > 8.0f)
        {
            float3 hit_diffuse = hit.albedo * (1.0f - hit.metallic);
            radiance           = hit.emission + hit_diffuse * (cache_direct + cache_bounced);
        }
        else
        {
            radiance = ray_surface_shade_secondary(hit, -dir, tex, mip_count, ray_seed_px, light_count);

            // amortized true 2nd-bounce + fresh direct light radiance cache update
            // keeps updating direct light even after warm-up (at lower cadence) so multi-light indoor cells
            // continuously converge instead of freezing their first noisy samples forever
            uint update_divisor = cache_conf < 0.85f ? k_cache_feedback_divisor : (k_cache_feedback_divisor * 4u);
            if (((probe_index + local_id.x + local_id.y * 8u + buffer_frame.frame) % update_divisor) == 0u)
            {
                float3 direct_at_hit = ray_direct_light(hit.position, hit.normal, ray_seed_px, light_count);

                float2 xi = float2(rt_gi_hash_float(seed), rt_gi_hash_float(seed));
                float3 t_vec, b_vec;
                find_best_axis_vectors(hit.normal, t_vec, b_vec);
                float  rad_b      = sqrt(xi.x);
                float  phi_b      = xi.y * PI2;
                float3 bounce_dir = normalize(t_vec * (rad_b * cos(phi_b)) + b_vec * (rad_b * sin(phi_b)) + hit.normal * sqrt(max(0.0f, 1.0f - xi.x)));

                RayDesc bounce_ray;
                bounce_ray.Origin    = hit.position + hit.normal * 0.02f;
                bounce_ray.Direction = bounce_dir;
                bounce_ray.TMin      = 0.01f;
                bounce_ray.TMax      = 40.0f;

                RaySurface far_end = ray_surface_trace(bounce_ray, float2(0.02f, 0.5f));
                float3 incoming    = far_end.hit
                    ? ray_surface_shade_secondary(far_end, -bounce_dir, tex, mip_count, ray_seed_px + float2(31.0f, 47.0f), light_count)
                    : tex.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(bounce_dir), mip_count * 0.5f).rgb;
                incoming = rt_gi_compress_radiance(max(incoming, 0.0f), 5.0f, 10.0f);

                float3 update_jitter = float3(rt_gi_hash_float(seed), rt_gi_hash_float(seed), rt_gi_hash_float(seed)) - 0.5f;
                radiance_cache_update(hit.position, hit.normal, update_jitter, incoming, far_end.hit ? 0.0f : 1.0f, direct_at_hit);
            }
        }

        radiance = rt_gi_compress_radiance(max(radiance, 0.0f), 5.0f, 10.0f);
    }

    tex_uav[atlas_px] = validate_output(float4(radiance, hit_dist));
}
