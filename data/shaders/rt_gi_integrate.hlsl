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
#include "rt_gi_common.hlsl"
//=============================

// tex     = rt_gi_probe_irradiance
// tex2    = sky_sh
// tex3    = rt_gi_probe_radiance (for debug mode 4: screen-space vs hwrt hit ratio)
// tex_uav = rt_gi_raw (rgb = indirect diffuse irradiance E/PI, a = probe confidence)

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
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

    uint grid_w         = pass_uint(pass_rt_gi::grid_width);
    uint grid_h         = pass_uint(pass_rt_gi::grid_height);
    uint max_adaptive   = pass_uint(pass_rt_gi::max_adaptive_probes);
    uint atlas_probes_x = pass_uint(pass_rt_gi::atlas_probes_x);
    uint debug_mode     = pass_uint(pass_rt_gi::debug_mode);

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

    // short-range gtao bent normal + crevice occlusion for details smaller than the probe spacing
    float3 sample_n = shading_n;
    float  ao       = 1.0f;
    if (is_ssao_enabled())
    {
        float4 ssao_sample = tex_ssao.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0.0f);
        if (!any(isnan(ssao_sample.rgb)) && dot(ssao_sample.rgb, ssao_sample.rgb) > 1e-6f)
        {
            sample_n = normalize(lerp(shading_n, normalize(ssao_sample.rgb), 0.70f));
        }
        ao = saturate(ssao_sample.a);
    }

    // 1. gather from enclosing 2x2 uniform probes with crisp bilinear bilateral weighting
    float2 probe_coord = (float2(thread_id.xy) + 0.5f) / float(rt_gi_tile_size) - 0.5f;
    int2   base_tile   = int2(floor(probe_coord));
    float2 frac_tile   = saturate(probe_coord - float2(base_tile));

    float3 irrad_sum     = 0.0f;
    float  weight_sum    = 0.0f;
    float  adaptive_used = 0.0f;
    uint   best_probe    = rt_gi_probe_invalid;
    float  best_weight   = 0.0f;

    [unroll]
    for (int dy = 0; dy <= 1; dy++)
    {
        [unroll]
        for (int dx = 0; dx <= 1; dx++)
        {
            int2 tc = clamp(base_tile + int2(dx, dy), int2(0, 0), int2(int(grid_w) - 1, int(grid_h) - 1));
            uint p_idx  = uint(tc.y) * grid_w + uint(tc.x);
            RtGiProbe p = rt_gi_probes[p_idx];

            float  w_bi = (dx == 0 ? (1.0f - frac_tile.x) : frac_tile.x) * (dy == 0 ? (1.0f - frac_tile.y) : frac_tile.y);
            float  w    = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, p) * max(w_bi, 0.05f);
            if (w > 1e-4f)
            {
                float4 irr = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, sample_n);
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

    // 2. check enclosing 2x2 adaptive 4x4 sub-tiles (priority on discontinuities, corners and thin objects)
    uint   uniform_count = grid_w * grid_h;
    uint   sub_w         = grid_w * 2u;
    uint   sub_h         = grid_h * 2u;
    float2 sub_coord     = (float2(thread_id.xy) + 0.5f) / float(rt_gi_adaptive_size) - 0.5f;
    int2   base_sub      = int2(floor(sub_coord));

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
            float w     = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, p) * 4.0f;
            if (w > 1e-4f)
            {
                float4 irr    = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, sample_n);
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

    // widen to 3x3 only when the tight 2x2 + adaptive gather missed (thin bevels / silhouettes)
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
                float  w    = rt_gi_probe_bilateral_weight(pos, guide_n, cam_dist, p) * exp2(-dot(dt, dt) * 1.25f);
                if (w > 1e-4f)
                {
                    float4 irr = rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, sample_n);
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

    // 3. seamless world radiance cache + nearby-probe fallback for sub-pixel edges with no bilateral match
    float3 irradiance = 0.0f;
    float  confidence = saturate(weight_sum * 16.0f);
    if (weight_sum > 1e-4f)
    {
        irradiance = irrad_sum / weight_sum;
    }

    if (confidence < 1.0f)
    {
        float  cache_conf;
        float  cache_open;
        float3 cache_direct;
        float3 cache_bounced = radiance_cache_lookup(pos, sample_n, 0.0f, cache_conf, cache_open, cache_direct);

        // try nearest-distance uniform probes (relaxed normal/plane check) before ever touching unoccluded sky sh
        // so thin indoor bevels, curtain folds and moldings inherit local indoor bounce instead of outdoor sky
        float3 near_irrad = 0.0f;
        float  near_wsum  = 0.0f;
        if (cache_conf < 1.0f)
        {
            int2  base_tile = int2(floor(probe_coord));
            float dist_tol  = max(0.75f, cam_dist * 0.22f);
            [unroll]
            for (int dy = 0; dy <= 1; dy++)
            {
                [unroll]
                for (int dx = 0; dx <= 1; dx++)
                {
                    int2 tc = clamp(base_tile + int2(dx, dy), int2(0, 0), int2(int(grid_w) - 1, int(grid_h) - 1));
                    uint p_idx = uint(tc.y) * grid_w + uint(tc.x);
                    RtGiProbe p = rt_gi_probes[p_idx];
                    if (!rt_gi_probe_is_valid(p))
                        continue;

                    float dist = length(pos - p.position);
                    float wn   = exp2(-dist * rcp(dist_tol));
                    if (wn > 0.02f)
                    {
                        float3 eval_n = dot(sample_n, p.normal) > 0.15f ? sample_n : p.normal;
                        near_irrad += rt_gi_sample_probe_irradiance(tex, p_idx, atlas_probes_x, inv_atlas_res, eval_n).rgb * wn;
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
        fallback   = rt_gi_compress_radiance(max(fallback, 0.0f), 24.0f, 48.0f);
        irradiance = lerp(fallback, irradiance, confidence);
    }

    // short-range contact occlusion from gtao for crevices and contact shadows smaller than probe spacing
    irradiance *= lerp(1.0f, ao, 0.80f);

    // optional debug visualizations (r.ray_traced_gi_debug)
    if (debug_mode == 2u)
    {
        // green = uniform probe, red/yellow = adaptive probe, blue = radiance cache fallback
        float adapt_frac = weight_sum > 1e-4f ? saturate(adaptive_used / weight_sum) : 0.0f;
        float3 col = confidence > 0.05f ? lerp(float3(0.08f, 0.65f, 0.18f), float3(1.0f, 0.20f, 0.05f), adapt_frac) : float3(0.10f, 0.25f, 0.95f);
        // mark exact probe center pixels white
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
        // visualize screen-space hits (green), hwrt hits (orange), sky misses (blue) for the dominant probe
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
