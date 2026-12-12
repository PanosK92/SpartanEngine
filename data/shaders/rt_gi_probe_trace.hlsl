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

// tex     = skysphere
// tex2    = rt_gi_probe_radiance_prev (previous frame probe radiance atlas for lumen-style probe-space temporal filtering)
// tex6    = cloud_shadow (expected by common_ray_surface.hlsl -> ray_trace_shadow)
// tex_uav = rt_gi_probe_radiance (rgb = radiance, a = hit distance)

static const uint k_cache_feedback_divisor = 4u;

float4 rt_gi_trace_single_ray(
    float3    ray_origin,
    float3    dir,
    float     origin_bias,
    float2    ray_seed_px,
    uint      light_count,
    float     mip_count,
    uint      probe_index,
    uint2     local_id,
    inout uint seed)
{
    // hardware rt inline ray query against tlas (100% view-independent: zero screen-edge pops, zero specular leakage)
    RayDesc ray;
    ray.Origin    = ray_origin;
    ray.Direction = dir;
    ray.TMin      = 0.01f;
    ray.TMax      = rt_gi_max_trace_dist;

    // wide diffuse ray cone keeps texture lookups at coarse mips for cache efficiency
    float2 cone    = float2(origin_bias, 0.25f);
    RaySurface hit = ray_surface_trace(ray, cone);

    // if a probe on a thin panel or coarse LOD started slightly inside its own mesh and immediately hit a backface,
    // step past that backface once so the probe does not turn pitch black from self-trapping
    if (hit.hit && !hit.front_face && hit.hit_distance < 0.20f)
    {
        ray.Origin = hit.position + dir * 0.02f;
        ray.TMin   = 0.005f;
        ray.TMax   = max(rt_gi_max_trace_dist - hit.hit_distance, 1.0f);
        hit        = ray_surface_trace(ray, cone);
    }

    float3 radiance = 0.0f;
    float  hit_dist = rt_gi_max_trace_dist;

    if (!hit.hit)
    {
        // sky miss: sample prefiltered skysphere mip matching cell solid angle
        float sky_mip = clamp(mip_count * 0.40f, 0.0f, max(mip_count - 1.0f, 0.0f));
        radiance      = tex.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(dir), sky_mip).rgb;
    }
    else
    {
        hit_dist = hit.hit_distance;

        bool has_emission = any(hit.emission > 1e-4f);

        // far-field converged radiance cache shortcut avoids extra shadow rays on distant hits
        const bool feedback_probe = !has_emission && ((probe_index + buffer_frame.frame) % 8u) == 0u;
        float  cache_conf    = 0.0f;
        float  cache_open    = 0.0f;
        float3 cache_direct  = 0.0f;
        float3 cache_bounced = 0.0f;
        // Near hits only use this unfiltered sample for cache feedback.
        [branch]
        if (hit_dist > 10.0f || feedback_probe)
            cache_bounced = radiance_cache_lookup(hit.position, hit.normal, 0.0f, cache_conf, cache_open, cache_direct);

        bool cache_direct_trusted = any(cache_direct > 0.0f) || (light_count == 0u);
        if (cache_conf >= 0.75f && hit_dist > 10.0f && cache_direct_trusted)
        {
            float3 hit_diffuse = hit.albedo * (1.0f - hit.metallic);
            radiance           = hit.emission + hit_diffuse * (cache_direct + cache_bounced);
        }
        else
        {
            // Wavefront-coherent 1/8 probe stride avoids per-lane SIMD divergence inside the 8x8 workgroup
            // while preserving the exact same off-screen radiance-cache bootstrap rate across frames.
            const bool bootstrap_cache = feedback_probe && cache_conf < 0.25f;
            if (bootstrap_cache)
            {
                float3 hit_diffuse   = hit.albedo * (1.0f - hit.metallic);
                float3 direct_at_hit = any(hit_diffuse > 0.0f) ? ray_direct_light_diffuse(hit.position, hit.normal, ray_seed_px, light_count) : 0.0f;
                float3 open_sky      = ray_sky_ambient(tex, mip_count, hit.normal);
                float  cache_weight  = saturate(cache_conf * 4.0f);
                if (cache_weight < 1.0f)
                {
                    float sky_vis = cache_conf > 0.05f ? cache_open : ray_trace_sky_visibility(hit.position, hit.normal, hit.normal);
                    open_sky     *= sky_vis;
                }
                radiance = hit.emission + hit_diffuse * (direct_at_hit + lerp(open_sky, cache_bounced, cache_weight));

                float2 xi = float2(rt_gi_hash_float(seed), rt_gi_hash_float(seed));
                float3 t_vec, b_vec;
                rt_gi_build_basis(hit.normal, t_vec, b_vec);
                float  rad_b      = sqrt(xi.x);
                float  phi_b      = xi.y * PI2;
                float3 bounce_dir = normalize(t_vec * (rad_b * cos(phi_b)) + b_vec * (rad_b * sin(phi_b)) + hit.normal * sqrt(max(0.0f, 1.0f - xi.x)));

                RayDesc bounce_ray;
                bounce_ray.Origin    = hit.position + hit.normal * 0.02f;
                bounce_ray.Direction = bounce_dir;
                bounce_ray.TMin      = 0.01f;
                bounce_ray.TMax      = 40.0f;

                RaySurface far_end  = ray_surface_trace(bounce_ray, float2(0.02f, 0.5f));
                float3     incoming = 0.0f;
                if (!far_end.hit)
                {
                    incoming = tex.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(bounce_dir), mip_count * 0.55f).rgb;
                }
                else
                {
                    incoming = ray_surface_shade_secondary_gi(far_end, -bounce_dir, tex, mip_count, ray_seed_px + float2(31.0f, 47.0f), light_count);
                }
                float  bc_pw   = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
                incoming = rt_gi_compress_radiance(max(incoming, 0.0f), min(3.0f, bc_pw * 12.0f), min(6.0f, bc_pw * 24.0f));
                radiance_cache_update(hit.position, hit.normal, 0.0f, incoming, far_end.hit ? 0.0f : 1.0f, direct_at_hit);
            }
            else
            {
                radiance = ray_surface_shade_secondary_gi(hit, -dir, tex, mip_count, ray_seed_px, light_count);
            }
        }

        // compress tiny-filament emissives tightly while preserving full physical energy for sunlit exterior windows and diffuse bounces
        float paper_white = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
        float em_knee     = min(10.0f, paper_white * 6.0f);
        float em_shoulder = min(20.0f, paper_white * 10.0f);
        float rg_knee     = min(8.0f,  paper_white * 20.0f);
        float rg_shoulder = min(16.0f, paper_white * 40.0f);
        radiance = has_emission
            ? rt_gi_compress_radiance(max(radiance, 0.0f), em_knee, em_shoulder)
            : rt_gi_compress_radiance(max(radiance, 0.0f), rg_knee, rg_shoulder);
    }

    // also bound extreme unoccluded sun-disc sky-miss spikes without dimming normal daylight entering windows
    if (!hit.hit)
    {
        float paper_white = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
        float sky_knee    = min(8.0f,  paper_white * 32.0f);
        float sky_sh      = min(16.0f, paper_white * 64.0f);
        radiance          = rt_gi_compress_radiance(max(radiance, 0.0f), sky_knee, sky_sh);
    }

    return float4(radiance, hit_dist);
}

groupshared uint gs_prev_match_packed;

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
    uint2 atlas_px    = rt_gi_probe_atlas_origin(probe_index, atlas_probes_x) + local_id.xy;

    if (probe_index >= active_probes)
    {
        tex_uav[atlas_px] = 0.0f;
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
        return;
    }

    // ensure geometry_infos is referenced in pipeline layout
    if (geometry_infos[0].vertex_offset == 0xFFFFFFFFu)
    {
        tex_uav[atlas_px] = 0.0f;
        return;
    }

    uint2  probe_px    = rt_gi_unpack_pixel(probe.screen_packed);
    uint2  probe_tile  = probe_px / rt_gi_tile_size;
    uint2  sub_tile    = probe_px / rt_gi_adaptive_size;
    uint   cell_idx    = local_id.y * 8u + local_id.x;
    float  cam_dist    = length(probe.position - get_camera_position());
    bool   prev_valid  = pass_bool(pass_rt_gi::prev_frame_valid);
    bool   res_match   = abs(buffer_frame.resolution_scale - buffer_frame.resolution_scale_previous) < 1e-3f;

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
    float2 vel_ndc         = get_velocity_uv(probe_px);
    float  obj_vel_px      = length(vel_ndc * float2(0.5f, -0.5f) * active_res);
    float  probe_dyn_blend = 0.0f;
    float  expected_prev_z = linearize_depth(probe.depth);

    if (prev_valid && res_match)
    {
        float2 curr_screen_uv = render_uv_to_screen_uv(curr_px_center / full_res);
        float4 prev_clip      = mul(float4(probe.position, 1.0f), get_view_projection_previous());
        if (prev_clip.w > 1e-4f)
        {
            float3 prev_ndc        = prev_clip.xyz / prev_clip.w;
            float2 prev_cam_uv     = prev_ndc.xy * float2(0.5f, -0.5f) + 0.5f;
            float2 vel_matrix      = prev_cam_uv - curr_screen_uv;
            float2 vel_buffer      = (buffer_frame.taa_jitter_previous - buffer_frame.taa_jitter_current - vel_ndc) * float2(0.5f, -0.5f);
            float  vel_disagree_px = length((vel_buffer - vel_matrix) * active_res);
            probe_dyn_blend        = smoothstep(0.6f, 1.8f, vel_disagree_px);

            float2 prev_uv = curr_screen_uv + lerp(vel_matrix, vel_buffer, probe_dyn_blend);
            if (all(prev_uv >= 0.0f) && all(prev_uv <= 1.0f))
            {
                float2 jitter_delta_px = (buffer_frame.taa_jitter_previous - buffer_frame.taa_jitter_current) * float2(0.5f, -0.5f) * active_res;
                prev_px_unjit          = prev_uv * active_res - jitter_delta_px;
                float object_prev_z    = abs(tex_velocity[probe_px].w);
                expected_prev_z        = (probe_dyn_blend > 0.5f && object_prev_z > 0.0f && object_prev_z < FLT_MAX_16U)
                    ? object_prev_z
                    : linearize_depth(saturate(prev_ndc.z));
                reproj_valid           = true;
            }
        }
    }

    // locate exact previous-frame probe match: O(1) for uniform probes, parallel 64-thread scan for sparse adaptive probes
    uint locked_prev_idx = rt_gi_probe_invalid;
    bool is_stationary   = reproj_valid && length(prev_px_unjit - curr_px_center) < 0.50f && obj_vel_px < 0.35f;

    if (probe_index < uniform_count)
    {
        if (is_stationary)
        {
            RtGiProbe pp = rt_gi_probes_prev[probe_index];
            if (rt_gi_probe_is_valid(pp))
            {
                float  ndot      = dot(probe.normal, pp.normal);
                float3 diff      = probe.position - pp.position;
                float  plane_err = max(abs(dot(diff, probe.normal)), abs(dot(diff, pp.normal)));
                if (ndot >= 0.88f && plane_err <= plane_tol && length(diff) <= dist_tol)
                {
                    locked_prev_idx = probe_index;
                }
            }
        }
    }
    else if (reproj_valid)
    {
        if (cell_idx == 0u)
        {
            gs_prev_match_packed = 0xFFFFFFFFu;
        }
        GroupMemoryBarrierWithGroupSync();

        uint scan_limit = max_adaptive;
        for (uint s = cell_idx; s < scan_limit; s += 64u)
        {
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

    // lock stationary probe position & normal to previous frame ONLY when matched to the exact same probe pixel
    // so rays trace from a bit-exact constant world anchor without ever drifting onto a neighboring adaptive probe
    bool exact_lock = false;
    if (locked_prev_idx != rt_gi_probe_invalid && is_stationary)
    {
        RtGiProbe pp = rt_gi_probes_prev[locked_prev_idx];
        float2 pp_center = float2(rt_gi_unpack_pixel(pp.screen_packed)) + 0.5f;
        if (probe_index < uniform_count || length(pp_center - curr_px_center) < 1.5f)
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

    // tangent-space cosine-weighted concentric hemisphere: all 64 cells live in the upper hemisphere
    // (zero wasted lower-hemisphere threads, zero horizon cutoff on vertical colored walls, exact E/PI unbiasedness)
    float3 basis_t, basis_b;
    rt_gi_build_basis(probe.normal, basis_t, basis_b);

    uint seed = (probe_px.x * 1973u + probe_px.y * 9277u + cell_idx * 26699u + buffer_frame.frame * 65521u) | 1u;

    // exact 4-frame periodic stratified 2x4 sub-grid inside each of the 64 hemisphere cells (512 exact directions)
    // with 2x2 complementary tile phasing so every 2x2 probe block covers all 4 phases in a single frame
    // and low-frequency temporal random-walk boiling is mathematically zero
    static const float2 k_stratified_sub[4][2] =
    {
        { float2(0.25f, 0.125f), float2(0.75f, 0.625f) },
        { float2(0.75f, 0.375f), float2(0.25f, 0.875f) },
        { float2(0.25f, 0.625f), float2(0.75f, 0.125f) },
        { float2(0.75f, 0.875f), float2(0.25f, 0.375f) }
    };
    uint tile_phase = (probe_index < uniform_count)
        ? ((probe_tile.x & 1u) + ((probe_tile.y & 1u) << 1u))
        : ((sub_tile.x & 1u) + ((sub_tile.y & 1u) << 1u));
    uint cell_phase = (local_id.x & 1u) + ((local_id.y & 1u) << 1u);
    uint phase8     = (buffer_frame.frame + tile_phase + cell_phase) & 7u;

    float3 to_cam      = normalize(get_camera_position() - probe.position);
    float  origin_bias = max(0.015f, max(cam_dist * 0.004f, rt_lod_shadow_offset(cam_dist) * 1.5f));
    float3 ray_origin  = probe.position + probe.normal * origin_bias + to_cam * (origin_bias * 0.5f);

    // deterministic 1 stratified ray/cell (64 rays/probe; 2x2 complementary tile phasing covers all 4 phases per
    // 2x2 neighborhood every frame, followed by probe temporal + 3-pass spatial + screen temporal + 3-pass a-trous)
    uint ray_count = 1u;

    // trace stratified sub-rays per cell; track average hit distance for smooth parallax filtering
    float3 rad_accum  = 0.0f;
    float  dist_accum = 0.0f;

    [loop]
    for (uint sub = 0u; sub < ray_count; sub++)
    {
        uint   slot   = (phase8 + sub * 4u) & 7u;
        uint   p_idx  = slot & 3u;
        uint   s_idx  = slot >> 2u;
        float2 sub_uv = k_stratified_sub[p_idx][s_idx];
        float2 uv01   = (float2(local_id.xy) + sub_uv) / float(rt_gi_oct_res);
        float3 dir    = rt_gi_hemi_decode(uv01, basis_t, basis_b, probe.normal);

        float2 ray_seed_px = float2(probe_px) + float2(local_id.xy) * float2(13.0f, 29.0f) + float2(float(sub) * 7.0f, float(sub) * 19.0f);
        float4 res = rt_gi_trace_single_ray(
            ray_origin, dir, origin_bias, ray_seed_px, light_count, mip_count, probe_index, local_id.xy, seed
        );

        rad_accum  += res.rgb;
        dist_accum += abs(res.a);
    }

    float3 final_rad  = rad_accum / float(ray_count);
    float  final_dist = dist_accum / float(ray_count);

    // lumen-style probe-space temporal filter (TemporalFilterProbes):
    // uses exact locked match for stationary uniform & adaptive probes, and unbiased 2x2 uniform reprojection in motion
    if (reproj_valid)
    {
        float2 atlas_res;
        tex2.GetDimensions(atlas_res.x, atlas_res.y);
        float2 inv_atlas_res = rcp(atlas_res);

        float2 cell_uv01 = (float2(local_id.xy) + 0.5f) / float(rt_gi_oct_res);
        float3 cell_dir  = rt_gi_hemi_decode(cell_uv01, basis_t, basis_b, probe.normal);

        float3 prev_rad_sum  = 0.0f;
        float  prev_dist_sum = 0.0f;
        float  prev_wsum     = 0.0f;
        bool   used_lock     = false;

        if (locked_prev_idx != rt_gi_probe_invalid)
        {
            uint2  p_origin = rt_gi_probe_atlas_origin(locked_prev_idx, atlas_probes_x);
            float4 prev_s;
            RtGiProbe pp = rt_gi_probes_prev[locked_prev_idx];
            float ndot = dot(probe.normal, pp.normal);
            if (exact_lock || ndot >= 0.995f)
            {
                prev_s = tex2[p_origin + local_id.xy];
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
                prev_s         = tex2.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), (float2(p_origin) + p_lpx) * inv_atlas_res, 0.0f);
            }
            float prev_d = abs(prev_s.a);
            if (prev_d > 0.0f && !any(isnan(prev_s)) && !any(isinf(prev_s)))
            {
                prev_rad_sum  = max(prev_s.rgb, 0.0f);
                prev_dist_sum = prev_d;
                prev_wsum     = 1.0f;
                used_lock     = exact_lock;
            }
        }
        else
        {
            // moving camera: gather enclosing 2x2 previous-frame uniform probes with exact unbiased grid coordinates
            // uniform tile (tx, ty) has its probe pixel center at (tx * tile_size + tile_size/2 + 0.5)
            float2 prev_grid = (prev_px_unjit - float(rt_gi_tile_size / 2u) - 0.5f) / float(rt_gi_tile_size);
            int2   base_pt   = int2(floor(prev_grid));
            float2 frac_pt   = saturate(prev_grid - float2(base_pt));

            [unroll]
            for (int dy = 0; dy <= 1; dy++)
            {
                [unroll]
                for (int dx = 0; dx <= 1; dx++)
                {
                    int2 pt = base_pt + int2(dx, dy);
                    if (pt.x < 0 || pt.y < 0 || pt.x >= int(grid_w) || pt.y >= int(grid_h))
                        continue;

                    uint      p_idx = uint(pt.y) * grid_w + uint(pt.x);
                    RtGiProbe pp    = rt_gi_probes_prev[p_idx];
                    if (!rt_gi_probe_is_valid(pp))
                        continue;

                    float ndot = dot(probe.normal, pp.normal);
                    if (ndot < (probe_dyn_blend > 0.5f ? 0.92f : 0.85f))
                        continue;

                    float w_geom = 1.0f;
                    if (probe_dyn_blend > 0.5f)
                    {
                        float pz      = linearize_depth(pp.depth);
                        float rel_err = abs(expected_prev_z - pz) / max(expected_prev_z, 0.1f);
                        if (rel_err > 0.035f)
                            continue;
                        w_geom = (1.0f - smoothstep(0.01f, 0.035f, rel_err)) * pow(saturate(ndot), 12.0f);
                    }
                    else
                    {
                        float3 diff      = probe.position - pp.position;
                        float  dist      = length(diff);
                        float  plane_err = max(abs(dot(diff, probe.normal)), abs(dot(diff, pp.normal)));
                        if (plane_err > plane_tol || dist > dist_tol)
                            continue;
                        w_geom = exp2(-plane_err * rcp(plane_tol)) * exp2(-dist * rcp(dist_tol)) * pow(saturate(ndot), 8.0f);
                    }

                    uint2  p_origin = rt_gi_probe_atlas_origin(p_idx, atlas_probes_x);
                    float4 prev_s;
                    if (ndot >= 0.995f)
                    {
                        prev_s = tex2[p_origin + local_id.xy];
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
                        prev_s         = tex2.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), (float2(p_origin) + p_lpx) * inv_atlas_res, 0.0f);
                    }

                    float prev_d = abs(prev_s.a);
                    if (prev_d <= 0.0f || any(isnan(prev_s)) || any(isinf(prev_s)))
                        continue;

                    // softly downweight previous taps whose occluder distance disagrees sharply with this frame's ray hit
                    // (avoids hard-discarding all 4 bilinear neighbors on a silhouette edge while still preventing shadow bleed)
                    float tap_min_d  = min(final_dist, prev_d);
                    float tap_max_d  = max(max(final_dist, prev_d), 1e-3f);
                    float tap_d_jump = abs(final_dist - prev_d) / tap_max_d;
                    float w_occ_tap  = (tap_min_d < 6.0f) ? lerp(1.0f, 0.25f, smoothstep(0.45f, 0.80f, tap_d_jump)) : 1.0f;

                    float w_bi = (dx == 0 ? (1.0f - frac_pt.x) : frac_pt.x) * (dy == 0 ? (1.0f - frac_pt.y) : frac_pt.y);
                    float w    = w_bi * w_geom * w_occ_tap;
                    if (w > 1e-3f)
                    {
                        prev_rad_sum  += max(prev_s.rgb, 0.0f) * w;
                        prev_dist_sum += prev_d * w;
                        prev_wsum     += w;
                    }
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
            // A near occluder (< 4m, e.g. a moving car chassis) suddenly clearing to open sky or distant geometry
            // is a genuine disocclusion, NOT a stray firefly spike; never compress true radiance against stale dark history.
            bool   occluder_cleared = !used_lock && prev_dist < 4.0f && final_dist > max(prev_dist * 3.0f, 6.0f);
            if (!occluder_cleared)
            {
                // soft-compress single-frame stray sky/emitter spikes relative to converged history in exposure-aware units
                // so indoor probes peeking through narrow gaps or hitting LED filaments never pop into glowing clouds
                float paper_white = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
                float prev_luma   = luminance(prev_rad);
                float spike_cap   = used_lock
                    ? max(prev_luma * 2.2f + paper_white * 0.15f, paper_white * 0.25f)
                    : max(prev_luma * 3.0f + paper_white * 0.25f, paper_white * 0.40f);
                final_rad         = rt_gi_compress_radiance(max(final_rad, 0.0f), spike_cap, spike_cap);
            }
            float  history_weight = used_lock ? 0.97f : (0.86f * saturate(prev_wsum * 2.0f));
            // On unlocked probes, aggressively drop stale history when a near dynamic occluder arrives or departs
            // so moving vehicles never leave dark GI trails behind them on static asphalt.
            if (!used_lock && min_d < 5.0f && d_jump > 0.55f)
            {
                float drop_floor = (min_d < 4.0f && d_jump > 0.75f) ? 0.10f : 0.45f;
                history_weight  *= lerp(1.0f, drop_floor, smoothstep(0.55f, 0.85f, d_jump));
            }
            // keep hit-distance filtering uniform (not radiance-weighted) so a single bright sky ray cannot
            // hijack final_dist to 100m and isolate the probe from its spatial neighbors in rt_gi_probe_filter
            final_rad  = lerp(final_rad, prev_rad, history_weight);
            final_dist = lerp(final_dist, prev_dist, history_weight);
        }
        else
        {
            // freshly allocated / disoccluded probe with zero temporal history: bound raw 1-ray spikes on frame 0
            // so thin-geometry adaptive probes popping under TAA jitter never inject 40x single-ray blobs
            float paper_white = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
            final_rad         = rt_gi_compress_radiance(max(final_rad, 0.0f), min(4.0f, paper_white * 5.0f), min(8.0f, paper_white * 8.0f));
        }
    }

    tex_uav[atlas_px] = validate_output(float4(final_rad, final_dist));
}
