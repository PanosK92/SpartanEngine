/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_RT_GI
//= INCLUDES ==================
#include "common.hlsl"
#include "spherical_harmonics.hlsl"
#include "common_radiance_cache.hlsl"
#include "rt_visibility.hlsl"
#include "rt_gi_common.hlsl"
//=============================

// tex     = rt_gi_probe_irradiance
// tex2    = sky_sh
// tex_uav = rt_gi_raw (rgb = indirect diffuse irradiance E/PI, a = probe confidence)
// tex_uav2 = sky visibility for the environment reflection

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint grid_w         = pass_uint(pass_rt_gi::grid_width);
    uint grid_h         = pass_uint(pass_rt_gi::grid_height);
    uint max_adaptive   = pass_uint(pass_rt_gi::max_adaptive_probes);
    uint atlas_probes_x = pass_uint(pass_rt_gi::atlas_probes_x);
    uint debug_mode     = pass_uint(pass_rt_gi::debug_mode);

    float2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    uint2 active_res = max(uint2(floor(resolution * buffer_frame.resolution_scale)), uint2(1u, 1u));
    if (any(thread_id.xy >= active_res))
        return;

    float depth = tex_depth.Load(int3(thread_id.xy, 0)).r;
    if (depth <= 0.0f)
    {
        tex_uav[thread_id.xy] = 0.0f;
        return;
    }

    float2 atlas_res;
    tex.GetDimensions(atlas_res.x, atlas_res.y);
    float2 inv_atlas_res = rcp(atlas_res);

    float2 uv            = (float2(thread_id.xy) + 0.5f) / resolution;
    float3 pos           = get_position(depth, render_uv_to_screen_uv(uv));
    float  cam_dist      = length(pos - get_camera_position());
    uint2  normal_packed = tex_normal[thread_id.xy];
    float3 shading_n     = gbuffer_unpack_normal(normal_packed);
    bool   leaf          = rt_gi_leaf(normal_packed);
    float3 guide_n       = rt_gi_guide(normal_packed);
    if (dot(guide_n, get_camera_position() - pos) < 0.0f)
    {
        guide_n = -guide_n;
    }

    float3 sample_n = shading_n;
    if (dot(sample_n, get_camera_position() - pos) < 0.0f)
    {
        sample_n = guide_n;
    }

    float  ao          = 1.0f;
    float3 eval_normal = sample_n;
    if (is_ssao_enabled())
    {
        float4 ssao_sample = tex_ssao.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0.0f);
        ao                 = saturate(ssao_sample.a);
        if (dot(ssao_sample.rgb, ssao_sample.rgb) > 0.25f)
        {
            float3 bent_n = normalize(ssao_sample.rgb);
            eval_normal   = normalize(lerp(bent_n, sample_n, ao));
        }
    }

    // lumen-style plane-validated spatial screen jitter: breaks up probe tile seams on coplanar surfaces
    float2 bn_px     = noise_blue2(float2(thread_id.xy), false);
    float2 jitter_px = 0.0f;
    if (!leaf)
    {
        float  eff_jitter = lerp(0.22f, 0.12f, saturate((cam_dist - 5.0f) / 5.0f)) * float(rt_gi_tile_size);
        float2 cand_off   = (bn_px * 2.0f - 1.0f) * eff_jitter;
        int2   jit_px     = clamp(int2(round(float2(thread_id.xy) + cand_off)), int2(0, 0), int2(active_res) - 1);
        float  jit_depth  = tex_depth.Load(int3(jit_px, 0)).r;
        if (jit_depth > 0.0f)
        {
            float2 jit_uv   = (float2(jit_px) + 0.5f) / resolution;
            float3 jit_pos  = get_position(jit_depth, render_uv_to_screen_uv(jit_uv));
            float  p_dist   = abs(dot(jit_pos - pos, guide_n));
            float  rel_p    = p_dist / max(cam_dist, 0.5f);
            float  w_jit    = exp2(-40000.0f * rel_p * rel_p);
            jitter_px       = cand_off * w_jit;
        }
    }

    // 1. smooth bilinear bilateral interpolation from enclosing 2x2 uniform probes (with lumen fallback weights)
    float2 probe_coord   = (float2(thread_id.xy) + jitter_px + 0.5f) / float(rt_gi_tile_size) - 0.5f;
    int2   base_tile     = int2(floor(probe_coord));
    float2 frac_tile     = saturate(probe_coord - float2(base_tile));

    float4 irrad_sum     = 0.0f;
    float  weight_sum    = 0.0f;
    float4 fb_irrad_sum  = 0.0f;
    float  fb_weight_sum = 0.0f;
    float  adaptive_used = 0.0f;
    uint   best_probe    = rt_gi_probe_invalid;
    float  best_weight   = 0.0f;

    [unroll]
    for (int dy = 0; dy <= 1; dy++)
    {
        [unroll]
        for (int dx = 0; dx <= 1; dx++)
        {
            int2 tc     = clamp(base_tile + int2(dx, dy), int2(0, 0), int2(int(grid_w) - 1, int(grid_h) - 1));
            uint p_idx  = uint(tc.y) * grid_w + uint(tc.x);
            RtGiProbe p = rt_gi_probes[p_idx];

            float w_bi = (dx == 0 ? (1.0f - frac_tile.x) : frac_tile.x) * (dy == 0 ? (1.0f - frac_tile.y) : frac_tile.y);
            float w_gb = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, p);
            float w    = w_gb * w_bi;
            float relaxed = 0.0f;
            // Include weak matches in both estimates. Dropping a sample from
            // the relaxed pool the instant it becomes strict caused a second seam.
            if (weight_sum + w < 0.02f && rt_gi_probe_is_valid(p))
            {
                float3 diff  = pos - p.position;
                float  p_err = max(abs(dot(diff, guide_n)), abs(dot(diff, p.normal)));
                relaxed = exp2(-p_err * rcp(max(0.25f, cam_dist * 0.12f))) * w_bi
                        * smoothstep(0.10f, 0.55f, dot(guide_n, p.normal));
            }
            if (max(w, relaxed) <= 1e-5f)
                continue;

            float4 irr = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_normal);
            irrad_sum     += irr * w;
            weight_sum    += w;
            fb_irrad_sum  += irr * relaxed;
            fb_weight_sum += relaxed;
            if (w > best_weight)
            {
                best_weight = w;
                best_probe  = p_idx;
            }
        }
    }

    // 2. smooth bilinear bilateral blend from enclosing 2x2 adaptive probes (corners, discontinuities, crevices)
    uint   uniform_count = grid_w * grid_h;
    uint   sub_w         = grid_w * 2u;
    uint   sub_h         = grid_h * 2u;
    float2 sub_coord     = (float2(thread_id.xy) + jitter_px * 0.5f + 0.5f) / float(rt_gi_adaptive_size) - 0.5f;
    int2   base_sub      = int2(floor(sub_coord));
    float2 frac_sub      = saturate(sub_coord - float2(base_sub));

    [unroll]
    for (int dy = 0; dy <= 1; dy++)
    {
        [unroll]
        for (int dx = 0; dx <= 1; dx++)
        {
            int2 sc = clamp(base_sub + int2(dx, dy), int2(0, 0), int2(int(sub_w) - 1, int(sub_h) - 1));
            uint slot = rt_gi_adaptive_grid[1u + uint(sc.y) * sub_w + uint(sc.x)];
            if (slot == 0u || slot > max_adaptive)
                continue;

            uint p_idx  = uniform_count + (slot - 1u);
            RtGiProbe p = rt_gi_probes[p_idx];
            float w_bi  = (dx == 0 ? (1.0f - frac_sub.x) : frac_sub.x) * (dy == 0 ? (1.0f - frac_sub.y) : frac_sub.y);
            float w_gb  = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, p);
            float w     = w_gb * w_bi * 1.5f;
            if (w > 1e-4f)
            {
                float4 irr    = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_normal);
                irrad_sum    += irr * w;
                weight_sum   += w;
                adaptive_used += w;
                if (w > best_weight)
                {
                    best_weight = w;
                    best_probe  = p_idx;
                }
            }
        }
    }

    // A sub-tile holds one adaptive probe, so where a thin ledge crosses from one row of sub-tiles to the
    // next another surface can take it. The same ledge has a probe one or two sub-tiles along, and
    // that one is far closer to the truth than whatever lies in front of or behind the ledge.
    if (weight_sum < 0.10f)
    {
        float widen = 1.0f - smoothstep(0.02f, 0.10f, weight_sum);
        [loop]
        for (int i = 0; i < 16; ++i)
        {
            int2 offset = int2(i & 3, i >> 2) - 1;
            if (all(offset >= 0) && all(offset <= 1))
                continue;
            int2 sc = base_sub + offset;
            if (any(sc < 0) || sc.x >= int(sub_w) || sc.y >= int(sub_h))
                continue;
            uint slot = rt_gi_adaptive_grid[1u + uint(sc.y) * sub_w + uint(sc.x)];
            if (slot == 0u || slot > max_adaptive)
                continue;

            uint p_idx  = uniform_count + (slot - 1u);
            RtGiProbe p = rt_gi_probes[p_idx];
            float2 dt   = float2(sc) - sub_coord;
            float  w    = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, p) * exp2(-dot(dt, dt) * 0.6f) * widen;
            if (w > 1e-4f)
            {
                float4 irr     = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_normal);
                irrad_sum     += irr * w;
                weight_sum    += w;
                adaptive_used += w;
                if (w > best_weight)
                {
                    best_weight = w;
                    best_probe  = p_idx;
                }
            }
        }
    }

    // 3. widen to 3x3 uniform neighborhood only when the tight 2x2 + adaptive gather missed (thin bevels / silhouettes)
    if (weight_sum < 0.02f)
    {
        float widen = 1.0f - smoothstep(0.0f, 0.02f, weight_sum);
        int2 center_tile = int2(round(probe_coord));
        // The enclosing 2x2 already covered four of the nine probes. Visit the
        // remaining row and two column entries in the original row-major order.
        int2 outer_tile = base_tile + 3 * (center_tile - base_tile) - 1;
        int row_start = 2 * (center_tile.y - base_tile.y);
        [unroll]
        for (int i = 0; i < 5; ++i)
        {
            int row_x = i - row_start;
            int2 tc = (row_x >= 0 && row_x < 3)
                ? int2(center_tile.x + row_x - 1, outer_tile.y)
                : int2(outer_tile.x, base_tile.y + i % 3);
            if (tc.x < 0 || tc.y < 0 || tc.x >= int(grid_w) || tc.y >= int(grid_h))
                continue;

            uint p_idx  = uint(tc.y) * grid_w + uint(tc.x);
            RtGiProbe p = rt_gi_probes[p_idx];
            float2 dt   = float2(tc) - probe_coord;
            float  w    = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, p) * exp2(-dot(dt, dt) * 1.5f) * widen;
            if (w > 1e-4f)
            {
                float4 irr = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_normal);
                irrad_sum  += irr * w;
                weight_sum += w;
                if (w > best_weight)
                {
                    best_weight = w;
                    best_probe  = p_idx;
                }
            }
        }
    }

    // Scale support, never energy. A constant irradiance field must remain
    // constant when a leaf crosses between strict and relaxed probe coverage.
    float fb_scale = 0.5f * (1.0f - smoothstep(0.0f, 0.02f, weight_sum));
    float support = weight_sum + fb_weight_sum * fb_scale;
    // Irradiance tiles store the sky fraction in alpha. Use the same surface weights for both.
    float4 integrated     = (irrad_sum + fb_irrad_sum * fb_scale) / max(support, 1e-6f);
    float3 irradiance     = integrated.rgb;
    float  sky_visibility = integrated.a;
    float  confidence     = saturate(support * 16.0f);

    // Release the probe-selection data before the cache lookup and contact rays.
    // optional debug visualizations (r.ray_traced_gi_debug)
    if (debug_mode == 2u)
    {
        float adapt_frac = weight_sum > 1e-4f ? saturate(adaptive_used / weight_sum) : 0.0f;
        float3 col = confidence > 0.05f ? lerp(float3(0.08f, 0.65f, 0.18f), float3(1.0f, 0.20f, 0.05f), adapt_frac) : float3(0.10f, 0.25f, 0.95f);
        if (best_probe != rt_gi_probe_invalid)
        {
            uint2 p_px = rt_gi_unpack_pixel(rt_gi_probes[best_probe].screen_packed);
            if (all(abs(int2(thread_id.xy) - int2(p_px)) <= 1))
                col = float3(1.0f, 1.0f, 1.0f);
        }
        tex_uav[thread_id.xy] = float4(col, 1.0f);
        return;
    }
    else if (debug_mode == 3u)
    {
        float  cache_conf;
        float  cache_open;
        float3 cache_direct;
        float3 cache_bounced = radiance_cache_lookup(pos, sample_n, 0.0f, cache_conf, cache_open, cache_direct);
        tex_uav[thread_id.xy] = float4(cache_bounced + cache_direct * 0.25f, cache_conf);
        return;
    }
    else if (debug_mode == 4u)
    {
        float3 col = float3(0.1f, 0.1f, 0.1f);
        if (best_probe != rt_gi_probe_invalid)
        {
            uint2 origin = rt_gi_probe_atlas_origin(best_probe, atlas_probes_x);
            // The irradiance tile carries the same sky fraction as the world cache.
            col = lerp(float3(1.0f, 0.45f, 0.05f), float3(0.15f, 0.45f, 1.0f), tex[origin].a);
        }
        tex_uav[thread_id.xy] = float4(col, 1.0f);
        return;
    }

    if (confidence < 1.0f)
    {
        float  cache_conf;
        float  cache_open;
        float3 cache_direct;
        radiance_cache_ride(radiance_cache_receiver_rides(thread_id.xy, pos, render_uv_to_screen_uv(uv)));
        float3 cache_bounced = radiance_cache_lookup_filtered(pos, sample_n, 0.0f, cache_conf, cache_open, cache_direct);

        float4 near_irrad = 0.0f;
        float  near_wsum  = 0.0f;
        if (cache_conf < 1.0f)
        {
            float dist_tol = max(0.75f, cam_dist * 0.22f);
            [unroll]
            for (int dy = 0; dy <= 1; dy++)
            {
                [unroll]
                for (int dx = 0; dx <= 1; dx++)
                {
                    int2 tc = clamp(base_tile + int2(dx, dy), int2(0, 0), int2(int(grid_w) - 1, int(grid_h) - 1));
                    uint p_idx  = uint(tc.y) * grid_w + uint(tc.x);
                    RtGiProbe p = rt_gi_probes[p_idx];
                    if (!rt_gi_probe_is_valid(p))
                        continue;

                    float dist = length(pos - p.position);
                    float wn   = exp2(-dist * rcp(dist_tol)) * (dx ? frac_tile.x : 1.0f - frac_tile.x)
                                                              * (dy ? frac_tile.y : 1.0f - frac_tile.y);
                    if (wn > 0.02f)
                    {
                        float3 eval_n = dot(sample_n, p.normal) > 0.15f ? sample_n : p.normal;
                        near_irrad += rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_n) * wn;
                        near_wsum  += wn;
                    }
                }
            }
        }

        float3 fallback;
        float fallback_open = lerp(1.0f, cache_open, cache_conf);
        if (near_wsum > 1e-4f)
        {
            fallback      = lerp(near_irrad.rgb / near_wsum, cache_bounced, cache_conf);
            fallback_open = lerp(near_irrad.a / near_wsum, cache_open, cache_conf);
        }
        else if (cache_conf >= 1.0f)
        {
            fallback = cache_bounced;
        }
        else
        {
            float3 sky_sh[9];
            sh_load_l2(tex2, sky_sh);
            float3 sky_fallback = sh_irradiance_l2(sample_n, sky_sh, max(ao, 0.1f)) * INV_PI * fallback_open;
            fallback            = lerp(sky_fallback, cache_bounced, cache_conf);
        }
        fallback   = rt_gi_compress_radiance(max(fallback, 0.0f), 16.0f, 32.0f);
        irradiance     = lerp(fallback, irradiance, confidence);
        sky_visibility = lerp(fallback_open, sky_visibility, confidence);
    }

    // 4. probe-invariant short-range stratified RT contact visibility (1.6m radius):
    //    independent of the probe grid so moving cars/cameras never trigger tile-boundary popping
    //    fade to SSAO by 30m, or reuse it at all distances with the coarser grid
    // The coarse grid averages open road into tight contacts under the tyres.
    // Trust deep local occlusion there, easing back to the probe on open ground.
    // Blend with the ray estimate below so each pixel pays for visibility once.
    float up = saturate(guide_n.y);
    float tight = (1.0f - smoothstep(0.24f, 0.91f, ao)) * (1.0f - smoothstep(18.0f, 30.0f, cam_dist));
    float ao_strength = lerp(0.10f, 0.28f, up) + tight * lerp(0.12f, 0.38f, up);
    float ao_factor = lerp(1.0f, ao, ao_strength);
    // Terrain receives the matching short-range depth visibility after
    // denoising. Do not also bake it into the coarse probe fallback.
    if ((normal_packed.y & (gbuffer_terrain << 24u)) != 0u)
        ao_factor = lerp(1.0f, ao_factor, smoothstep(12.0f, 30.0f, cam_dist));
    bool rt_vis_applied = false;
#ifdef RAY_TRACING_ENABLED
    // When Split RC owns reflections, reuse the AO estimate below without extra visibility rays.
    if (!is_split_rc_enabled() && debug_mode <= 1u && cam_dist < 30.0f && ((!leaf && pass_uint(pass_rt_gi::phase) == 0u) || !is_ssao_enabled()))
    {
        float3 ref_t, ref_b;
        rt_gi_build_basis(guide_n, ref_t, ref_b);

        // short 4-frame periodic R2 sequence eliminates 10-28 frame low-frequency temporal crawling on corrugated/detailed surfaces
        float2 r2_seq       = rt_gi_r2(buffer_frame.frame & 3u);
        float2 base_u       = frac(bn_px + r2_seq);
        float3 to_cam       = normalize(get_camera_position() - pos);
        float  origin_bias  = max(0.012f, max(cam_dist * 0.003f, rt_lod_offset(cam_dist) * 1.25f));
        float3 ray_origin   = pos + guide_n * origin_bias + to_cam * (origin_bias * 0.5f);

        // The probes already carry the wide shadows. A long reach counts them twice and darkens the room.
        static const float k_contact_radius = 0.6f;
        const uint ray_count = cam_dist < 18.0f ? 2u : 1u;
        const uint frame_bit = buffer_frame.frame & 1u;
        const uint frame_off = buffer_frame.frame & 3u;
        float occ_sum = 0.0f;

        for (uint ray_i = 0u; ray_i < ray_count; ray_i++)
        {
            // antithetic diagonal Latin-hypercube pairing ((0,3) on even frames, (1,2) on odd frames) so every frame
            // spans both inner/outer elevation and opposite azimuth halves, slashing per-frame contact-AO variance
            uint   strat_i = (ray_count == 2u)
                ? (ray_i == 0u ? frame_bit : (3u - frame_bit))
                : ((ray_i + frame_off) & 3u);
            float2 cell_o  = float2(float(strat_i & 1u), float(strat_i >> 1u));
            float2 xi      = (cell_o + frac(base_u + rt_gi_r2(strat_i + 1u))) * 0.5f;
            float  r_disk  = sqrt(saturate(xi.x));
            float  phi     = xi.y * PI2;
            float  cos_t   = sqrt(max(0.0f, 1.0f - xi.x));
            float3 ray_dir = normalize(ref_t * (r_disk * cos(phi)) + ref_b * (r_disk * sin(phi)) + guide_n * cos_t);

            float hit_t = rt_trace_occluder(ray_origin, ray_dir, 0.015f, k_contact_radius);
            if (hit_t >= 0.0f)
            {
                float u_dist = 1.0f - saturate(hit_t * rcp(k_contact_radius));
                occ_sum     += u_dist * sqrt(u_dist);
            }
        }

        float vis_factor  = max(1.0f - (occ_sum * rcp((float)ray_count)) * 0.60f, 0.20f);
        float dist_fade   = 1.0f - smoothstep(20.0f, 30.0f, cam_dist);
        irradiance       *= lerp(ao_factor, vis_factor, dist_fade);
        rt_vis_applied    = true;
    }
#endif

    // subtle sub-probe contact crease fallback only where per-pixel RT visibility did not run
    if (!rt_vis_applied)
    {
        irradiance *= ao_factor;
    }

    tex_uav[thread_id.xy]  = validate_output(float4(max(irradiance, 0.0f), confidence));
    tex_uav2[thread_id.xy] = saturate(sky_visibility).xxxx;
}
