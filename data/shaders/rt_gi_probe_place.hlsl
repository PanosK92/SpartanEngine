/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================
#include "common.hlsl"
#include "rt_gi_common.hlsl"
//=============================

// phase 0: place one uniform probe per 16x16 screen tile (with temporal r2 sub-tile jitter)
//          and zero the adaptive lookup grid + allocator counter
// phase 1: inspect 8x8 sub-tiles and allocate adaptive probes where the 2x2 uniform probes
//          cannot explain the surface (depth edges, thin geometry, corners, indoor frames)

RtGiProbe rt_gi_make_probe_at_pixel(uint2 pixel, float2 full_resolution)
{
    RtGiProbe probe;
    probe.position      = 0.0f;
    probe.depth         = 0.0f;
    probe.normal        = float3(0.0f, 1.0f, 0.0f);
    probe.screen_packed = rt_gi_probe_invalid;

    float2 uv    = (float2(pixel) + 0.5f) / full_resolution;
    float  depth = tex_depth.Load(int3(pixel, 0)).r;
    if (depth <= 0.0f)
        return probe;

    uint2  normal_packed = tex_normal[pixel];
    float3 geo_normal    = gbuffer_unpack_geometric_normal(normal_packed);
    float3 normal        = dot(geo_normal, geo_normal) > 0.25f ? geo_normal : gbuffer_unpack_normal(normal_packed);
    if (dot(normal, normal) < 1e-4f)
        return probe;

    probe.position      = get_position(depth, render_uv_to_screen_uv(uv));
    probe.depth         = depth;
    float3 to_camera    = get_camera_position() - probe.position;
    if (dot(normal, to_camera) < 0.0f)
    {
        normal = -normal;
    }
    probe.normal        = normalize(normal);
    probe.screen_packed = rt_gi_pack_pixel(pixel);
    return probe;
}

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint grid_w       = pass_uint(pass_rt_gi::grid_width);
    uint grid_h       = pass_uint(pass_rt_gi::grid_height);
    uint max_adaptive = pass_uint(pass_rt_gi::max_adaptive_probes);
    uint phase        = pass_uint(pass_rt_gi::phase);

    float2 full_resolution;
    tex_depth.GetDimensions(full_resolution.x, full_resolution.y);
    uint2 active_res = max(uint2(floor(full_resolution * buffer_frame.resolution_scale)), uint2(1u, 1u));

    if (phase == 0u)
    {
        if (thread_id.x == 0u && thread_id.y == 0u)
        {
            rt_gi_adaptive_grid[0] = 0u;
        }

        if (thread_id.x >= grid_w || thread_id.y >= grid_h)
            return;

        // clear the 4 adaptive 8x8 slots belonging to this 16x16 tile
        uint sub_w = grid_w * 2u;
        uint2 sub_base = thread_id.xy * 2u;
        rt_gi_adaptive_grid[1u + (sub_base.y + 0u) * sub_w + (sub_base.x + 0u)] = 0u;
        rt_gi_adaptive_grid[1u + (sub_base.y + 0u) * sub_w + (sub_base.x + 1u)] = 0u;
        rt_gi_adaptive_grid[1u + (sub_base.y + 1u) * sub_w + (sub_base.x + 0u)] = 0u;
        rt_gi_adaptive_grid[1u + (sub_base.y + 1u) * sub_w + (sub_base.x + 1u)] = 0u;

        // anchor probes near tile center with a tight 4-frame bayer offset (+/-2 px) so probes do not jump
        // wildly across edges/crevices every frame while still breaking up any grid aliasing over time
        static const uint2 k_uniform_offsets[4] = { uint2(6, 6), uint2(10, 10), uint2(10, 6), uint2(6, 10) };
        uint   tile_index = thread_id.y * grid_w + thread_id.x;
        uint   phase_idx  = (buffer_frame.frame + (thread_id.x & 1u) + ((thread_id.y & 1u) << 1u)) & 3u;
        uint2  pixel      = min(thread_id.xy * rt_gi_tile_size + k_uniform_offsets[phase_idx], active_res - 1u);

        RtGiProbe probe = rt_gi_make_probe_at_pixel(pixel, full_resolution);

        // if the jittered pixel landed on sky, try tile center and corners so thin silhouettes still get a probe
        if (!rt_gi_probe_is_valid(probe))
        {
            static const uint2 fallbacks[4] = { uint2(8, 8), uint2(4, 4), uint2(12, 12), uint2(4, 12) };
            [unroll]
            for (uint f = 0u; f < 4u; f++)
            {
                uint2 p = min(thread_id.xy * rt_gi_tile_size + fallbacks[f], active_res - 1u);
                probe   = rt_gi_make_probe_at_pixel(p, full_resolution);
                if (rt_gi_probe_is_valid(probe))
                    break;
            }
        }

        rt_gi_probes[tile_index] = probe;
        return;
    }

    // phase 1: adaptive 8x8 probe placement
    uint sub_w = grid_w * 2u;
    uint sub_h = grid_h * 2u;
    if (thread_id.x >= sub_w || thread_id.y >= sub_h)
        return;

    uint2 sub_origin = thread_id.xy * rt_gi_adaptive_size;
    if (any(sub_origin >= active_res))
        return;

    static const uint2 k_adaptive_offsets[4] = { uint2(3, 3), uint2(5, 5), uint2(5, 3), uint2(3, 5) };
    uint  sub_index = thread_id.y * sub_w + thread_id.x;
    uint  phase_idx = (buffer_frame.frame + (thread_id.x & 1u) + ((thread_id.y & 1u) << 1u)) & 3u;
    uint2 pixel     = min(sub_origin + k_adaptive_offsets[phase_idx], active_res - 1u);

    RtGiProbe candidate = rt_gi_make_probe_at_pixel(pixel, full_resolution);
    if (!rt_gi_probe_is_valid(candidate))
        return;

    // test whether the surrounding 2x2 uniform probes already explain this surface well
    float2 probe_coord = (float2(pixel) + 0.5f) / float(rt_gi_tile_size) - 0.5f;
    int2   base_tile   = int2(floor(probe_coord));
    float  cam_dist    = length(candidate.position - get_camera_position());
    float  best_weight = 0.0f;

    [unroll]
    for (int dy = 0; dy <= 1; dy++)
    {
        [unroll]
        for (int dx = 0; dx <= 1; dx++)
        {
            int2 tc = clamp(base_tile + int2(dx, dy), int2(0, 0), int2(int(grid_w) - 1, int(grid_h) - 1));
            RtGiProbe p = rt_gi_probes[uint(tc.y) * grid_w + uint(tc.x)];
            best_weight = max(best_weight, rt_gi_probe_bilateral_weight(candidate.position, candidate.normal, cam_dist, p));
        }
    }

    // only spend an adaptive probe when none of the 2x2 uniform probes is a strong bilateral match
    if (best_weight < 0.25f)
    {
        uint slot;
        InterlockedAdd(rt_gi_adaptive_grid[0], 1u, slot);
        if (slot < max_adaptive)
        {
            uint uniform_count = grid_w * grid_h;
            rt_gi_probes[uniform_count + slot]  = candidate;
            rt_gi_adaptive_grid[1u + sub_index] = slot + 1u; // 1-based offset into adaptive pool
        }
    }
}
