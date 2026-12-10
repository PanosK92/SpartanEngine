/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================
#include "common.hlsl"
#include "common_culling.hlsl"
//============================

// gpu-driven meshlet cull, phase b of the two-phase cull, dispatched indirect with one workgroup per instance that survived phase a (instance_cull.hlsl)
// each workgroup rebuilds its instance's world transform once into groupshared then expands that instance's meshlets across its threads
// per meshlet: sphere side-frustum, cone backface (sqrt-free), hi-z via analytical sphere projection, skinned instances keep every meshlet since deformation invalidates the static bounds
// survivors are wave-aggregated into meshlet_instances and triangle_dispatch_args.group_count_x is bumped by the same amount in lockstep
// when f4_value.z > 0 the mesh path splits opaque into [0..) / args[0] and alpha into [cap/2..) / args[1]
// flags bit 0 skinned, bit 1 per_instance, bit 3 two_sided, bit 4 alpha-tested
//
// the old single-phase kernel emitted one task per (meshlet x instance) which exploded into millions of threads for consolidated forest entities
// the instance prepass collapses that to one workgroup per visible instance, only the meshlets of survivors are ever projected here
// frustum + hi-z helpers live in common_culling.hlsl
// early cull: tex is last frame's hi-z, late cull: tex is this frame's early depth hi-z and tex2 last frame's,
// the late cull replays the early test so it appends exactly the meshlets the early cull did not draw

// signed-byte cone unpack, dxc lowers this to a single byte_address load and four shifts
int4 unpack_cone_axis_cutoff(uint packed)
{
    int4 v = int4(packed << 24, packed << 16, packed << 8, packed);
    return v >> 24;
}

// phase b of the two-phase gpu cull, dispatched indirect with one workgroup per surviving instance from phase a
// the workgroup rebuilds that instance's world transform once into groupshared then expands its meshlets across the
// threads, running per-meshlet side-frustum + backface cone + analytical hi-z and wave-compacting survivors into
// meshlet_instances while bumping triangle_dispatch_args.group_count_x
// the heavy per-(meshlet x instance) cull-task explosion of the old single-phase path is gone, only the meshlets of
// the instances phase a kept are ever touched here
groupshared uint     gs_draw_index;
groupshared uint     gs_instance_index;
groupshared DrawData gs_draw;
groupshared float4x4 gs_world;
groupshared float    gs_scale_max;
groupshared bool     gs_cone_safe;
groupshared bool     gs_skinned;
groupshared bool     gs_skip_hiz;
groupshared bool     gs_drawn_early;
groupshared bool     gs_two_sided;
groupshared bool     gs_is_alpha;
groupshared bool     gs_wind;
groupshared uint     gs_wind_slot;
groupshared uint     gs_meshlet_offset;
groupshared uint     gs_meshlet_count;

[numthreads(64, 1, 1)]
void main_cs(uint3 group_id : SV_GroupID, uint3 group_thread_id : SV_GroupThreadID)
{
    uint surv_index = group_id.x;
    uint lid        = group_thread_id.x;

    float max_mip_level         = pass_float(pass_indirect_cull::max_hiz_mip);
    uint  max_meshlet_instances = pass_uint(pass_indirect_cull::max_meshlet_instances);
    bool  split_opaque_alpha    = pass_bool(pass_indirect_cull::split_opaque_alpha);
    uint  region_cap            = max_meshlet_instances / 2u;
    uint  wind_cache_limit      = min(pass_uint(pass_indirect_cull::wind_cache_limit), TREE_WIND_CACHE_CAPACITY);
    bool  late                  = pass_bool(pass_indirect_cull::late);
    bool  history_hiz           = pass_bool(pass_indirect_cull::history_hiz);
    float depth_bias            = pass_float(pass_indirect_cull::hiz_depth_bias);

    // wave-uniform, the compiler scalarizes the plane extraction across the wave
    float4 plane_l, plane_r, plane_b, plane_t;
    get_frustum_side_planes(plane_l, plane_r, plane_b, plane_t);

    SurvivingInstance si = surviving_instances[surv_index];
    bool split_meshlets = (si.draw_index & survivor_split_draw) != 0u;
    si.draw_index &= ~survivor_split_draw;

    // header load, one thread rebuilds the per-instance state into groupshared, all threads consume after the barrier
    if (lid == 0 && (split_meshlets || group_id.y == 0u))
    {
        gs_drawn_early        = (si.instance_index & SURVIVING_INSTANCE_DRAWN_EARLY) != 0u;
        si.instance_index    &= ~SURVIVING_INSTANCE_DRAWN_EARLY;
        gs_draw_index         = si.draw_index;
        gs_instance_index     = si.instance_index;
        gs_draw               = indirect_draw_data[si.draw_index];
        bool is_per_instance  = (gs_draw.flags & 2u) != 0u;
        gs_world              = is_per_instance
            ? mul(pull_instance_transform(gs_draw.instance_offset, si.instance_index), gs_draw.transform)
            : gs_draw.transform;
        gs_scale_max          = max_world_scale(gs_world);
        // A normal cone's opening angle is not preserved by nonuniform scale or shear.
        // Keep these meshlets for the exact per-triangle test instead of dropping visible faces.
        float3 r0 = gs_world[0].xyz, r1 = gs_world[1].xyz, r2 = gs_world[2].xyz;
        float3 scales_sq = float3(dot(r0, r0), dot(r1, r1), dot(r2, r2));
        float largest_sq = max(scales_sq.x, max(scales_sq.y, scales_sq.z));
        float tolerance = largest_sq * 0.001f;
        gs_cone_safe = largest_sq - min(scales_sq.x, min(scales_sq.y, scales_sq.z)) <= tolerance &&
            abs(dot(r0, r1)) <= tolerance && abs(dot(r0, r2)) <= tolerance && abs(dot(r1, r2)) <= tolerance &&
            dot(r0, cross(r1, r2)) > 0.0f;
        gs_skinned            = (gs_draw.flags & 1u) != 0u;
        gs_skip_hiz           = (gs_draw.flags & 32u) != 0u;
        gs_two_sided          = (gs_draw.flags & 8u) != 0u;
        gs_is_alpha           = (gs_draw.flags & 16u) != 0u;
        gs_wind               = (material_parameters[gs_draw.material_index].flags & (1u << 9)) != 0u;
        gs_meshlet_offset     = gs_draw.geometry_meshlet_offset;
        gs_meshlet_count      = gs_draw.geometry_meshlet_count;
        // keyed by global instance, not survivor order, the late cull reorders survivors after the early depth prepass and
        // both passes must agree on cached vs local evaluation or the equal depth test rejects the whole instance
        uint wind_slot        = gs_draw.instance_offset + si.instance_index;
        gs_wind_slot          = split_opaque_alpha && gs_wind && is_per_instance && gs_draw.impostor_layout == 0u && wind_slot < wind_cache_limit ? wind_slot + 1u : 0u;
        if (gs_wind_slot != 0u && group_id.y == 0u && !(late && gs_drawn_early))
        {
            float4x4 instance = pull_instance_transform(gs_draw.instance_offset, si.instance_index);
            TreeWindState current = evaluate_tree_wind(mul(instance, gs_draw.transform), 0.0f);
            TreeWindState previous = evaluate_tree_wind(mul(instance, gs_draw.transform_previous), -buffer_frame.delta_time);
            tree_wind_cache[wind_slot] = pack_tree_wind(current, previous);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (!split_meshlets && group_id.y != 0u)
        return;

    uint meshlet_count = gs_meshlet_count;
    uint iterations    = (meshlet_count + 63u) / 64u; // uniform across the workgroup so the wave ops below stay convergent

    for (uint it = group_id.y; it < iterations; it += split_meshlets ? meshlet_cull_rows : 1u)
    {
        uint m                 = lid + it * 64u;
        bool is_visible        = false;
        MeshletInstance out_mi = (MeshletInstance)0;

        if (m < meshlet_count)
        {
            uint global_meshlet       = gs_meshlet_offset + m;
            out_mi.draw_index_and_wind = gs_draw_index | (gs_wind_slot != 0u ? 0x80000000u : 0u);
            out_mi.meshlet_index       = global_meshlet;
            out_mi.instance_index      = gs_instance_index;

            if (gs_skinned)
            {
                // Skinned bounds follow the deformed surface.
                // Phase A already tested the whole instance; retain it exactly once.
                is_visible = !gs_drawn_early;
            }
            else
            {
                MeshletBounds mb    = meshlet_bounds[global_meshlet];
                // dequantize the compressed bounds against the lod aabb the cpu packer used in build_meshlets
                float3 center_local = meshlet_decode_center(mb, gs_draw.geometry_bounds_min, gs_draw.geometry_bounds_extent);
                float  radius_local = meshlet_decode_radius(mb, gs_draw.geometry_bounds_diag);
                float3 center_world = mul(float4(center_local, 1.0f), gs_world).xyz;
                float  radius_world = radius_local * gs_scale_max;
                if (gs_wind)
                    radius_world += tree_wind_cull_padding(center_world, radius_world, gs_world[3].xyz);

                is_visible = sphere_in_side_planes(center_world, radius_world, plane_l, plane_r, plane_b, plane_t);

                // per-meshlet contribution, drops meshlets too thin on screen to touch a sample point
                if (is_visible)
                    is_visible = sphere_contributes(center_world, radius_world, CULL_CONTRIBUTION_MESHLET_PX);

                // per-meshlet backface cone, skipped for two-sided materials and degenerate cones, sqrt-free form
                if (is_visible && !gs_two_sided && !gs_wind && gs_cone_safe)
                {
                    int4 cone = unpack_cone_axis_cutoff(mb.cone_axis_cutoff);
                    if (cone.w < 127)
                    {
                        float3 cone_axis_local = float3(cone.xyz) / 127.0f;
                        float  cone_cutoff     = float(cone.w) / 127.0f;
                        float3 cone_axis_world = normalize(mul(cone_axis_local, (float3x3)gs_world));
                        float3 to_meshlet      = center_world - buffer_frame.camera_position;
                        float  to_meshlet_sq   = dot(to_meshlet, to_meshlet);
                        float  lhs             = dot(to_meshlet, cone_axis_world);
                        float  lhs_off         = lhs - radius_world;
                        if (lhs_off > 0.0f && lhs_off * lhs_off >= cone_cutoff * cone_cutoff * to_meshlet_sq)
                            is_visible = false;
                    }
                }

                // draws marked to bypass the hi-z are drawn whole by the early cull
                if (late)
                {
                    bool drawn_early = gs_drawn_early && (gs_skip_hiz || !history_hiz || sphere_hiz_visible_history(tex2, center_world, radius_world, max_mip_level, depth_bias));
                    is_visible       = is_visible && !drawn_early && (gs_skip_hiz || sphere_hiz_visible(tex, center_world, radius_world, max_mip_level, depth_bias));
                }
                else if (is_visible && !gs_skip_hiz && history_hiz)
                {
                    is_visible = sphere_hiz_visible_history(tex, center_world, radius_world, max_mip_level, depth_bias);
                }
            }
        }

        // wave-aggregated atomic, the first lane reserves a contiguous range for the whole wave
        uint wave_count = WaveActiveCountBits(is_visible);
        uint lane_off   = WavePrefixCountBits(is_visible);
        uint wave_base  = 0u;
        uint overflow_u = 0u;
        uint args_slot  = (split_opaque_alpha && gs_is_alpha) ? 1u : 0u;
        uint write_base = (split_opaque_alpha && gs_is_alpha) ? region_cap : 0u;
        uint half_cap   = split_opaque_alpha ? region_cap : max_meshlet_instances;
        if (WaveIsFirstLane() && wave_count > 0u)
        {
            InterlockedAdd(triangle_dispatch_args[args_slot].group_count_x, wave_count, wave_base);
            overflow_u = (wave_base + wave_count) > half_cap ? 1u : 0u;
        }
        wave_base  = WaveReadLaneFirst(wave_base);
        overflow_u = WaveReadLaneFirst(overflow_u);

        // clamp group_count_x to the survivor cap, the triangle pass guards on mi_idx but a runaway dispatch can still hit the hw ceiling
        if (overflow_u != 0u && WaveIsFirstLane())
            InterlockedMin(triangle_dispatch_args[args_slot].group_count_x, half_cap);

        if (is_visible)
        {
            uint slot = write_base + wave_base + lane_off;
            if (wave_base + lane_off < half_cap)
                meshlet_instances[slot] = out_mi;
        }
    }
}
