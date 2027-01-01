/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_RT_GI
//= INCLUDES ==================
#include "common.hlsl"
#define RAY_SHADOW_ATLAS
#include "common_ray_surface.hlsl"
#include "rt_gi_common.hlsl"
#include "brdf.hlsl"
//=============================

float3 rt_gi_reflected_sun(RaySurface hit, float3 diffuse, float3 view_dir, float3 sunlight)
{
    return probe_reflected_sun(hit.normal, hit.albedo, hit.metallic, hit.roughness, diffuse,
        -light_parameters[0].direction, view_dir, sunlight, rcp(float(rt_gi_oct_res)));
}

// tex     = skysphere
// tex2    = raster shadow atlas
// tex3    = previous coverage per direction (sky, emissive surface)
// tex4    = rt_gi_probe_radiance_prev
// tex6    = cloud_shadow (expected by common_ray_surface.hlsl -> ray_trace_shadow)
// tex_uav = rt_gi_probe_radiance (rgb = radiance, a = hit distance)
// tex_uav2 = current coverage, reprojected with the same weights as radiance

// The receiving probe travels with the camera, as cabin trim and hands do.
static bool gi_receiver_rides = false;

float4 rt_gi_trace_single_ray(
    float3    ray_origin,
    float3    dir,
    float2    cone,
    float2    ray_seed_px,
    uint      light_count,
    float     mip_count,
    float     paper_white,
    uint      feedback_slot,
    inout uint seed,
    out float2 coverage,
    out float sun_luma,
    out float lamp_size)
{
    // hardware rt inline ray query against tlas (100% view-independent: zero screen-edge pops, zero specular leakage)
    RayDesc ray;
    ray.Origin    = ray_origin;
    ray.Direction = dir;
    ray.TMin      = 0.01f;
    ray.TMax      = rt_gi_max_trace_dist;

    // A thin panel can catch a probe behind its own surface. Keep the one
    // retry in the same loop so it shares the large material evaluation.
    RaySurface hit;
    [loop]
    for (uint attempt = 0u; attempt < 2u; ++attempt)
    {
        hit = ray_surface_trace(ray, cone);
        if (attempt != 0u || !hit.hit || hit.front_face || hit.hit_distance >= 0.20f)
            break;
        ray.Origin = hit.position + dir * 0.02f;
        ray.TMin   = 0.005f;
        ray.TMax   = max(rt_gi_max_trace_dist - hit.hit_distance, 1.0f);
    }

    float3 radiance = 0.0f;
    float  hit_dist = rt_gi_max_hit_dist;

    sun_luma  = 0.0f;
    lamp_size = 0.0f;
    bool emitter_hit = hit.hit && any(hit.emission > 1e-4f);
    // Part of the view the hit triangle covers. The probe can average a panel or a tube, but it meets
    // a bulb once in hundreds of rays, and each hit would glow as a blotch at night.
    if (emitter_hit)
        lamp_size = hit.triangle_area * abs(dot(hit.geometric_normal, dir)) / (PI * max(hit.hit_distance * hit.hit_distance, 1e-4f));
    coverage = float2(!hit.hit, emitter_hit);
    if (!hit.hit)
    {
        // sky miss: sample prefiltered skysphere mip matching cell solid angle
        float sky_mip = clamp(mip_count * 0.40f, 0.0f, max(mip_count - 1.0f, 0.0f));
        radiance      = tex.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(dir), sky_mip).rgb;
        float sky_knee = min(8.0f,  paper_white * 32.0f);
        float sky_sh   = min(16.0f, paper_white * 64.0f);
        radiance       = rt_gi_compress_radiance(max(radiance, 0.0f), sky_knee, sky_sh);
    }
    else
    {
        hit_dist = hit.hit_distance;
        bool hit_rides = radiance_cache_hit_rides(gi_receiver_rides, hit.position, hit_dist);
        radiance_cache_ride(hit_rides);

        float3 hit_diffuse = hit.albedo * (1.0f - hit.metallic);
        bool has_diffuse   = any(hit_diffuse > 0.0f);
        bool feedback_probe = (feedback_slot & 7u) == 0u && !emitter_hit && has_diffuse;
        bool refresh_probe  = feedback_probe && feedback_slot == 0u;

        float3 sun_diffuse = radiance_cache_sun_diffuse(hit.normal);
        float  cache_conf = 0.0f, cache_open = 0.0f, direct_conf = 0.0f, reuse = 0.0f;
        float3 cache_direct = 0.0f, cache_bounced = 0.0f, sun_bound = 0.0f;
        bool   feed_cache = false;
        // A conductor can still reflect sunlight into the receiving probe.
        bool trace_direct = any(sun_diffuse > 0.0f);
        uint direct_lights = 1u;
        if (has_diffuse)
        {
            // Only the destination cell decides whether it needs a new sample.
            // Neighbours can shade this hit but must not starve a cold cell.
            feed_cache = refresh_probe;
            if (feedback_probe && !refresh_probe)
            {
                float cell_conf, cell_open;
                float3 cell_direct;
                radiance_cache_lookup(hit.position, hit.normal, 0.0f, cell_conf, cell_open, cell_direct);
                feed_cache = cell_conf < 0.25f;
            }

            cache_bounced = radiance_cache_lookup_filtered(hit.position, hit.normal, 0.0f,
                cache_conf, cache_open, cache_direct, direct_conf);
            // A recent shadow is valid black. Fade to the filtered estimate only
            // when its direct samples are fresh. Never write it back as new light.
            reuse = (feed_cache || light_count == 0u) ? 0.0f :
                smoothstep(8.0f, 12.0f, hit_dist) * smoothstep(0.5f, 0.85f, direct_conf);
            // The cache stores the sum of all lights. If a fully reused cell
            // might contain sunlight and lamps, check only the sun's visibility.
            sun_bound = min(cache_direct, sun_diffuse);
            trace_direct = reuse < 1.0f || (light_count > 1u && any(sun_bound > 0.0f));
            direct_lights = reuse < 1.0f ? light_count : 1u;
        }

        float3 direct_at_hit = cache_direct;
        float3 sunlight = sun_bound;
        [branch]
        if (trace_direct)
        {
            float3 fresh_sun;
            float3 fresh = ray_direct_light_diffuse(hit.position, hit.normal, ray_seed_px, direct_lights, fresh_sun);
            direct_at_hit = lerp(fresh, cache_direct, reuse);
            sunlight = has_diffuse ? lerp(fresh_sun, min(fresh_sun, cache_direct), reuse) : fresh_sun;
        }

        if (!has_diffuse)
        {
            radiance = hit.emission;
            if (trace_direct)
            {
                float3 reflected_sun = rt_gi_reflected_sun(hit, hit_diffuse, -dir, sunlight);
                radiance += reflected_sun;
                sun_luma = luminance(reflected_sun);
            }
        }
        else
        {
            float  cache_weight  = saturate(cache_conf * 4.0f);
            float3 indirect      = cache_bounced;
            if (cache_weight < 1.0f)
            {
                float sky_vis = cache_open;
                [branch]
                if (!is_split_rc_enabled() && cache_conf <= 0.05f)
                {
                    sky_vis = ray_trace_sky_visibility(hit.position, hit.normal, hit.normal);
                }
                indirect = lerp(ray_sky_ambient(tex, mip_count, hit.normal) * sky_vis, cache_bounced, cache_weight);
            }
            radiance = hit.emission + hit_diffuse * (max(direct_at_hit - sunlight, 0.0f) + indirect);
            if (any(sunlight > 0.0f))
            {
                float3 reflected_sun = rt_gi_reflected_sun(hit, hit_diffuse, -dir, sunlight);
                radiance += reflected_sun;
                sun_luma = luminance(reflected_sun);
            }
            // Retain the diffuse history allowance across filtered shadow edges.
            if (light_count > 1u)
                sun_luma = max(sun_luma, reuse * luminance(hit_diffuse * sun_bound));

            // Seed cold hits at 1/8 and refresh converged cells at 1/32.
            if (feed_cache)
            {
                float2 xi = float2(pcg_random(seed), pcg_random(seed));
                float3 t_vec, b_vec;
                rt_gi_build_basis(hit.normal, t_vec, b_vec);
                float  rad_b      = sqrt(xi.x);
                float  phi_b      = xi.y * PI2;
                float3 bounce_dir = normalize(t_vec * (rad_b * cos(phi_b)) + b_vec * (rad_b * sin(phi_b)) + hit.normal * sqrt(max(0.0f, 1.0f - xi.x)));

                RayDesc bounce_ray;
                bounce_ray.Origin    = hit.position + hit.normal * 0.02f;
                bounce_ray.Direction = bounce_dir;
                bounce_ray.TMin      = 0.01f;
                bounce_ray.TMax      = rt_gi_max_trace_dist;

                RaySurface far_end  = ray_surface_trace(bounce_ray, ray_cone_propagate(cone, hit_dist));
                float3     incoming;
                float      bounce_sun_luma = 0.0f;
                bool emissive_bounce = far_end.hit && any(far_end.emission > 1e-4f);
                if (!far_end.hit)
                {
                    incoming = tex.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(bounce_dir), mip_count * 0.55f).rgb;
                    incoming = rt_gi_compress_radiance(max(incoming, 0.0f), min(3.0f, paper_white * 12.0f), min(6.0f, paper_white * 24.0f));
                }
                else
                {
                    radiance_cache_ride(radiance_cache_hit_rides(hit_rides, far_end.position, far_end.hit_distance));
                    incoming = ray_surface_shade_secondary_gi(far_end, -bounce_dir, tex, mip_count, ray_seed_px + float2(31.0f, 47.0f), light_count);
                    radiance_cache_ride(hit_rides);
                    float3 diffuse = far_end.albedo * (1.0f - far_end.metallic);
                    bounce_sun_luma = luminance(diffuse * radiance_cache_sun_diffuse(far_end.normal));
                }
                radiance_cache_update(hit.position, hit.normal, 0.0f, incoming, far_end.hit ? 0.0f : 1.0f,
                    direct_at_hit, emissive_bounce, bounce_sun_luma);
            }
        }

        // Bound reflected light here. Emission is limited once directional
        // history is available, including on a probe's first trace.
        float knee        = min(8.0f,  paper_white * 20.0f);
        float shoulder    = min(16.0f, paper_white * 40.0f);
        radiance = rt_gi_compress_radiance(max(radiance - hit.emission, 0.0f), max(knee, sun_luma), shoulder)
                 + hit.emission;
    }

    return float4(radiance, min(hit_dist, rt_gi_max_hit_dist));
}

groupshared uint gs_prev_match_packed;

// A probe's 64 directions share the four previous receivers. Only the atlas
// coordinates within each receiver and the hit-distance test vary by direction.
struct RtGiHistoryTap
{
    float3 normal;
    float  weight;
    float3 tangent;
    uint   aligned;
    float3 bitangent;
    uint2  origin;
};

groupshared RtGiHistoryTap gs_history_taps[4];
groupshared float2 gs_level[64];
groupshared float  gs_light_changed;
groupshared float  gs_tile_level;

RtGiHistoryTap rt_gi_history_tap(RtGiProbe probe, uint index, float2 prev_px_unjit, uint2 grid,
    uint atlas_probes_x, bool dynamic_receiver, float expected_prev_z, float plane_tol, float dist_tol)
{
    RtGiHistoryTap tap = (RtGiHistoryTap)0;
    // The center of uniform tile t is t * tile_size + tile_size/2 + 0.5.
    float2 prev_grid = (prev_px_unjit - float(rt_gi_tile_size / 2u) - 0.5f) / float(rt_gi_tile_size);
    int2   base_pt   = int2(floor(prev_grid));
    float2 frac_pt   = saturate(prev_grid - float2(base_pt));
    int    dx        = int(index & 1u);
    int    dy        = int(index >> 1u);
    int2   pt        = base_pt + int2(dx, dy);
    if (any(pt < 0) || any(pt >= int2(grid)))
        return tap;

    uint      p_idx = uint(pt.y) * grid.x + uint(pt.x);
    RtGiProbe pp    = rt_gi_probes_prev[p_idx];
    if (!rt_gi_probe_is_valid(pp))
        return tap;

    float ndot = dot(probe.normal, pp.normal);
    if (ndot < (dynamic_receiver ? 0.92f : 0.85f))
        return tap;

    float w_geom;
    if (dynamic_receiver)
    {
        float pz      = linearize_depth(pp.depth);
        float rel_err = abs(expected_prev_z - pz) / max(expected_prev_z, 0.1f);
        if (rel_err > 0.035f)
            return tap;
        w_geom = (1.0f - smoothstep(0.01f, 0.035f, rel_err)) * pow(saturate(ndot), 12.0f);
    }
    else
    {
        float3 diff      = probe.position - pp.position;
        float  dist      = length(diff);
        float  plane_err = max(abs(dot(diff, probe.normal)), abs(dot(diff, pp.normal)));
        if (plane_err > plane_tol || dist > dist_tol)
            return tap;
        w_geom = exp2(-plane_err * rcp(plane_tol)) * exp2(-dist * rcp(dist_tol)) * pow(saturate(ndot), 8.0f);
    }

    float w_bi = (dx == 0 ? (1.0f - frac_pt.x) : frac_pt.x) * (dy == 0 ? (1.0f - frac_pt.y) : frac_pt.y);
    tap.weight = w_bi * w_geom;
    if (tap.weight <= 1e-3f)
        return tap;

    tap.origin  = rt_gi_probe_atlas_origin(p_idx, atlas_probes_x);
    tap.aligned = ndot >= 0.995f && rt_gi_same_basis(probe.normal, pp.normal) ? 1u : 0u;
    if (tap.aligned == 0u)
    {
        tap.normal = pp.normal;
        rt_gi_build_basis(pp.normal, tap.tangent, tap.bitangent);
    }
    return tap;
}

[numthreads(8, 8, 1)]
void main_cs(uint3 group_id : SV_GroupID, uint3 local_id : SV_GroupThreadID)
{
    uint grid_w         = pass_uint(pass_rt_gi::grid_width);
    uint grid_h         = pass_uint(pass_rt_gi::grid_height);
    uint max_adaptive   = pass_uint(pass_rt_gi::max_adaptive_probes);
    uint atlas_probes_x = pass_uint(pass_rt_gi::atlas_probes_x);
    uint light_count    = pass_uint(pass_rt_gi::light_count);
    float mip_count     = pass_float(pass_rt_gi::mip_count);

    uint uniform_count  = grid_w * grid_h;
    uint adaptive_count = min(rt_gi_adaptive_grid[0], max_adaptive);
    uint active_probes  = uniform_count + adaptive_count;

    uint  probe_index = group_id.y * atlas_probes_x + group_id.x;
    uint2 atlas_px    = group_id.xy * rt_gi_oct_res + local_id.xy;

    if (probe_index >= active_probes)
    {
        tex_uav[atlas_px] = 0.0f;
        tex_uav2[atlas_px] = 0.0f;
        if (local_id.x == 0u && local_id.y == 0u && probe_index < uniform_count + max_adaptive)
        {
            rt_gi_probes[probe_index].screen_packed = rt_gi_probe_invalid;
        }
        return;
    }

    RtGiProbe probe = rt_gi_probes[probe_index];
    if (!rt_gi_probe_is_valid(probe))
    {
        tex_uav[atlas_px] = 0.0f;
        tex_uav2[atlas_px] = 0.0f;
        return;
    }

    // ensure geometry_infos is referenced in pipeline layout
    if (geometry_infos[0].vertex_offset == 0xFFFFFFFFu)
    {
        tex_uav[atlas_px] = 0.0f;
        tex_uav2[atlas_px] = 0.0f;
        return;
    }

    uint2  probe_px    = rt_gi_unpack_pixel(probe.screen_packed);
    bool   leaf        = rt_gi_leaf(tex_normal[probe_px]);
    uint2  probe_tile  = probe_px / rt_gi_tile_size;
    uint2  sub_tile    = probe_px / rt_gi_adaptive_size;
    uint   cell_idx    = local_id.y * 8u + local_id.x;
    float  cam_dist    = length(probe.position - get_camera_position());
    bool   prev_valid  = pass_bool(pass_rt_gi::prev_frame_valid);
    bool   res_match   = abs(buffer_frame.resolution_scale - buffer_frame.resolution_scale_previous) < 1e-3f;

    // Older executables can hot-load this shader with a single-grid allocation.
    uint capacity, stride;
    rt_gi_adaptive_grid.GetDimensions(capacity, stride);
    uint grid_size = uniform_count * 4u;
    bool have_grid = capacity >= 1u + grid_size * 2u + 2u;
    if (prev_valid && have_grid)
        res_match = res_match && rt_gi_adaptive_grid[capacity - 2u] == rt_gi_pack_pixel(uint2(grid_w, grid_h));

    float2 full_res;
    tex_depth.GetDimensions(full_res.x, full_res.y);
    float2 active_res = max(floor(full_res * buffer_frame.resolution_scale), float2(1.0f, 1.0f));

    // reproject probe into previous frame BEFORE ray tracing so stationary probes can lock their exact world position
    // and normal, and dynamic-object probes (e.g. moving vehicles) track their own surface via the velocity buffer
    bool   reproj_valid    = false;
    float2 prev_px_unjit   = 0.0f;
    float2 curr_px_center  = float2(probe_px) + 0.5f;
    float  plane_tol       = max(0.03f, cam_dist * 0.015f);
    float  dist_tol        = max(0.75f, cam_dist * 0.18f);
    // tex_velocity.xy is already unjittered (curr_unjit_ndc - prev_unjit_ndc in g_buffer.hlsl)
    float4 velocity        = tex_velocity[probe_px];
    float2 vel_ndc         = velocity.xy;
    float  obj_vel_px      = length(vel_ndc * float2(0.5f, -0.5f) * active_res);
    float  object_prev_z   = abs(velocity.w);
    float  probe_dyn_blend = 0.0f;
    float  expected_prev_z = linearize_depth(probe.depth);
    bool   stable_motion   = !leaf && rt_gi_surface_stability(obj_vel_px, probe.depth, object_prev_z) > 0.5f;

    if (prev_valid && res_match)
    {
        float2 curr_screen_uv = render_uv_to_screen_uv(curr_px_center / full_res);
        float3 prev_cam       = rt_gi_camera_previous(curr_screen_uv, probe.depth);
        // A camera-mounted surface can move behind the old eye in world
        // space while its object velocity still leads to the correct pixel.
        if (prev_cam.z > 0.0f || stable_motion)
        {
            float2 vel_matrix      = prev_cam.xy - curr_screen_uv;
            float2 vel_buffer      = (buffer_frame.taa_jitter_previous - buffer_frame.taa_jitter_current - vel_ndc) * float2(0.5f, -0.5f);
            float  vel_disagree_px = length((vel_buffer - vel_matrix) * active_res);
            probe_dyn_blend        = smoothstep(0.6f, 1.8f, vel_disagree_px);

            float2 prev_uv = curr_screen_uv + lerp(vel_matrix, vel_buffer, probe_dyn_blend);
            if (all(prev_uv >= 0.0f) && all(prev_uv <= 1.0f))
            {
                float2 jitter_delta_px = (buffer_frame.taa_jitter_previous - buffer_frame.taa_jitter_current) * float2(0.5f, -0.5f) * active_res;
                prev_px_unjit          = prev_uv * active_res - jitter_delta_px;
                expected_prev_z        = (probe_dyn_blend > 0.5f && object_prev_z > 0.0f && object_prev_z < FLT_MAX_16U)
                    ? object_prev_z
                    : linearize_depth(saturate(prev_cam.z));
                reproj_valid           = true;
            }
        }
    }

    // Uniform probes keep their indices. Adaptive indices are allocated afresh each frame.
    uint locked_prev_idx = rt_gi_probe_invalid;
    bool is_stationary   = reproj_valid && probe_dyn_blend < 0.05f && length(prev_px_unjit - curr_px_center) < 0.50f && obj_vel_px < 0.35f;
    bool follows_camera  = reproj_valid && stable_motion && probe_dyn_blend > 0.5f;
    // The receiver itself moves and its velocity leads back to its own surface.
    bool tracked_motion  = reproj_valid && !leaf && probe_dyn_blend > 0.5f && object_prev_z > 0.0f && object_prev_z < FLT_MAX_16U;

    if (probe_index < uniform_count)
    {
        if (is_stationary || follows_camera)
        {
            RtGiProbe pp = rt_gi_probes_prev[probe_index];
            if (rt_gi_probe_is_valid(pp))
            {
                float  ndot      = dot(probe.normal, pp.normal);
                float3 diff      = probe.position - pp.position;
                float  plane_err = max(abs(dot(diff, probe.normal)), abs(dot(diff, pp.normal)));
                // Match a moving receiver in the previous view. Only a world-static
                // match may pin the ray origin or skip tracing below.
                bool matches = follows_camera
                    ? ndot >= 0.92f && abs(linearize_depth(pp.depth) - object_prev_z) <= object_prev_z * 0.02f
                    : ndot >= 0.88f && plane_err <= plane_tol && length(diff) <= dist_tol;
                if (matches)
                {
                    locked_prev_idx = probe_index;
                }
            }
        }
    }

    if (reproj_valid && locked_prev_idx == rt_gi_probe_invalid && probe_index >= uniform_count)
    {
        if (cell_idx == 0u)
        {
            gs_prev_match_packed = 0xFFFFFFFFu;
        }
        GroupMemoryBarrierWithGroupSync();

        // Any probe within 10 pixels lies at most two 8x8 tiles away on each axis,
        // including centers clamped at the last pixel of a partial tile.
        int2 center = int2(floor(prev_px_unjit / float(rt_gi_adaptive_size)));
        uint scan_limit = have_grid ? 25u : max_adaptive;
        for (uint i = cell_idx; i < scan_limit; i += 64u)
        {
            uint s = i;
            if (have_grid)
            {
                int2 tile = center + int2(i % 5u, i / 5u) - 2;
                if (any(tile < 0) || any(tile >= int2(grid_w * 2u, grid_h * 2u)))
                    continue;

                uint slot = rt_gi_adaptive_grid[1u + grid_size + uint(tile.y) * grid_w * 2u + uint(tile.x)];
                if (slot == 0u || slot > max_adaptive)
                    continue;
                s = slot - 1u;
            }
            uint      cand_idx = uniform_count + s;
            RtGiProbe cp       = rt_gi_probes_prev[cand_idx];
            if (!rt_gi_probe_is_valid(cp))
                continue;

            float2 cp_center = float2(rt_gi_unpack_pixel(cp.screen_packed)) + 0.5f;
            float  px_err    = length(cp_center - prev_px_unjit);
            if (px_err > 10.0f)
                continue;

            float ndot = dot(probe.normal, cp.normal);
            if (ndot < (probe_dyn_blend > 0.5f ? 0.92f : 0.85f))
                continue;

            float score_metric = 0.0f;
            if (probe_dyn_blend > 0.5f)
            {
                float pz      = linearize_depth(cp.depth);
                float rel_err = abs(expected_prev_z - pz) / max(expected_prev_z, 0.1f);
                if (rel_err > 0.035f)
                    continue;
                score_metric = rel_err * 512.0f;
            }
            else
            {
                float3 diff      = probe.position - cp.position;
                float  dist      = length(diff);
                float  plane_err = max(abs(dot(diff, probe.normal)), abs(dot(diff, cp.normal)));
                if (plane_err > plane_tol || dist > dist_tol)
                    continue;
                score_metric = dist * 256.0f;
            }

            uint score  = min(uint(px_err * 64.0f + score_metric), 0xFFFFu);
            uint packed = (score << 16u) | (s & 0xFFFFu);
            InterlockedMin(gs_prev_match_packed, packed);
        }
        GroupMemoryBarrierWithGroupSync();

        if (gs_prev_match_packed != 0xFFFFFFFFu)
        {
            locked_prev_idx = uniform_count + (gs_prev_match_packed & 0xFFFFu);
        }
    }

    // Finish sharing the receiver data before the per-direction history return.
    if (reproj_valid && locked_prev_idx == rt_gi_probe_invalid && cell_idx < 4u)
    {
        gs_history_taps[cell_idx] = rt_gi_history_tap(probe, cell_idx, prev_px_unjit, uint2(grid_w, grid_h),
            atlas_probes_x, probe_dyn_blend > 0.5f, expected_prev_z, plane_tol, dist_tol);
    }
    GroupMemoryBarrierWithGroupSync();

    // lock stationary probe position & normal to previous frame ONLY when matched to the exact same probe pixel
    // so rays trace from a bit-exact constant world anchor without ever drifting onto a neighboring adaptive probe
    bool exact_lock = false;
    if (locked_prev_idx != rt_gi_probe_invalid && is_stationary)
    {
        RtGiProbe pp = rt_gi_probes_prev[locked_prev_idx];
        if (pp.screen_packed == probe.screen_packed)
        {
            exact_lock     = true;
            probe.position = pp.position;
            probe.normal   = pp.normal;
            if (cell_idx == 0u)
            {
                rt_gi_probes[probe_index].position = pp.position;
                rt_gi_probes[probe_index].normal   = pp.normal;
            }
        }
    }

    // A long average hides ray noise, but it also hides a lamp being switched. A real change moves most
    // directions the same way while noise cancels across the tile, so only the former ends the long average.
    // A cabin rides with the camera and keeps an equally long average, so it needs the same check.
    bool ride_lock = locked_prev_idx != rt_gi_probe_invalid && !exact_lock && !leaf && follows_camera;
    float2 prev_memory = 0.0f;
    gs_level[cell_idx] = 0.0f;
    if (exact_lock || ride_lock)
    {
        uint2 prev_px      = rt_gi_probe_atlas_origin(locked_prev_idx, atlas_probes_x) + local_id.xy;
        prev_memory        = max(tex3[prev_px].ba, 0.0f);
        gs_level[cell_idx] = float2(luminance(max(tex4[prev_px].rgb, 0.0f)), prev_memory.y);
    }
    GroupMemoryBarrierWithGroupSync();
    if (cell_idx == 0u)
    {
        float2 level  = 0.0f;
        float  spread = 0.0f;
        float  votes  = 0.0f;
        [loop]
        for (uint i = 0u; i < 64u; ++i)
        {
            float difference = gs_level[i].y - gs_level[i].x;
            level  += gs_level[i];
            spread += abs(difference);
            votes  += sign(difference);
        }
        float change     = level.y - level.x;
        float relative   = abs(change) / max(max(level.x, level.y), 1e-6f);
        float coherence  = abs(change) / max(spread, 1e-6f);
        float agreement  = votes * sign(change) / 64.0f;
        gs_light_changed = (exact_lock || ride_lock) ? smoothstep(0.08f, 0.20f, relative) * smoothstep(0.40f, 0.70f, coherence) * smoothstep(0.10f, 0.35f, agreement) : 0.0f;
        gs_tile_level    = level.x / 64.0f;
    }
    GroupMemoryBarrierWithGroupSync();
    float light_changed = gs_light_changed;

    // A locked probe has the same anchor and basis, so its entire directional tile
    // can be reused. Stagger refreshes over three frames to visit all eight ray
    // phases. Always trace cache feedback, new surfaces and moving probes.
    uint frame         = buffer_frame.frame;
    // Rotate the refresh within each eight-frame cycle so cache updates
    // sample different subcells without clustering at the cycle boundary.
    uint feedback_frame = (frame & ~7u) | ((frame + (frame >> 3u) + (frame >> 5u)) & 7u);
    uint feedback_slot = (pcg_hash(probe.screen_packed) + feedback_frame) & 31u;
    bool settled = light_changed < 0.5f && prev_memory.x >= rt_gi_settled_samples;
    if (exact_lock && settled && (feedback_slot & 7u) != 0u && (sub_tile.x + sub_tile.y + frame) % 3u != 0u)
    {
        uint2 prev_origin = rt_gi_probe_atlas_origin(locked_prev_idx, atlas_probes_x);
        float4 history    = tex4[prev_origin + local_id.xy];
        if (history.a > 0.0f && all(isfinite(history)))
        {
            tex_uav[atlas_px] = history;
            tex_uav2[atlas_px] = float4(tex3[prev_origin + local_id.xy].rg, prev_memory);
            return;
        }
    }

    // tangent-space cosine-weighted concentric hemisphere: all 64 cells live in the upper hemisphere
    // (zero wasted lower-hemisphere threads, zero horizon cutoff on vertical colored walls, exact E/PI unbiasedness)
    float3 basis_t, basis_b;
    rt_gi_build_basis(probe.normal, basis_t, basis_b);

    uint seed = (probe_px.x * 1973u + probe_px.y * 9277u + cell_idx * 26699u + buffer_frame.frame * 65521u) | 1u;

    // Cover all eight subcells per direction before changing the sample within
    // each stratum. Neighboring probes use complementary phases.
    uint tile_phase = (probe_index < uniform_count)
        ? ((probe_tile.x & 1u) + ((probe_tile.y & 1u) << 1u))
        : ((sub_tile.x & 1u) + ((sub_tile.y & 1u) << 1u));
    uint cell_phase = (local_id.x & 1u) + ((local_id.y & 1u) << 1u);
    uint phase8     = (buffer_frame.frame + tile_phase + cell_phase) & 7u;

    float3 to_cam      = normalize(get_camera_position() - probe.position);
    float  origin_bias = max(0.015f, max(cam_dist * 0.004f, rt_lod_offset(cam_dist) * 1.5f));
    float3 ray_origin  = probe.position + probe.normal * origin_bias + to_cam * (origin_bias * 0.5f);
    // Each ray samples one path. The probe integrates directions separately,
    // so the material footprint follows a camera pixel along that path.
    float pixel_angle = 2.0f * tan(buffer_frame.camera_fov * 0.5f) / active_res.y;
    float2 cone = float2(cam_dist * pixel_angle, pixel_angle);

    // Advance the R2 sequence once per cycle inside the 2x4 stratum.
    uint   scramble    = pcg_hash(probe.screen_packed ^ (cell_idx * 0x9e3779b9u));
    float2 jitter      = rt_gi_r2(scramble + (buffer_frame.frame >> 3u));
    // The second half of the cycle flips the column and shifts the row by two.
    uint2 stratum_id   = uint2((phase8 ^ (phase8 >> 2u)) & 1u, (phase8 & 3u) ^ ((phase8 >> 1u) & 2u));
    float2 stratum     = (float2(stratum_id) + 0.5f) * float2(0.5f, 0.25f);
    float2 ray_seed_px = float2(probe_px) + float2(local_id.xy) * float2(13.0f, 29.0f);

    // A small panel shares its directional cell with a much darker background.
    // Decide the budget from the previous frame only. Refining on a current
    // bright hit would bias the integral because misses would keep full weight.
    uint sample_count = 1u;
    if (reproj_valid)
    {
        uint hint = locked_prev_idx;
        if (hint == rt_gi_probe_invalid)
        {
            uint2 tile = min(uint2(max(prev_px_unjit, 0.0f)) / rt_gi_tile_size, uint2(grid_w, grid_h) - 1u);
            hint = tile.y * grid_w + tile.x;
        }
        uint2 origin = rt_gi_probe_atlas_origin(hint, atlas_probes_x);
        float fraction = tex3[origin + local_id.xy].g;
        if (fraction > 0.02f && fraction < 0.98f)
            sample_count = 4u;
    }
    gi_receiver_rides = radiance_cache_receiver_rides(probe_px, probe.position, render_uv_to_screen_uv(curr_px_center / full_res));
    float sun_luma = 0.0f;
    float lamp_size = 0.0f;
    float4 sample_ray = 0.0f;
    float2 coverage = 0.0f;
    float paper_white = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
    [loop]
    for (uint i = 0u; i < sample_count; ++i)
    {
        // Offset within the stratum as well as between quadrants, otherwise
        // the four rays repeat the same eight directions over a full cycle.
        float2 offset = float2(i & 1u, i >> 1u) * 0.5f;
        float2 sub_uv = stratum + (frac(jitter + offset) - 0.5f) * float2(0.5f, 0.25f);
        float2 uv01   = (float2(local_id.xy) + frac(sub_uv + offset)) / float(rt_gi_oct_res);
        float3 dir    = rt_gi_hemi_decode(uv01, basis_t, basis_b, probe.normal);
        float ray_sun;
        float ray_lamp;
        float2 ray_coverage;
        sample_ray += rt_gi_trace_single_ray(ray_origin, dir, cone, ray_seed_px, light_count, mip_count, paper_white,
            i == 0u ? feedback_slot : 1u, seed, ray_coverage, ray_sun, ray_lamp);
        lamp_size = max(lamp_size, ray_lamp);
        sun_luma += ray_sun;
        coverage += ray_coverage;
    }
    sample_ray /= float(sample_count);
    coverage /= float(sample_count);
    sun_luma /= float(sample_count);
    bool emitter_hit = coverage.y > 0.0f;
    float lamp_trust = smoothstep(0.0006f, 0.003f, lamp_size);
    float3 final_rad  = sample_ray.rgb;
    float  final_dist = sample_ray.a;

    // lumen-style probe-space temporal filter (TemporalFilterProbes):
    // uses exact locked match for stationary uniform & adaptive probes, and unbiased 2x2 uniform reprojection in motion
    float prev_wsum = 0.0f;
    float samples   = 1.0f;
    float fast_luma = -1.0f;
    if (reproj_valid)
    {
        float2 atlas_res;
        tex4.GetDimensions(atlas_res.x, atlas_res.y);
        float2 inv_atlas_res = rcp(atlas_res);

        float2 cell_uv01 = (float2(local_id.xy) + 0.5f) / float(rt_gi_oct_res);
        float3 cell_dir  = rt_gi_hemi_decode(cell_uv01, basis_t, basis_b, probe.normal);

        float3 prev_rad_sum    = 0.0f;
        float  prev_dist_sum   = 0.0f;
        float2 prev_coverage_sum = 0.0f;
        bool   stable_receiver = false;

        if (locked_prev_idx != rt_gi_probe_invalid)
        {
            uint2  p_origin = rt_gi_probe_atlas_origin(locked_prev_idx, atlas_probes_x);
            float4 prev_s;
            float2 prev_coverage;
            RtGiProbe pp = rt_gi_probes_prev[locked_prev_idx];
            float ndot = dot(probe.normal, pp.normal);
            if (exact_lock || (ndot >= 0.995f && rt_gi_same_basis(probe.normal, pp.normal)))
            {
                prev_s = tex4[p_origin + local_id.xy];
                prev_coverage = tex3[p_origin + local_id.xy].rg;
            }
            else
            {
                float3 pt_vec, pb_vec;
                rt_gi_build_basis(pp.normal, pt_vec, pb_vec);
                float3 local_d = float3(dot(cell_dir, pt_vec), dot(cell_dir, pb_vec), max(dot(cell_dir, pp.normal), 0.0f));
                float  len_l   = length(local_d);
                local_d        = len_l > 1e-4f ? (local_d / len_l) : float3(0.0f, 0.0f, 1.0f);
                float2 p_uv01  = rt_gi_hemi_encode_local(local_d);
                float2 p_lpx   = clamp(p_uv01 * float(rt_gi_oct_res), 0.5f, float(rt_gi_oct_res) - 0.5f);
                float2 prev_uv = (float2(p_origin) + p_lpx) * inv_atlas_res;
                prev_s = tex4.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), prev_uv, 0.0f);
                prev_coverage = tex3.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), prev_uv, 0.0f).rg;
            }
            float prev_d = abs(prev_s.a);
            if (prev_d > 0.0f && !any(isnan(prev_s)) && !any(isinf(prev_s)))
            {
                prev_rad_sum    = max(prev_s.rgb, 0.0f);
                prev_dist_sum   = prev_d;
                prev_coverage_sum = prev_coverage;
                prev_wsum       = 1.0f;
                stable_receiver = exact_lock || (follows_camera && pp.screen_packed == probe.screen_packed);
            }
        }
        else
        {
            // Preserve row-major bilinear accumulation and per-direction occlusion.
            [unroll]
            for (uint i = 0u; i < 4u; ++i)
            {
                RtGiHistoryTap tap = gs_history_taps[i];
                if (tap.weight <= 1e-3f)
                    continue;

                float4 prev_s;
                float2 prev_coverage;
                if (tap.aligned != 0u)
                {
                    prev_s = tex4[tap.origin + local_id.xy];
                    prev_coverage = tex3[tap.origin + local_id.xy].rg;
                }
                else
                {
                    float3 local_d = float3(dot(cell_dir, tap.tangent), dot(cell_dir, tap.bitangent), max(dot(cell_dir, tap.normal), 0.0f));
                    float  len_l   = length(local_d);
                    local_d        = len_l > 1e-4f ? (local_d / len_l) : float3(0.0f, 0.0f, 1.0f);
                    float2 p_uv01  = rt_gi_hemi_encode_local(local_d);
                    float2 p_lpx   = clamp(p_uv01 * float(rt_gi_oct_res), 0.5f, float(rt_gi_oct_res) - 0.5f);
                    float2 prev_uv = (float2(tap.origin) + p_lpx) * inv_atlas_res;
                    prev_s = tex4.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), prev_uv, 0.0f);
                    prev_coverage = tex3.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), prev_uv, 0.0f).rg;
                }

                float prev_d = abs(prev_s.a);
                if (prev_d <= 0.0f || any(isnan(prev_s)) || any(isinf(prev_s)))
                    continue;

                // softly downweight previous taps whose occluder distance disagrees sharply with this frame's ray hit
                // (avoids hard-discarding all 4 bilinear neighbors on a silhouette edge while still preventing shadow bleed)
                float tap_min_d  = min(final_dist, prev_d);
                float tap_max_d  = max(max(final_dist, prev_d), 1e-3f);
                float tap_d_jump = abs(final_dist - prev_d) / tap_max_d;
                float w_occ_tap  = (tap_min_d < 6.0f) ? lerp(1.0f, leaf ? 0.8f : 0.25f, smoothstep(0.45f, 0.80f, tap_d_jump)) : 1.0f;

                float w = tap.weight * w_occ_tap;
                if (w > 1e-3f)
                {
                    prev_rad_sum  += max(prev_s.rgb, 0.0f) * w;
                    prev_dist_sum += prev_d * w;
                    prev_coverage_sum += prev_coverage * w;
                    prev_wsum     += w;
                }
            }
        }

        if (prev_wsum > 1e-3f)
        {
            float3 prev_rad       = prev_rad_sum / prev_wsum;
            float  prev_dist      = prev_dist_sum / prev_wsum;
            float  min_d          = min(final_dist, prev_dist);
            float  max_d          = max(max(final_dist, prev_dist), 1e-3f);
            float  d_jump         = abs(final_dist - prev_dist) / max_d;
            // Rays in one cell can alternate between a nearby panel and the
            // sky through a window even when the receiver is unchanged.
            bool   steady_receiver  = stable_receiver || tracked_motion;
            bool   occluder_cleared = !leaf && !steady_receiver && prev_dist < 4.0f && final_dist > max(prev_dist * 3.0f, 6.0f);
            // A parked probe averages more samples the longer it stays, so it settles quickly after
            // a stop and then keeps getting steadier. Later samples count for more, because the first
            // ones were limited against a history that did not know the lamps yet.
            // A receiver riding with the camera traces every frame, so it needs a
            // longer history to average as many rays as a parked one.
            float  moving_weight  = stable_receiver ? 0.96f : (tracked_motion ? 0.93f : 0.86f);
            float  parked         = lerp(prev_memory.x, min(prev_memory.x, 6.0f), light_changed);
            float  history_weight = exact_lock ? 1.0f - max(3.0f / (parked + 3.0f), rcp(rt_gi_max_samples)) : (lerp(moving_weight, min(moving_weight, 0.65f), light_changed) * saturate(prev_wsum * 2.0f));
            if (emitter_hit)
            {
                // The limit is for a lone hit. Once the direction has seen the lamp repeatedly its share of
                // the cell is known, and holding it down would leave each probe stuck at its own low level.
                float  known = saturate(prev_coverage_sum.y / prev_wsum * 12.0f);
                float3 large = lerp(radiance_limit_emitter(final_rad, prev_rad), radiance_cache_compress(final_rad, 12.0f, 8.0f), known);
                float3 small = radiance_cache_compress(final_rad, luminance(prev_rad) + paper_white * 0.15f, paper_white * 0.15f);
                final_rad    = lerp(small, large, lamp_trust);
            }
            else if (!occluder_cleared)
            {
                // soft-compress single-frame stray sky and reflected spikes relative to converged history in exposure-aware units
                // so indoor probes peeking through narrow gaps do not pop into glowing clouds
                float prev_luma   = luminance(prev_rad);
                float spike_cap   = steady_receiver
                    ? max(prev_luma * 2.2f + paper_white * 0.15f, paper_white * 0.25f)
                    : max(prev_luma * 3.0f + paper_white * 0.25f, paper_white * 0.40f);
                // Measured against its own noisy history a direction trims every bright ray and the whole surface
                // sinks after a stop. Use the level of the tile, and allow more as each ray counts for less.
                if (exact_lock)
                    spike_cap = max(spike_cap, max(prev_luma, gs_tile_level) * (1.0f + 0.12f / max(1.0f - history_weight, 0.02f)));
                spike_cap        *= 1.0f + 3.0f * (ride_lock ? light_changed : 0.0f);
                final_rad         = rt_gi_compress_radiance(max(final_rad, 0.0f), max(spike_cap, sun_luma), spike_cap);
            }
            // On unlocked probes, aggressively drop stale history when a near dynamic occluder arrives or departs
            // so moving vehicles never leave dark GI trails behind them on static asphalt.
            // A thin emitter entering a directional cell is not a new receiver.
            // Keep its history so a single sample cannot dominate during a pan.
            // Inside a moving cabin one direction alternates between trim and window
            // every frame. That is sampling noise, not an arriving occluder.
            // A direction that saw a lamp keeps its history too. Dropping it only on the rays that miss
            // erases the lamp's light, so surfaces near a small emitter darkened with every camera move.
            bool saw_emitter = prev_coverage_sum.y > 0.004f * prev_wsum;
            if (!leaf && !steady_receiver && !emitter_hit && !saw_emitter && min_d < 5.0f && d_jump > 0.55f)
            {
                float drop_floor = (min_d < 4.0f && d_jump > 0.75f) ? 0.10f : 0.45f;
                history_weight  *= lerp(1.0f, drop_floor, smoothstep(0.55f, 0.85f, d_jump));
            }
            // keep hit-distance filtering uniform (not radiance-weighted) so a single bright sky ray cannot
            // hijack final_dist to 100m and isolate the probe from its spatial neighbors in rt_gi_probe_filter
            float ray_luma = luminance(final_rad);
            fast_luma  = (exact_lock || ride_lock) ? lerp(ray_luma, prev_memory.y, 0.75f) : -1.0f;
            samples    = exact_lock ? min(parked + 1.0f, rt_gi_max_samples * 3.0f) : 3.0f * history_weight / max(1.0f - history_weight, 1e-3f);
            final_rad  = lerp(final_rad, prev_rad, history_weight);
            final_dist = lerp(final_dist, prev_dist, history_weight);
            coverage   = lerp(coverage, prev_coverage_sum / prev_wsum, history_weight);
        }
    }

    // New probes and disocclusions both lack a prior directional sample.
    if (prev_wsum <= 1e-3f)
    {
        if (emitter_hit)
            final_rad = lerp(radiance_cache_compress(final_rad, paper_white * 0.15f, paper_white * 0.15f), radiance_limit_emitter(final_rad, 0.0f), lamp_trust);
        else if (reproj_valid)
        {
            // freshly allocated / disoccluded probe with zero temporal history: bound raw 1-ray spikes on frame 0
            // so thin-geometry adaptive probes popping under TAA jitter never inject 40x single-ray blobs
            final_rad         = rt_gi_compress_radiance(max(final_rad, 0.0f), max(sun_luma, min(4.0f, paper_white * 5.0f)), min(8.0f, paper_white * 8.0f));
        }
    }

    tex_uav[atlas_px] = validate_output(float4(final_rad, final_dist));
    tex_uav2[atlas_px] = float4(saturate(coverage), samples, fast_luma >= 0.0f ? fast_luma : luminance(final_rad));
}
