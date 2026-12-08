/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================
#include "common.hlsl"
#include "common_radiance_cache.hlsl"
#include "rt_gi_common.hlsl"
//=============================

// tex     = rt_gi_probe_radiance (rgb = radiance, a = signed hit distance: <0 ss hit, >0 hwrt/sky, 0 skipped)
// tex_uav = rt_gi_probe_irradiance (6x6 octahedral irradiance + 1-texel border = 8x8 tile, a = sky openness)

groupshared float4 gs_rad[64];       // rgb = filtered radiance, w = sky openness (or -1 if lower hemisphere / invalid)
groupshared float3 gs_dir[64];       // world direction of each octahedral texel
groupshared float  gs_solid[64];     // solid angle weight of each octahedral texel
groupshared float4 gs_irrad[8][8];   // convolved 6x6 irradiance + 1-texel folded border

[numthreads(8, 8, 1)]
void main_cs(uint3 group_id : SV_GroupID, uint3 local_id : SV_GroupThreadID)
{
    uint grid_w         = pass_uint(pass_rt_gi::grid_width);
    uint grid_h         = pass_uint(pass_rt_gi::grid_height);
    uint max_adaptive   = pass_uint(pass_rt_gi::max_adaptive_probes);
    uint atlas_probes_x = pass_uint(pass_rt_gi::atlas_probes_x);

    uint uniform_count  = grid_w * grid_h;
    uint adaptive_count = min(rt_gi_adaptive_grid[0], max_adaptive);
    uint active_probes  = uniform_count + adaptive_count;

    uint  probe_index = group_id.y * atlas_probes_x + group_id.x;
    uint2 tile_origin = rt_gi_probe_atlas_origin(probe_index, atlas_probes_x);
    uint2 atlas_px    = tile_origin + local_id.xy;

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

    // 1. parallax-aware 3x3 cross-probe spatial radiance filter
    uint   lane    = local_id.y * 8u + local_id.x;
    float2 oct_uv  = ((float2(local_id.xy) + 0.5f) / float(rt_gi_oct_res)) * 2.0f - 1.0f;
    float3 dir     = rt_gi_oct_decode(oct_uv);
    float  solid_w = rt_gi_oct_solid_angle_weight(oct_uv);

    gs_dir[lane]   = dir;
    gs_solid[lane] = solid_w;

    float4 center_sample = tex[atlas_px];
    float  center_dist   = abs(center_sample.a);

    if (center_dist <= 0.0f || dot(dir, probe.normal) <= 0.01f)
    {
        gs_rad[lane] = float4(0.0f, 0.0f, 0.0f, -1.0f);
    }
    else
    {
        float3 hit_pos    = probe.position + dir * center_dist;
        float  cam_dist   = length(probe.position - get_camera_position());
        float  plane_tol  = max(0.08f, cam_dist * 0.035f);
        float  dist_tol   = max(1.00f, cam_dist * 0.28f);

        float3 neighbor_rad_sum  = 0.0f;
        float  neighbor_open_sum = 0.0f;
        float  neighbor_w_sum    = 0.0f;

        uint2 probe_px   = rt_gi_unpack_pixel(probe.screen_packed);
        int2  probe_tile = int2(probe_px / rt_gi_tile_size);

        static const int2 k_neighbor_offsets[24] =
        {
            // inner 3x3 ring
            int2(-1, -1), int2( 0, -1), int2( 1, -1),
            int2(-1,  0),               int2( 1,  0),
            int2(-1,  1), int2( 0,  1), int2( 1,  1),
            // outer 5x5 ring
            int2(-2, -2), int2(-1, -2), int2( 0, -2), int2( 1, -2), int2( 2, -2),
            int2(-2, -1),                                           int2( 2, -1),
            int2(-2,  0),                                           int2( 2,  0),
            int2(-2,  1),                                           int2( 2,  1),
            int2(-2,  2), int2(-1,  2), int2( 0,  2), int2( 1,  2), int2( 2,  2)
        };

        [loop]
        for (uint ni = 0u; ni < 24u; ni++)
        {
            int2 nt = probe_tile + k_neighbor_offsets[ni];
            if (nt.x < 0 || nt.y < 0 || nt.x >= int(grid_w) || nt.y >= int(grid_h))
                continue;

            uint n_idx = uint(nt.y) * grid_w + uint(nt.x);
            if (n_idx == probe_index)
                continue;

            RtGiProbe np = rt_gi_probes[n_idx];
            if (!rt_gi_probe_is_valid(np))
                continue;

            float n_dot = dot(probe.normal, np.normal);
            if (n_dot <= 0.35f)
                continue;

            float3 diff      = probe.position - np.position;
            float  plane_err = max(abs(dot(diff, probe.normal)), abs(dot(diff, np.normal)));
            float  w_geom    = exp2(-plane_err * rcp(plane_tol)) * exp2(-length(diff) * rcp(dist_tol)) * pow(saturate(n_dot), 2.0f);
            if (w_geom < 0.05f)
                continue;

            // parallax reproject the hit point from neighbor's viewpoint to avoid smearing across corners
            float3 n_to_hit = hit_pos - np.position;
            float  n_len    = length(n_to_hit);
            float3 n_dir    = (center_dist < rt_gi_max_trace_dist * 0.95f && n_len > 0.05f) ? (n_to_hit / n_len) : dir;
            if (dot(n_dir, np.normal) <= 0.02f)
                continue;

            float2 n_oct    = rt_gi_oct_encode(n_dir);
            uint2  n_local  = min(uint2(floor((n_oct * 0.5f + 0.5f) * float(rt_gi_oct_res))), uint2(rt_gi_oct_res - 1u, rt_gi_oct_res - 1u));
            uint2  n_atlas  = rt_gi_probe_atlas_origin(n_idx, atlas_probes_x) + n_local;
            float4 n_sample = tex[n_atlas];
            float  n_dist   = abs(n_sample.a);
            if (n_dist <= 0.0f)
                continue;

            // reject neighbor rays that hit an occluder much closer than the reprojected distance
            float dist_ratio = min(n_dist, center_dist) / max(max(n_dist, center_dist), 0.05f);
            float w_occ      = smoothstep(0.35f, 0.85f, dist_ratio);
            float w_ring     = ni < 8u ? 1.0f : 0.55f;
            float w          = w_geom * lerp(0.15f, 1.0f, w_occ) * w_ring;

            neighbor_rad_sum  += n_sample.rgb * w;
            neighbor_open_sum += (n_dist >= (rt_gi_max_trace_dist * 0.99f) ? 1.0f : 0.0f) * w;
            neighbor_w_sum    += w;
        }

        // firefly clamp: if a single ray spiked far above its spatial probe neighborhood, clamp it softly
        float3 center_rad = center_sample.rgb;
        if (neighbor_w_sum > 0.5f)
        {
            float3 neighbor_avg = neighbor_rad_sum / neighbor_w_sum;
            float  avg_luma     = luminance(neighbor_avg);
            float  center_luma  = luminance(center_rad);
            float  max_luma     = max(avg_luma * 2.2f + 0.12f, 0.35f);
            if (center_luma > max_luma)
            {
                center_rad *= max_luma / max(center_luma, FLT_MIN);
            }
        }

        float3 rad_sum    = center_rad + neighbor_rad_sum;
        float  open_sum   = (center_dist >= (rt_gi_max_trace_dist * 0.99f) ? 1.0f : 0.0f) + neighbor_open_sum;
        float  weight_sum = 1.0f + neighbor_w_sum;

        gs_rad[lane] = float4(rad_sum / weight_sum, open_sum / weight_sum);
    }

    GroupMemoryBarrierWithGroupSync();

    // 2. cosine-weighted irradiance convolution into 6x6 interior ([1..6] x [1..6])
    bool is_interior = local_id.x >= 1u && local_id.x <= 6u && local_id.y >= 1u && local_id.y <= 6u;
    if (is_interior)
    {
        float2 out_oct = ((float2(local_id.xy - 1u) + 0.5f) / float(rt_gi_irrad_inner)) * 2.0f - 1.0f;
        float3 n_out   = rt_gi_oct_decode(out_oct);

        float3 irrad_sum = 0.0f;
        float  open_sum  = 0.0f;
        float  w_sum     = 0.0f;

        [loop]
        for (uint k = 0u; k < 64u; k++)
        {
            float4 s = gs_rad[k];
            if (s.w < 0.0f)
                continue;

            float cos_w = max(dot(gs_dir[k], n_out), 0.0f) * gs_solid[k];
            if (cos_w <= 0.0f)
                continue;

            irrad_sum += s.rgb * cos_w;
            open_sum  += s.w * cos_w;
            w_sum     += cos_w;
        }

        float inv_w = w_sum > 1e-4f ? rcp(w_sum) : 0.0f;
        gs_irrad[local_id.y][local_id.x] = float4(irrad_sum * inv_w, open_sum * inv_w);
    }

    GroupMemoryBarrierWithGroupSync();

    // 3. fill 1-texel octahedral border by mirroring across edges/corners for seamless bilinear sampling
    if (!is_interior)
    {
        uint sx = local_id.x;
        uint sy = local_id.y;

        if (sx == 0u && sy == 0u)      { sx = 6u; sy = 6u; }
        else if (sx == 7u && sy == 7u) { sx = 1u; sy = 1u; }
        else if (sx == 0u && sy == 7u) { sx = 6u; sy = 1u; }
        else if (sx == 7u && sy == 0u) { sx = 1u; sy = 6u; }
        else if (sx == 0u)             { sx = 1u; sy = 7u - sy; }
        else if (sx == 7u)             { sx = 6u; sy = 7u - sy; }
        else if (sy == 0u)             { sy = 1u; sx = 7u - sx; }
        else if (sy == 7u)             { sy = 6u; sx = 7u - sx; }

        gs_irrad[local_id.y][local_id.x] = gs_irrad[sy][sx];
    }

    GroupMemoryBarrierWithGroupSync();

    tex_uav[atlas_px] = validate_output(gs_irrad[local_id.y][local_id.x]);

    // 4. amortized multi-bounce feedback: write this probe's true hemisphere irradiance back into the shared radiance cache
    if (local_id.x == 0u && local_id.y == 0u && ((probe_index + buffer_frame.frame) & 3u) == 0u)
    {
        float2 p_oct = rt_gi_oct_encode(probe.normal);
        uint2  p_idx = clamp(uint2(floor((p_oct * 0.5f + 0.5f) * float(rt_gi_irrad_inner))) + 1u, uint2(1u, 1u), uint2(6u, 6u));
        float4 p_irr = gs_irrad[p_idx.y][p_idx.x];
        float3 jitter = float3(rt_gi_r2(buffer_frame.frame + probe_index), 0.5f) - 0.5f;
        radiance_cache_update_bounced(probe.position, probe.normal, jitter, p_irr.rgb, p_irr.a);
    }
}
