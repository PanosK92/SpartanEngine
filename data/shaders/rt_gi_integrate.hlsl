/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================
#include "common.hlsl"
#include "spherical_harmonics.hlsl"
#include "common_radiance_cache.hlsl"
#include "rt_visibility.hlsl"
#include "rt_gi_common.hlsl"
//=============================

// tex     = rt_gi_probe_irradiance
// tex2    = sky_sh
// tex3    = rt_gi_probe_radiance_filtered (8x8 per-probe incoming radiance + hit distance for short-range visibility & debug mode 4)
// tex_uav = rt_gi_raw (rgb = indirect diffuse irradiance E/PI, a = probe confidence)

groupshared RtGiProbe gs_probe[4];
groupshared uint      gs_probe_idx[4];
groupshared float4    gs_rad[4][64];
groupshared float4    gs_env_rad[64];
groupshared float3    gs_env_pos[64];
groupshared float     gs_env_cdf[64];
groupshared float3    gs_env_irrad;
groupshared float3    gs_env_normal;
groupshared uint      gs_coplanar;
groupshared float     gs_probe_cdf[4][64];
groupshared float3    gs_probe_irrad[4];

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint3 group_thread_id : SV_GroupThreadID, uint3 group_id : SV_GroupID)
{
    uint grid_w         = pass_uint(pass_rt_gi::grid_width);
    uint grid_h         = pass_uint(pass_rt_gi::grid_height);
    uint max_adaptive   = pass_uint(pass_rt_gi::max_adaptive_probes);
    uint atlas_probes_x = pass_uint(pass_rt_gi::atlas_probes_x);
    uint debug_mode     = pass_uint(pass_rt_gi::debug_mode);

    uint lane = group_thread_id.y * THREAD_GROUP_COUNT_X + group_thread_id.x;

#ifdef RAY_TRACING_ENABLED
    // cooperatively load the 2x2 enclosing uniform probes and their 8x8 filtered radiance tiles into LDS
    // every 8x8 pixel group maps to exactly one 16x16 uniform probe bracket
    int2 grp_base_tile = int2(floor((float2(group_id.xy * uint2(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y) + 4u) + 0.5f) / float(rt_gi_tile_size) - 0.5f));
    if (lane < 4u)
    {
        int2 tc            = clamp(grp_base_tile + int2(int(lane & 1u), int(lane >> 1u)), int2(0, 0), int2(int(grid_w) - 1, int(grid_h) - 1));
        uint p_idx         = uint(tc.y) * grid_w + uint(tc.x);
        gs_probe_idx[lane] = p_idx;
        gs_probe[lane]     = rt_gi_probes[p_idx];
    }
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint k = 0u; k < 4u; k++)
    {
        if (rt_gi_probe_is_valid(gs_probe[k]))
        {
            uint2 origin    = rt_gi_probe_atlas_origin(gs_probe_idx[k], atlas_probes_x);
            gs_rad[k][lane] = tex3[origin + group_thread_id.xy];
        }
        else
        {
            gs_rad[k][lane] = 0.0f;
        }
    }

    if (lane == 0u)
    {
        uint   valid_cnt    = 0u;
        uint   ref_k        = 0u;
        bool   all_coplanar = true;
        float3 cam_pos      = get_camera_position();

        [unroll]
        for (uint k = 0u; k < 4u; k++)
        {
            if (rt_gi_probe_is_valid(gs_probe[k]))
            {
                if (valid_cnt == 0u)
                {
                    ref_k = k;
                }
                else
                {
                    RtGiProbe rp        = gs_probe[ref_k];
                    RtGiProbe cp        = gs_probe[k];
                    float     ndot      = dot(rp.normal, cp.normal);
                    float3    diff      = cp.position - rp.position;
                    float     plane_err = max(abs(dot(diff, rp.normal)), abs(dot(diff, cp.normal)));
                    float     cam_d     = length(rp.position - cam_pos);
                    float     plane_tol = max(0.03f, cam_d * 0.015f);
                    if (ndot < 0.96f || plane_err > plane_tol)
                    {
                        all_coplanar = false;
                    }
                }
                valid_cnt++;
            }
        }
        gs_coplanar   = (valid_cnt > 0u && all_coplanar) ? 1u : 0u;
        gs_env_normal = (valid_cnt > 0u) ? gs_probe[ref_k].normal : float3(0.0f, 1.0f, 0.0f);
    }
    GroupMemoryBarrierWithGroupSync();

    if (gs_coplanar == 1u)
    {
        // merge the 2x2 coplanar probes per angular cell, preferring unoccluded far hits over local blockers
        float d_max = 0.0f;
        [unroll]
        for (uint k = 0u; k < 4u; k++)
        {
            if (rt_gi_probe_is_valid(gs_probe[k]))
            {
                d_max = max(d_max, abs(gs_rad[k][lane].a));
            }
        }

        float3 rad_sum  = 0.0f;
        float  dist_sum = 0.0f;
        float3 pos_sum  = 0.0f;
        float  cnt      = 0.0f;
        float  d_thresh = d_max * 0.70f;
        [unroll]
        for (uint k = 0u; k < 4u; k++)
        {
            if (rt_gi_probe_is_valid(gs_probe[k]))
            {
                float d = abs(gs_rad[k][lane].a);
                if (d >= d_thresh)
                {
                    rad_sum  += max(gs_rad[k][lane].rgb, 0.0f);
                    dist_sum += d;
                    pos_sum  += gs_probe[k].position;
                    cnt      += 1.0f;
                }
            }
        }

        float  inv_cnt    = cnt > 0.0f ? rcp(cnt) : 0.0f;
        float3 cell_r     = rad_sum * inv_cnt;
        float  cell_d     = dist_sum * inv_cnt;
        gs_env_rad[lane]  = float4(cell_r, cell_d);
        gs_env_pos[lane]  = pos_sum * inv_cnt;
        gs_env_cdf[lane]  = luminance(cell_r);
        GroupMemoryBarrierWithGroupSync();

        [unroll]
        for (uint stride = 1u; stride < 64u; stride <<= 1u)
        {
            float add_val = (lane >= stride) ? gs_env_cdf[lane - stride] : 0.0f;
            GroupMemoryBarrierWithGroupSync();
            gs_env_cdf[lane] += add_val;
            GroupMemoryBarrierWithGroupSync();
        }

        if (lane == 0u)
        {
            float3 sum_r = 0.0f;
            [loop]
            for (uint j = 0u; j < 64u; j++)
            {
                sum_r += gs_env_rad[j].rgb;
            }
            gs_env_irrad = sum_r * (1.0f / 64.0f);
        }
    }
    else
    {
        // mixed-surface 8x8 tile (corners, wall/floor junctions, silhouette bases): build exact 64-bin CDF per probe
        [unroll]
        for (uint k = 0u; k < 4u; k++)
        {
            gs_probe_cdf[k][lane] = rt_gi_probe_is_valid(gs_probe[k]) ? luminance(max(gs_rad[k][lane].rgb, 0.0f)) : 0.0f;
        }
        GroupMemoryBarrierWithGroupSync();

        [unroll]
        for (uint stride = 1u; stride < 64u; stride <<= 1u)
        {
            float a0 = (lane >= stride) ? gs_probe_cdf[0][lane - stride] : 0.0f;
            float a1 = (lane >= stride) ? gs_probe_cdf[1][lane - stride] : 0.0f;
            float a2 = (lane >= stride) ? gs_probe_cdf[2][lane - stride] : 0.0f;
            float a3 = (lane >= stride) ? gs_probe_cdf[3][lane - stride] : 0.0f;
            GroupMemoryBarrierWithGroupSync();
            gs_probe_cdf[0][lane] += a0;
            gs_probe_cdf[1][lane] += a1;
            gs_probe_cdf[2][lane] += a2;
            gs_probe_cdf[3][lane] += a3;
            GroupMemoryBarrierWithGroupSync();
        }

        if (lane < 4u)
        {
            float3 sum_r = 0.0f;
            if (rt_gi_probe_is_valid(gs_probe[lane]))
            {
                [loop]
                for (uint j = 0u; j < 64u; j++)
                {
                    sum_r += max(gs_rad[lane][j].rgb, 0.0f);
                }
            }
            gs_probe_irrad[lane] = sum_r * (1.0f / 64.0f);
        }
    }
    GroupMemoryBarrierWithGroupSync();
#endif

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
    float3 geo_n         = gbuffer_unpack_geometric_normal(normal_packed);
    float3 guide_n       = dot(geo_n, geo_n) > 0.25f ? geo_n : shading_n;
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

    // lumen-style plane-validated spatial screen jitter: breaks up 16x16 probe tile seams on coplanar surfaces
    float2 jitter_px = 0.0f;
    {
        float  eff_jitter = lerp(0.22f, 0.12f, saturate((cam_dist - 5.0f) / 5.0f)) * float(rt_gi_tile_size);
        float2 bn         = noise_blue2(float2(thread_id.xy), false);
        float2 cand_off   = (bn * 2.0f - 1.0f) * eff_jitter;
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

    // 1. smooth bilinear bilateral interpolation from enclosing 2x2 uniform 16x16 probes (with lumen fallback weights)
    float2 probe_coord   = (float2(thread_id.xy) + jitter_px + 0.5f) / float(rt_gi_tile_size) - 0.5f;
    int2   base_tile     = int2(floor(probe_coord));
    float2 frac_tile     = saturate(probe_coord - float2(base_tile));

    float3 irrad_sum     = 0.0f;
    float  weight_sum    = 0.0f;
    float3 fb_irrad_sum  = 0.0f;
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
            float w    = w_gb * max(w_bi, 0.02f);
            if (w > 1e-4f)
            {
                float4 irr = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_normal);
                irrad_sum  += irr.rgb * w;
                weight_sum += w;
                if (w > best_weight)
                {
                    best_weight = w;
                    best_probe  = p_idx;
                }
            }
            else if (rt_gi_probe_is_valid(p) && dot(guide_n, p.normal) > 0.15f)
            {
                float3 diff   = pos - p.position;
                float  p_err  = max(abs(dot(diff, guide_n)), abs(dot(diff, p.normal)));
                float  w_fb   = exp2(-p_err * rcp(max(0.25f, cam_dist * 0.12f))) * max(w_bi, 0.02f);
                if (w_fb > 1e-4f)
                {
                    float4 irr    = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_normal);
                    fb_irrad_sum  += irr.rgb * w_fb;
                    fb_weight_sum += w_fb;
                }
            }
        }
    }

    // 2. smooth bilinear bilateral blend from enclosing 2x2 adaptive 8x8 probes (corners, discontinuities, crevices)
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
            float w     = w_gb * max(w_bi, 0.02f) * 1.5f;
            if (w > 1e-4f)
            {
                float4 irr    = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_normal);
                irrad_sum    += irr.rgb * w;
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

    // 3. widen to 3x3 uniform neighborhood only when the tight 2x2 + adaptive gather missed (thin bevels / silhouettes)
    if (weight_sum < 0.02f)
    {
        int2 center_tile = int2(round(probe_coord));
        [unroll]
        for (int dy = -1; dy <= 1; dy++)
        {
            [unroll]
            for (int dx = -1; dx <= 1; dx++)
            {
                int2 tc = center_tile + int2(dx, dy);
                if (tc.x < 0 || tc.y < 0 || tc.x >= int(grid_w) || tc.y >= int(grid_h))
                    continue;

                uint p_idx  = uint(tc.y) * grid_w + uint(tc.x);
                RtGiProbe p = rt_gi_probes[p_idx];
                float2 dt   = float2(tc) - probe_coord;
                float  w    = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, p) * exp2(-dot(dt, dt) * 1.5f);
                if (w > 1e-4f)
                {
                    float4 irr = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_normal);
                    irrad_sum  += irr.rgb * w;
                    weight_sum += w;
                    if (w > best_weight)
                    {
                        best_weight = w;
                        best_probe  = p_idx;
                    }
                }
            }
        }
    }

    // lumen fallback weight adoption: if strict bilateral weights failed, smoothly adopt relaxed fallback weights before cache
    if (weight_sum < 0.01f && fb_weight_sum > 1e-4f)
    {
        irrad_sum  = fb_irrad_sum;
        weight_sum = fb_weight_sum * 0.5f;
    }

    float3 irradiance = weight_sum > 1e-4f ? (irrad_sum / weight_sum) : 0.0f;
    float  confidence = saturate(weight_sum * 16.0f);

    if (confidence < 1.0f)
    {
        float  cache_conf;
        float  cache_open;
        float3 cache_direct;
        float3 cache_bounced = radiance_cache_lookup_filtered(pos, sample_n, 0.0f, cache_conf, cache_open, cache_direct);

        float3 near_irrad = 0.0f;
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
                    float wn   = exp2(-dist * rcp(dist_tol));
                    if (wn > 0.02f)
                    {
                        float3 eval_n = dot(sample_n, p.normal) > 0.15f ? sample_n : p.normal;
                        near_irrad += rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, p.normal, eval_n).rgb * wn;
                        near_wsum  += wn;
                    }
                }
            }
        }

        float3 fallback;
        if (near_wsum > 1e-4f)
        {
            fallback = lerp(near_irrad / near_wsum, cache_bounced, cache_conf * 0.5f);
        }
        else
        {
            float3 sky_sh[9];
            sh_load_l2(tex2, sky_sh);
            float3 sky_fallback = sh_irradiance_l2(sample_n, sky_sh, max(ao, 0.1f)) * INV_PI * lerp(1.0f, cache_open, cache_conf);
            fallback            = lerp(sky_fallback, cache_bounced, cache_conf);
        }
        fallback   = rt_gi_compress_radiance(max(fallback, 0.0f), 16.0f, 32.0f);
        irradiance = lerp(fallback, irradiance, confidence);
    }

    // 4. per-pixel short-range directional RT visibility refinement (2 stratified rays/pixel importance-sampled
    //    from the enclosing probes' 8x8 incoming radiance distribution): resolves pixel-sharp contact shadows,
    //    crevice darkening and progressive area-light penumbras at sub-probe scale without double-darkening
    bool rt_vis_applied = false;
#ifdef RAY_TRACING_ENABLED
    if (debug_mode <= 1u && confidence > 0.25f)
    {
        bool   use_coplanar = (gs_coplanar == 1u) && (dot(guide_n, gs_env_normal) >= 0.90f);
        uint   k_best       = 0xFFFFFFFFu;
        float  best_k_luma  = -1.0f;

        if (!use_coplanar)
        {
            [unroll]
            for (uint k = 0u; k < 4u; k++)
            {
                float wg = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, gs_probe[k]);
                if (wg > 0.05f)
                {
                    float kl = luminance(gs_probe_irrad[k]);
                    if (kl > best_k_luma)
                    {
                        best_k_luma = kl;
                        k_best      = k;
                    }
                }
            }
        }

        if (use_coplanar || k_best != 0xFFFFFFFFu)
        {
            float total_cdf = use_coplanar ? gs_env_cdf[63] : gs_probe_cdf[k_best][63];
            if (total_cdf > 1e-5f)
            {
                float3 E_base      = use_coplanar ? gs_env_irrad : gs_probe_irrad[k_best];
                float  E_base_luma = luminance(E_base);
                float3 ref_n       = use_coplanar ? gs_env_normal : gs_probe[k_best].normal;

                // use smooth bilinear probe irradiance as the unoccluded baseline so smooth light gradients never band
                float3 E_unocc = irradiance;

                float3 ref_t, ref_b;
                rt_gi_build_basis(ref_n, ref_t, ref_b);

                float2 bn_px       = noise_blue2(float2(thread_id.xy), false);
                float2 r2_f        = rt_gi_r2(buffer_frame.frame);
                float  origin_bias = max(0.002f, max(cam_dist * 0.0015f, rt_lod_shadow_offset(cam_dist)));
                float3 ray_origin  = pos + guide_n * origin_bias;
                float3 blocked_sum = 0.0f;

                // 1 importance-sampled short-range visibility ray per pixel (converges cleanly across temporal accumulation + a-trous pass 0)
                float  u_pick = frac(bn_px.x + r2_f.x) * total_cdf;
                uint   lo     = 0u;
                uint   hi     = 63u;
                [unroll]
                for (uint b = 0u; b < 6u; b++)
                {
                    uint  mid = (lo + hi) >> 1u;
                    float cv  = use_coplanar ? gs_env_cdf[mid] : gs_probe_cdf[k_best][mid];
                    if (cv < u_pick)
                    {
                        lo = mid + 1u;
                    }
                    else
                    {
                        hi = mid;
                    }
                }

                uint   cell     = lo;
                uint2  cell_xy  = uint2(cell & 7u, cell >> 3u);
                float2 sub_jit  = frac(bn_px + rt_gi_r2(buffer_frame.frame + 17u));
                float2 uv01     = (float2(cell_xy) + sub_jit) / float(rt_gi_oct_res);
                float3 cell_dir = rt_gi_hemi_decode(uv01, ref_t, ref_b, ref_n);

                float4 cell_s   = use_coplanar ? gs_env_rad[cell] : gs_rad[k_best][cell];
                float3 cell_rad = max(cell_s.rgb, 0.0f);
                float  cell_d   = abs(cell_s.a);
                float3 q_pos    = use_coplanar ? gs_env_pos[cell] : gs_probe[k_best].position;

                float cell_luma = luminance(cell_rad);
                if (cell_luma > 1e-5f && cell_d > 0.05f)
                {
                    float3 ray_dir    = cell_dir;
                    float  t_max      = 6.0f;
                    bool   do_trace   = true;
                    bool   blocked    = false;
                    float  hit_t      = -1.0f;
                    float  probe_dist = length(q_pos - pos);

                    if (cell_d < rt_gi_max_trace_dist * 0.95f)
                    {
                        if (cell_d > probe_dist * 1.8f)
                        {
                            float3 hit_pt      = q_pos + cell_dir * cell_d;
                            float3 to_hit      = hit_pt - ray_origin;
                            float  dist_to_hit = length(to_hit);
                            float3 reproj_dir  = dist_to_hit > 1e-4f ? (to_hit / dist_to_hit) : cell_dir;
                            float  margin      = max(0.06f, dist_to_hit * 0.16f + probe_dist * 0.25f);
                            if (dot(reproj_dir, guide_n) > 0.05f && dist_to_hit > margin + 0.02f)
                            {
                                ray_dir = reproj_dir;
                                t_max   = min(dist_to_hit - margin, 6.0f);
                            }
                            else
                            {
                                do_trace = false;
                            }
                        }
                        else
                        {
                            // probe already hit an adjacent surface closer than probe spacing: skip to avoid corner self-hits
                            do_trace = false;
                        }
                    }
                    else
                    {
                        if (dot(ray_dir, guide_n) <= 0.05f)
                        {
                            do_trace = false;
                        }
                    }

                    if (do_trace)
                    {
                        hit_t   = rt_trace_occluder(ray_origin, ray_dir, 0.005f, t_max);
                        blocked = (hit_t >= 0.0f);
                    }

                    if (blocked)
                    {
                        // retrieve dim bounce radiance from the occluder via the world radiance cache
                        float3 occ_rad = 0.0f;
                        if (hit_t > 0.0f)
                        {
                            float  oc_conf, oc_open;
                            float3 oc_direct;
                            float3 oc_bounced = radiance_cache_lookup(ray_origin + ray_dir * hit_t, -ray_dir, 0.0f, oc_conf, oc_open, oc_direct);
                            if (oc_conf > 0.15f)
                            {
                                occ_rad = min((oc_direct + oc_bounced) * 0.15f, cell_rad * 0.40f);
                            }
                        }
                        float3 lost_rad = max(cell_rad - occ_rad, 0.0f);
                        blocked_sum     = lost_rad * (E_base_luma / max(cell_luma, 1e-5f));
                    }
                }

                float  scale_to_unocc = luminance(E_unocc) / max(E_base_luma, 1e-4f);
                float3 E_refined      = max(E_unocc - blocked_sum * scale_to_unocc, 0.0f);
                irradiance            = lerp(irradiance, E_refined, saturate((confidence - 0.25f) * 2.0f));
                rt_vis_applied        = true;
            }
        }
    }
#endif

    // subtle sub-probe contact crease fallback only where per-pixel RT visibility did not run
    if (!rt_vis_applied)
    {
        float ao_strength = lerp(0.10f, 0.28f, saturate(guide_n.y));
        irradiance *= lerp(1.0f, ao, ao_strength);
    }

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
            float ss_cnt = 0.0f, rt_cnt = 0.0f, sky_cnt = 0.0f;
            for (uint y = 0u; y < 8u; y++)
            {
                for (uint x = 0u; x < 8u; x++)
                {
                    float d = tex3[origin + uint2(x, y)].a;
                    if (d < 0.0f) ss_cnt += 1.0f;
                    else if (d >= rt_gi_max_trace_dist * 0.99f) sky_cnt += 1.0f;
                    else if (d > 0.0f) rt_cnt += 1.0f;
                }
            }
            float tot = max(ss_cnt + rt_cnt + sky_cnt, 1.0f);
            col = (ss_cnt * float3(0.1f, 0.9f, 0.2f) + rt_cnt * float3(1.0f, 0.45f, 0.05f) + sky_cnt * float3(0.15f, 0.45f, 1.0f)) / tot;
        }
        tex_uav[thread_id.xy] = float4(col, 1.0f);
        return;
    }

    tex_uav[thread_id.xy] = validate_output(float4(max(irradiance, 0.0f), confidence));
}
