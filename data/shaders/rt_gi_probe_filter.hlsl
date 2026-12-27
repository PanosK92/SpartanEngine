/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_RT_GI
//= INCLUDES ==================
#include "common.hlsl"
#include "common_radiance_cache.hlsl"
#include "rt_gi_common.hlsl"
//=============================

// lumen-style multi-pass screen probe filtering & 3rd-order sh irradiance conversion:
//   phase 0: 9-tap (3x3) hit-distance-clamped parallax spatial filter + smooth firefly attenuation
//   phase 1: 5-tap cross hit-distance-clamped parallax spatial filter (ping-pong)
//   phase 2: 5-tap cross hit-distance-clamped parallax spatial filter (7x7+ binomial gaussian footprint across 3 passes)
//   phase 3: exact 3rd-order spherical harmonics (sh3) band-limited irradiance conversion + world radiance cache update
//     texel (0, 0)           = exact unbiased E / PI for probe.normal
//     interior [1..6]x[1..6] = sh3-convolved tangent-space upper-hemisphere irradiance for normal-mapped surfaces

// The 64 directions of one probe share the same spatial neighbors. There
// are at most eight uniform taps and eight adaptive taps.
struct RtGiFilterTap
{
    float3 position;
    float  weight;
    float3 normal;
    float  alignment;
    float3 tangent;
    float3 bitangent;
    uint2  origin;
};

groupshared RtGiFilterTap gs_filter_taps[16];
groupshared float4 gs_rad[64];
groupshared float  gs_luma[64];
groupshared float  gs_weighted_basis[64][9];
groupshared float  gs_solid_w[64];
groupshared float3 gs_sh[9];
groupshared float4 gs_exact_irrad;
groupshared float3 gs_seed;
groupshared float4 gs_irrad[8][8];

// real orthonormal 3rd-order spherical harmonics basis for unit vector v
void rt_gi_sh3_basis(float3 v, out float y[9])
{
    y[0] = 0.28209479f;
    y[1] = 0.48860251f * v.y;
    y[2] = 0.48860251f * v.z;
    y[3] = 0.48860251f * v.x;
    y[4] = 1.09254843f * v.x * v.y;
    y[5] = 1.09254843f * v.y * v.z;
    y[6] = 0.31539157f * (3.0f * v.z * v.z - 1.0f);
    y[7] = 1.09254843f * v.x * v.z;
    y[8] = 0.54627422f * (v.x * v.x - v.y * v.y);
}

// evaluate lambertian diffuse-convolved sh3 irradiance E(n)/PI (ramamoorthi-hanrahan zonal harmonics: 1, 2/3, 1/4)
float3 rt_gi_sh3_eval_irradiance(float3 n_local)
{
    float y[9];
    rt_gi_sh3_basis(n_local, y);

    float3 e = gs_sh[0] * y[0];
    e += (2.0f / 3.0f) * (gs_sh[1] * y[1] + gs_sh[2] * y[2] + gs_sh[3] * y[3]);
    e += 0.25f         * (gs_sh[4] * y[4] + gs_sh[5] * y[5] + gs_sh[6] * y[6] + gs_sh[7] * y[7] + gs_sh[8] * y[8]);
    return max(e, 0.0f);
}

[numthreads(8, 8, 1)]
void main_cs(uint3 group_id : SV_GroupID, uint3 local_id : SV_GroupThreadID)
{
    uint grid_w         = pass_uint(pass_rt_gi::grid_width);
    uint grid_h         = pass_uint(pass_rt_gi::grid_height);
    uint max_adaptive   = pass_uint(pass_rt_gi::max_adaptive_probes);
    uint atlas_probes_x = pass_uint(pass_rt_gi::atlas_probes_x);
    uint phase          = pass_uint(pass_rt_gi::phase);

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

    float3 basis_t, basis_b;
    rt_gi_build_basis(probe.normal, basis_t, basis_b);

    uint   lane        = local_id.y * 8u + local_id.x;
    float2 uv01        = (float2(local_id.xy) + 0.5f) / float(rt_gi_oct_res);
    float3 dir         = rt_gi_hemi_decode(uv01, basis_t, basis_b, probe.normal);
    float4 center_s    = tex[atlas_px];
    float3 center_rad  = max(center_s.rgb, 0.0f);
    float  center_dist = abs(center_s.a);

    // phases 0, 1, 2: sequential binomial parallax spatial filtering with hit-distance clamping (preserves contact shadows)
    if (phase < 3u)
    {
        float2 atlas_res;
        tex.GetDimensions(atlas_res.x, atlas_res.y);
        float2 inv_atlas_res = rcp(atlas_res);

        float  cam_dist   = max(length(probe.position - get_camera_position()), 0.25f);
        float  dist_tol   = max(0.65f, cam_dist * 0.16f);
        float3 hit_pos    = probe.position + dir * center_dist;
        uint2  probe_px   = rt_gi_unpack_pixel(probe.screen_packed);
        int2   probe_tile = int2(probe_px / rt_gi_tile_size);

        // lumen SpatialFilterMaxRadianceHitAngle: smooths coplanar probe variance while stopping across near occluders
        float max_hit_angle     = lerp(0.18f, 0.42f, saturate((center_dist - 0.25f) / 1.80f));
        float inv_max_hit_angle = rcp(max_hit_angle);

        static const int2 k_offsets_9[8] =
        {
            int2(-1,  0), int2( 1,  0), int2( 0, -1), int2( 0,  1),
            int2(-1, -1), int2( 1, -1), int2(-1,  1), int2( 1,  1)
        };

        uint   tap_count   = (phase == 0u) ? 8u : 4u;
        bool   is_adaptive = (probe_index >= uniform_count);
        uint   total_taps  = is_adaptive ? (tap_count * 2u) : tap_count;
        int2   sub_tile    = int2(probe_px / rt_gi_adaptive_size);
        int    sub_w       = int(grid_w * 2u);
        int    sub_h       = int(grid_h * 2u);

        float3 rad_sum      = center_rad;
        float  w_sum        = 1.0f;
        uint   sample_count = 1u;

        float  max1_luma = luminance(center_rad);
        float3 max1_rad  = center_rad;
        float  max1_w    = 1.0f;

        // One lane per candidate. Rejected taps have zero weight.
        for (uint ti = lane; ti < total_taps; ti += 64u)
        {
            gs_filter_taps[ti].weight = 0.0f;
            uint n_idx = rt_gi_probe_invalid;
            uint dir_i = ti < tap_count ? ti : (ti - tap_count);
            if (ti < tap_count)
            {
                int2 nt = probe_tile + k_offsets_9[dir_i];
                if (nt.x < 0 || nt.y < 0 || nt.x >= int(grid_w) || nt.y >= int(grid_h))
                    continue;
                n_idx = uint(nt.y) * grid_w + uint(nt.x);
            }
            else
            {
                // adaptive probes filter against neighboring 8x8 adaptive probes on the same detail surface
                int2 st = sub_tile + k_offsets_9[dir_i];
                if (st.x < 0 || st.y < 0 || st.x >= sub_w || st.y >= sub_h)
                    continue;
                uint slot = rt_gi_adaptive_grid[1u + uint(st.y) * uint(sub_w) + uint(st.x)];
                if (slot == 0u || slot > max_adaptive)
                    continue;
                n_idx = uniform_count + (slot - 1u);
            }

            if (n_idx == probe_index)
                continue;

            RtGiProbe np = rt_gi_probes[n_idx];
            if (!rt_gi_probe_is_valid(np))
                continue;

            float n_dot = dot(probe.normal, np.normal);
            if (n_dot <= 0.78f)
                continue;

            // lumen symmetric plane-distance weight: exp2(-1000 * (plane_err / depth)^2)
            float3 diff      = probe.position - np.position;
            float  dist      = length(diff);
            float  plane_err = max(abs(dot(diff, probe.normal)), abs(dot(diff, np.normal)));
            float  rel_plane = plane_err / cam_dist;
            float  w_plane   = exp2(-1000.0f * rel_plane * rel_plane) * rt_gi_coplanar(plane_err, max(0.015f, cam_dist * 0.005f), 0.10f);
            float  w_dist    = exp2(-dist * rcp(dist_tol));
            float  w_diag    = (dir_i >= 4u) ? 0.70f : 1.0f;
            float  w_geom    = w_diag * w_plane * w_dist * pow(saturate(n_dot), 6.0f);
            if (w_geom < 0.02f)
                continue;

            RtGiFilterTap tap;
            tap.position  = np.position;
            tap.weight    = w_geom;
            tap.normal    = np.normal;
            tap.alignment = n_dot;
            tap.origin    = rt_gi_probe_atlas_origin(n_idx, atlas_probes_x);
            rt_gi_build_basis(np.normal, tap.tangent, tap.bitangent);
            gs_filter_taps[ti] = tap;
        }
        GroupMemoryBarrierWithGroupSync();

        // Preserve the accumulation order and per-direction parallax correction.
        [loop]
        for (uint ti = 0u; ti < total_taps; ti++)
        {
            if (gs_filter_taps[ti].weight == 0.0f)
                continue;
            RtGiFilterTap tap = gs_filter_taps[ti];
            float4 n_sample;

            // zero-blur direct texel load for coplanar far rays, parallax tangent-frame lookup for curved/near geometry
            if (tap.alignment >= 0.995f && center_dist > 6.0f && rt_gi_same_basis(probe.normal, tap.normal))
            {
                n_sample = tex[tap.origin + local_id.xy];
            }
            else
            {
                float3 n_to_hit = hit_pos - tap.position;
                float  n_len    = length(n_to_hit);
                float3 n_dir    = (center_dist < rt_gi_max_hit_dist * 0.95f && n_len > 0.05f) ? (n_to_hit / n_len) : dir;
                if (dot(n_dir, tap.normal) <= 0.02f)
                    continue;

                float3 local_ndir = float3(dot(n_dir, tap.tangent), dot(n_dir, tap.bitangent), max(dot(n_dir, tap.normal), 0.0f));
                float  len_l      = length(local_ndir);
                local_ndir        = len_l > 1e-4f ? (local_ndir / len_l) : float3(0.0f, 0.0f, 1.0f);

                float2 n_uv01     = rt_gi_hemi_encode_local(local_ndir);
                float2 n_local_px = clamp(n_uv01 * float(rt_gi_oct_res), 0.5f, float(rt_gi_oct_res) - 0.5f);
                n_sample          = tex.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), (float2(tap.origin) + n_local_px) * inv_atlas_res, 0.0f);
            }

            float n_dist = abs(n_sample.a);
            if (n_dist <= 0.0f)
                continue;

            // lumen hit-distance-clamped parallax angle weight + occlusion-boundary distance ratio test:
            // prevents unshadowed rays from bleeding across shadow casters into shadowed neighbor probes
            float  clamped_n_dist = min(n_dist, center_dist);
            float3 n_hit_pos      = tap.position + dir * clamped_n_dist;
            float3 to_n_hit       = n_hit_pos - probe.position;
            float  to_n_len       = length(to_n_hit);
            float  cos_angle      = to_n_len > 1e-4f ? clamp(dot(to_n_hit, dir) / to_n_len, -1.0f, 1.0f) : 1.0f;
            float  angle          = acos(cos_angle);
            float  w_angle        = 1.0f - saturate(angle * inv_max_hit_angle);

            float  max_d          = max(max(center_dist, n_dist), 1e-3f);
            float  dist_ratio     = min(center_dist, n_dist) / max_d;
            float  near_occ       = 1.0f - saturate((min(center_dist, n_dist) - 8.0f) / 8.0f);
            float  w_occ          = lerp(1.0f, smoothstep(0.25f, 0.65f, dist_ratio), near_occ);

            float w = tap.weight * w_angle * w_occ;
            if (w < 0.01f)
                continue;

            float3 n_rad  = max(n_sample.rgb, 0.0f);
            float  n_luma = luminance(n_rad);

            rad_sum += n_rad * w;
            w_sum   += w;
            sample_count++;

            if (phase == 0u && n_luma > max1_luma)
            {
                max1_luma = n_luma;
                max1_rad  = n_rad;
                max1_w    = w;
            }
        }

        // smooth continuous firefly attenuation on pass 0 in exposure-aware paper-white units (no binary threshold popping)
        if (phase == 0u && sample_count >= 4u && (w_sum - max1_w) > 0.5f)
        {
            float  paper_white = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
            float  rem_w       = w_sum - max1_w;
            float3 rem_avg     = (rad_sum - max1_rad * max1_w) / rem_w;
            float  rem_luma    = luminance(rem_avg);
            float  trim        = smoothstep(rem_luma * 2.0f + paper_white * 0.15f, rem_luma * 3.5f + paper_white * 0.40f, max1_luma);
            // One probe can be the only one that sees a sunlit patch. Limit
            // its excess above the angular filter's floor without deleting the tap.
            float excess = saturate(1.0f - 4.0f / max(max1_luma, 1e-5f));
            rad_sum -= max1_rad * (max1_w * trim * excess);
        }

        float3 filtered_rad = max(rad_sum / max(w_sum, 1e-4f), 0.0f);
        tex_uav[atlas_px]   = validate_output(float4(filtered_rad, center_dist));
        return;
    }

    // phase 3: exact 3rd-order spherical harmonics (sh3) band-limited irradiance conversion
    // The average distance of alternating sky and wall hits is neither.
    // Integrate their observed sky fraction independently of parallax distance.
    float  seed_frames;
    float2 coverage    = rt_gi_unpack_coverage(tex2[atlas_px].rg, seed_frames);
    float  center_open = coverage.x;
    float3 local_d     = float3(dot(dir, basis_t), dot(dir, basis_b), max(dot(dir, probe.normal), 0.0f));
    float  len_ld      = length(local_d);
    local_d            = len_ld > 1e-4f ? (local_d / len_ld) : float3(0.0f, 0.0f, 1.0f);

    gs_luma[lane] = luminance(center_rad);
    // bounded solid-angle weight prevents grazing-angle noise blowup while preserving upper hemisphere solid angle 2*PI
    float solid_w = rcp(max(local_d.z, 0.22f));
    gs_solid_w[lane] = solid_w;

    // Project each direction once, then let each coefficient lane read its own weight.
    float basis[9];
    rt_gi_sh3_basis(local_d, basis);
    [unroll]
    for (uint i = 0u; i < 9u; i++)
        gs_weighted_basis[lane][i] = basis[i] * solid_w;

    GroupMemoryBarrierWithGroupSync();

    // 3x3 octahedron angular neighbor firefly suppression (lumen-style) so a single spiky emissive direction
    // inside a dark interior never causes surrounding matte surfaces to pulse
    float n_luma_sum = 0.0f;
    float n_cnt      = 0.0f;
    [unroll]
    for (int oy = -1; oy <= 1; oy++)
    {
        [unroll]
        for (int ox = -1; ox <= 1; ox++)
        {
            if (ox == 0 && oy == 0)
                continue;
            int2 oc = clamp(int2(local_id.xy) + int2(ox, oy), int2(0, 0), int2(7, 7));
            n_luma_sum += gs_luma[uint(oc.y) * 8u + uint(oc.x)];
            n_cnt      += 1.0f;
        }
    }
    float  paper_white = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
    float  ang_mean    = n_luma_sum / max(n_cnt, 1.0f);
    // neighbor-relative angular cap: multi-cell windows have high ang_mean and pass at full daylight energy,
    // while isolated 1-cell bulb/LED/1-over-r2 spikes surrounded by dark walls are suppressed cleanly
    float  ang_cap     = min(6.0f, max(ang_mean * 3.5f + paper_white * 0.30f, paper_white * 0.90f));
    // Keep reflected sunlight up to the white diffuse response. Sky and
    // emissive rays have separate limits and do not contribute to this allowance.
    float surface_fraction = saturate(1.0f - coverage.x - coverage.y);
    float daylight = 0.0f;
    if (buffer_frame.cluster_light_count > 0u && (light_parameters[0].flags & 1u) != 0u)
        daylight = luminance(get_sun_radiance()) * INV_PI;
    ang_cap = max(ang_cap, max(4.0f * (1.0f - center_open), daylight * surface_fraction));
    float3 clamped_r = rt_gi_compress_radiance(center_rad, ang_cap, ang_cap);

    gs_rad[lane] = float4(clamped_r, center_open);

    GroupMemoryBarrierWithGroupSync();

    // project 64 upper-hemisphere cells onto 9 orthonormal sh3 coefficients (lanes 0..8 run in parallel)
    if (lane < 9u)
    {
        float w_norm_sum = 0.0f;
        [unroll]
        for (uint j = 0u; j < 64u; j++)
        {
            w_norm_sum += gs_solid_w[j];
        }
        float dw_scale = PI2 / max(w_norm_sum, 1e-4f);

        float3 sh_acc = 0.0f;
        [loop]
        for (uint k = 0u; k < 64u; k++)
        {
            sh_acc += gs_rad[k].rgb * (gs_weighted_basis[k][lane] * dw_scale);
        }
        gs_sh[lane] = sh_acc;
    }

    // exact unbiased E / PI for probe.normal (used to match SH3 scale and update world radiance cache)
    if (lane == 9u)
    {
        float3 sum_rad  = 0.0f;
        float  sum_open = 0.0f;
        [loop]
        for (uint k = 0u; k < 64u; k++)
        {
            sum_rad  += gs_rad[k].rgb;
            sum_open += gs_rad[k].w;
        }
        gs_exact_irrad = float4(sum_rad * (1.0f / 64.0f), sum_open * (1.0f / 64.0f));
    }

    // A probe that has just appeared holds one noisy ray per direction. The world cache already
    // knows how bright a surface seen before is, so take the level from there and keep the
    // directional shape of the rays until the probe has gathered its own history.
    if (lane == 10u)
    {
        gs_seed = -1.0f;
        if (seed_frames > 0.0f)
        {
            uint2  seed_px = rt_gi_unpack_pixel(probe.screen_packed);
            float2 seed_res;
            tex_depth.GetDimensions(seed_res.x, seed_res.y);
            radiance_cache_ride(radiance_cache_receiver_rides(seed_px, probe.position, render_uv_to_screen_uv((float2(seed_px) + 0.5f) / seed_res)));
            float  cache_conf, cache_open;
            float3 cache_direct;
            float3 cached = radiance_cache_lookup_filtered(probe.position, probe.normal, 0.0f, cache_conf, cache_open, cache_direct);
            radiance_cache_ride(false);
            if (cache_conf > 0.1f)
                gs_seed = cached;
            gs_solid_w[lane] = 0.85f * smoothstep(0.1f, 0.6f, cache_conf) * saturate(seed_frames * rcp(rt_gi_seed_frames));
        }
    }

    GroupMemoryBarrierWithGroupSync();

    // compute band-limited sh3 diffuse irradiance in [1..6] x [1..6] for normal-mapped and curved surfaces
    bool is_interior = local_id.x >= 1u && local_id.x <= 6u && local_id.y >= 1u && local_id.y <= 6u;
    if (is_interior)
    {
        float2 out_uv01 = (float2(local_id.xy - 1u) + 0.5f) / float(rt_gi_irrad_inner);
        float2 disk     = rt_gi_concentric_disk(out_uv01 * 2.0f - 1.0f);
        float  r2       = min(dot(disk, disk), 0.9995f);
        float3 n_local  = normalize(float3(disk.x, disk.y, sqrt(max(1.0f - r2, 1e-4f))));

        gs_irrad[local_id.y][local_id.x] = float4(rt_gi_sh3_eval_irradiance(n_local), gs_exact_irrad.a);
    }

    GroupMemoryBarrierWithGroupSync();

    // The probe normal lands between four texels. Match their bilinear RGB
    // average to the cosine-weighted mean without changing each channel's angular shape.
    float3 center = (gs_irrad[3][3].rgb + gs_irrad[3][4].rgb + gs_irrad[4][3].rgb + gs_irrad[4][4].rgb) * 0.25f;
    float3 scale  = clamp(gs_exact_irrad.rgb / max(center, 1e-20f), 0.75f, 1.35f);

    if (gs_seed.x >= 0.0f)
    {
        float3 target = lerp(gs_exact_irrad.rgb, gs_seed, gs_solid_w[10]);
        scale        *= clamp(target / max(gs_exact_irrad.rgb, 1e-6f), 0.2f, 5.0f);
    }

    // Clamp border texels to the same corrected values as the interior.
    uint sx = clamp(local_id.x, 1u, 6u);
    uint sy = clamp(local_id.y, 1u, 6u);
    tex_uav[atlas_px] = validate_output(float4(gs_irrad[sy][sx].rgb * scale, gs_exact_irrad.a));

    // multi-bounce feedback: smoothly jittered uniform-probe irradiance write into the world radiance cache so all
    // visible 0.25m floor/wall/ceiling cells converge cleanly from 3-pass filtered probes instead of noisy 1-spp rays
    if (local_id.x == 0u && local_id.y == 0u && probe_index < uniform_count)
    {
        uint2 probe_tile = rt_gi_unpack_pixel(probe.screen_packed) / rt_gi_tile_size;
        if (((probe_tile.x + probe_tile.y + buffer_frame.frame) & 1u) == 0u)
        {
            float2 j2     = (rt_gi_r2(probe_tile.x * 37u + probe_tile.y * 17u + buffer_frame.frame) - 0.5f) * 0.5f;
            float3 jitter = basis_t * j2.x + basis_b * j2.y;
            radiance_cache_update_bounced(probe.position, probe.normal, jitter, gs_exact_irrad.rgb, gs_exact_irrad.a);

            // Rays inside a moving cabin read cells that travel with it. The world
            // cells above still serve passes that do not track the receiver.
            uint2  probe_px = rt_gi_unpack_pixel(probe.screen_packed);
            float2 full_res;
            tex_depth.GetDimensions(full_res.x, full_res.y);
            if (radiance_cache_receiver_rides(probe_px, probe.position, render_uv_to_screen_uv((float2(probe_px) + 0.5f) / full_res)))
            {
                radiance_cache_ride(true);
                radiance_cache_update_bounced(probe.position, probe.normal, jitter, gs_exact_irrad.rgb, gs_exact_irrad.a);
                radiance_cache_ride(false);
            }
        }
    }
}
