/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_RT_GI
//= INCLUDES ==================
#include "common.hlsl"
#include "rt_gi_common.hlsl"
//=============================

// phase 0: place one uniform probe per 16x16 screen tile, preserve the previous
//          adaptive lookup and clear the current grid + allocator counter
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
    float3 normal        = rt_gi_guide(normal_packed);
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

groupshared uint candidate_mask[2];
groupshared uint group_base;

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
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
        if (thread_id.x >= grid_w || thread_id.y >= grid_h)
            return;

        uint capacity, stride;
        rt_gi_adaptive_grid.GetDimensions(capacity, stride);
        uint grid_size = grid_w * grid_h * 4u;
        bool keep_grid = capacity >= 1u + grid_size * 2u + 2u;
        if (thread_id.x == 0u && thread_id.y == 0u)
        {
            // An even split starves the few blocks that hold an edge while the rest of the budget
            // idles. Let every block take more until the pool is two thirds full. One step adds at
            // most a quarter of the pool, so raising and lowering never chase each other.
            if (capacity >= 1u + grid_size * 2u + 3u)
            {
                uint used  = rt_gi_adaptive_grid[0];
                uint share = clamp(rt_gi_adaptive_grid[capacity - 3u], 4u, 64u);
                if (used * 3u <= max_adaptive * 2u)
                    share = min(share + 1u, 64u);
                else if (used * 20u > max_adaptive * 19u)
                    share = max(share * 3u / 4u, 4u);
                rt_gi_adaptive_grid[capacity - 3u] = share;
            }
            rt_gi_adaptive_grid[0] = 0u;
            if (keep_grid)
            {
                // The last two words have fixed addresses even when dynamic resolution changes.
                rt_gi_adaptive_grid[capacity - 2u] = rt_gi_adaptive_grid[capacity - 1u];
                rt_gi_adaptive_grid[capacity - 1u] = rt_gi_pack_pixel(uint2(grid_w, grid_h));
            }
        }

        // Each uniform tile owns four disjoint slots. Phase 1 repopulates them.
        uint sub_w = grid_w * 2u;
        uint2 sub_base = thread_id.xy * 2u;
        [unroll]
        for (uint i = 0u; i < 4u; ++i)
        {
            uint index = 1u + (sub_base.y + (i >> 1u)) * sub_w + sub_base.x + (i & 1u);
            if (keep_grid)
                rt_gi_adaptive_grid[grid_size + index] = rt_gi_adaptive_grid[index];
            rt_gi_adaptive_grid[index] = 0u;
        }

        // fixed tile center placement keeps probes spatially stationary across frames (zero lattice boiling in motion)
        uint  tile_index = thread_id.y * grid_w + thread_id.x;
        uint  half_tile  = rt_gi_tile_size / 2u;
        uint  q1         = max(rt_gi_tile_size / 4u, 1u);
        uint  q3         = min(rt_gi_tile_size - q1, rt_gi_tile_size - 1u);
        uint2 pixel      = min(thread_id.xy * rt_gi_tile_size + uint2(half_tile, half_tile), active_res - 1u);

        RtGiProbe probe = rt_gi_make_probe_at_pixel(pixel, full_resolution);

        // if tile center landed on sky, try deterministic corners so thin silhouettes still get a probe
        if (!rt_gi_probe_is_valid(probe))
        {
            uint2 fallbacks[4] = { uint2(q1, q1), uint2(q3, q3), uint2(q1, q3), uint2(q3, q1) };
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

    // Partition the budget before allocating slots. Dense canopies can request
    // more probes than fit, so GPU scheduling must not decide which leaves win.
    uint sub_w = grid_w * 2u;
    uint sub_h = grid_h * 2u;
    uint2 sub_origin = thread_id.xy * rt_gi_adaptive_size;
    uint  sub_index = thread_id.y * sub_w + thread_id.x;
    uint  half_sub  = rt_gi_adaptive_size / 2u;
    uint  near_sub  = max(rt_gi_adaptive_size / 8u, 1u);
    uint  far_sub   = rt_gi_adaptive_size - 1u - near_sub;

    // The center alone misses a ledge narrower than the sub-tile, and which stretches of it get
    // a probe then changes with every camera move. Take the first pixel the uniform probes cannot
    // explain, in a fixed order so a still view keeps its choice.
    const uint2 offsets[5] = { uint2(half_sub, half_sub), uint2(near_sub, near_sub), uint2(far_sub, far_sub),
                               uint2(far_sub, near_sub), uint2(near_sub, far_sub) };
    RtGiProbe candidate = (RtGiProbe)0;
    float best_weight   = 1.0f;
    [loop]
    for (uint c = 0u; c < 5u && best_weight >= 0.05f; c++)
    {
        uint2 pixel    = min(sub_origin + offsets[c], active_res - 1u);
        RtGiProbe test = rt_gi_make_probe_at_pixel(pixel, full_resolution);
        if (!rt_gi_probe_is_valid(test))
            continue;

        // test whether the surrounding 2x2 uniform probes already explain this surface well
        float2 probe_coord = (float2(pixel) + 0.5f) / float(rt_gi_tile_size) - 0.5f;
        int2   base_tile   = int2(floor(probe_coord));
        float2 frac_tile   = probe_coord - float2(base_tile);
        float  cam_dist    = length(test.position - get_camera_position());
        float  explained   = 0.0f;
        [unroll]
        for (uint i = 0u; i < 4u; i++)
        {
            int2 tc     = clamp(base_tile + int2(i & 1u, i >> 1u), int2(0, 0), int2(int(grid_w) - 1, int(grid_h) - 1));
            RtGiProbe p = rt_gi_probes[uint(tc.y) * grid_w + uint(tc.x)];
            // Weigh them as the resolve does. A good probe at the far end of its tile counts for little there.
            float w_bi  = ((i & 1u) != 0u ? frac_tile.x : 1.0f - frac_tile.x) * ((i >> 1u) != 0u ? frac_tile.y : 1.0f - frac_tile.y);
            explained  += w_bi * rt_gi_probe_bilateral_weight(test.position, test.normal, cam_dist, p);
        }
        if (explained < 0.05f)
        {
            candidate   = test;
            best_weight = explained;
        }
    }

    uint groups_x = (sub_w + 7u) / 8u;
    uint group_count = groups_x * ((sub_h + 7u) / 8u);
    uint index = group.y * groups_x + group.x;
    uint quota = max_adaptive / group_count + (index < max_adaptive % group_count ? 1u : 0u);
    uint capacity_words, stride_words;
    rt_gi_adaptive_grid.GetDimensions(capacity_words, stride_words);
    if (capacity_words >= 1u + grid_w * grid_h * 8u + 3u)
        quota = max(quota, min(rt_gi_adaptive_grid[capacity_words - 3u], 64u));
    // A fixed permutation spreads the first choices across the tile. Every
    // lane, including padding at the viewport boundary, reaches all barriers.
    uint priority = ((lane * 37u) ^ pcg_hash(index)) & 63u;
    uint word = priority >> 5u;
    uint bit = 1u << (priority & 31u);
    bool wanted = all(sub_origin < active_res) && rt_gi_probe_is_valid(candidate) && best_weight < 0.05f;
    if (lane < 2u)
        candidate_mask[lane] = 0u;
    GroupMemoryBarrierWithGroupSync();
    if (wanted)
        InterlockedOr(candidate_mask[word], bit);
    GroupMemoryBarrierWithGroupSync();

    // The global atomic only packs the selected probes. The grid, not the slot
    // number, identifies each one.
    if (lane == 0u)
    {
        uint count = min(quota, countbits(candidate_mask[0]) + countbits(candidate_mask[1]));
        uint base;
        InterlockedAdd(rt_gi_adaptive_grid[0], count, base);
        group_base = base;
    }
    GroupMemoryBarrierWithGroupSync();
    uint rank = countbits(candidate_mask[word] & (bit - 1u)) + (word != 0u ? countbits(candidate_mask[0]) : 0u);
    if (wanted && rank < quota)
    {
        uint slot = group_base + rank;
        if (slot < max_adaptive)
        {
            rt_gi_probes[grid_w * grid_h + slot] = candidate;
            rt_gi_adaptive_grid[1u + sub_index] = slot + 1u;
        }
    }
}
