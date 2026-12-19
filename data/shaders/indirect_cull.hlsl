/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================
#include "common_vertex_processing.hlsl"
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
// each wave rebuilds that instance's world transform and expands its meshlets across the
// threads, running per-meshlet side-frustum + backface cone + analytical hi-z and wave-compacting survivors into
// meshlet_instances while bumping triangle_dispatch_args.group_count_x
// the heavy per-(meshlet x instance) cull-task explosion of the old single-phase path is gone, only the meshlets of
// the instances phase a kept are ever touched here
[numthreads(meshlet_cull_group_size, 1, 1)]
void main_cs(uint3 group_id : SV_GroupID, uint3 group_thread_id : SV_GroupThreadID)
{
    uint surv_index = group_id.x + group_id.z * MESH_GRID_WIDTH;
    uint lid        = group_thread_id.x;

    float max_mip_level         = pass_float(pass_indirect_cull::max_hiz_mip);
    uint  max_meshlet_instances = pass_uint(pass_indirect_cull::max_meshlet_instances);
    bool  split_opaque_alpha    = pass_bool(pass_indirect_cull::split_opaque_alpha);
    uint  region_cap            = max_meshlet_instances / 2u;
    uint  wind_cache_limit      = min(pass_uint(pass_indirect_cull::wind_cache_limit), TREE_WIND_CACHE_CAPACITY);
    bool  late                  = pass_bool(pass_indirect_cull::late);
    bool  history_hiz           = pass_bool(pass_indirect_cull::history_hiz);
    float depth_bias            = pass_float(pass_indirect_cull::hiz_depth_bias);

    // The last grid row can be partial. Check before fetching a survivor.
    if (surv_index >= triangle_dispatch_args[INSTANCE_COUNT_SLOT + (late ? 1u : 0u)].group_count_x)
        return;

    // wave-uniform, the compiler scalarizes the plane extraction across the wave
    float4 plane_l, plane_r, plane_b, plane_t;
    get_frustum_side_planes(plane_l, plane_r, plane_b, plane_t);

    SurvivingInstance si = surviving_instances[surv_index];
    bool split_meshlets = (si.draw_index & survivor_split_draw) != 0u;
    si.draw_index &= ~survivor_split_draw;

    if (!split_meshlets && group_id.y != 0u)
        return;

    // Wave-uniform loads let the compiler fetch only the draw fields used here.
    bool instance_drawn_early = (si.instance_index & SURVIVING_INSTANCE_DRAWN_EARLY) != 0u;
    si.instance_index &= ~SURVIVING_INSTANCE_DRAWN_EARLY;
    uint draw_index = si.draw_index;
    uint instance_index = si.instance_index;
    DrawData draw = indirect_draw_data[si.draw_index];
    bool is_per_instance = (draw.flags & 2u) != 0u;
    float4x4 world = is_per_instance
        ? mul(pull_instance_transform(draw.instance_offset, si.instance_index), draw.transform)
        : draw.transform;
    float scale_max = max_world_scale(world);
    // A normal cone's opening angle is not preserved by nonuniform scale or shear.
    // Keep these meshlets for the exact per-triangle test instead of dropping visible faces.
    float3 r0 = world[0].xyz, r1 = world[1].xyz, r2 = world[2].xyz;
    float3 scales_sq = float3(dot(r0, r0), dot(r1, r1), dot(r2, r2));
    float largest_sq = max(scales_sq.x, max(scales_sq.y, scales_sq.z));
    float tolerance = largest_sq * 0.001f;
    bool cone_safe = largest_sq - min(scales_sq.x, min(scales_sq.y, scales_sq.z)) <= tolerance &&
        abs(dot(r0, r1)) <= tolerance && abs(dot(r0, r2)) <= tolerance && abs(dot(r1, r2)) <= tolerance &&
        dot(r0, cross(r1, r2)) > 0.0f;
    bool skinned = (draw.flags & 1u) != 0u;
    bool skip_hiz = (draw.flags & 32u) != 0u;
    bool two_sided = (draw.flags & 8u) != 0u;
    bool is_alpha = (draw.flags & 16u) != 0u;
    bool wind = (material_parameters[draw.material_index].flags & (1u << 9)) != 0u;
    uint meshlet_offset = draw.geometry_meshlet_offset;
    uint meshlet_count = draw.geometry_meshlet_count;
    // keyed by global instance, not survivor order, the late cull reorders survivors after the early depth prepass and
    // both passes must agree on cached vs local evaluation or the equal depth test rejects the whole instance
    uint wind_slot = draw.instance_offset + si.instance_index;
    uint cached_wind_slot = split_opaque_alpha && wind && is_per_instance && draw.impostor_layout == 0u && wind_slot < wind_cache_limit ? wind_slot + 1u : 0u;
    float4 axis_drive = 0.0f;
    float gust = 0.0f;
    if (wind && draw.impostor_layout == 0u)
    {
        TreeWindState current = evaluate_tree_wind(world, 0.0f);
        axis_drive = float4(current.axis, current.trunk_drive);
        gust = current.wind.gust;
        if (lid == 0u && cached_wind_slot != 0u && group_id.y == 0u && !(late && instance_drawn_early))
        {
            float4x4 instance = pull_instance_transform(draw.instance_offset, si.instance_index);
            TreeWindState previous = evaluate_tree_wind(mul(instance, draw.transform_previous), -buffer_frame.delta_time);
            tree_wind_cache[wind_slot] = pack_tree_wind(current, previous);
        }
    }

    uint iterations = (meshlet_count + meshlet_cull_group_size - 1u) / meshlet_cull_group_size; // uniform across the workgroup so the wave ops below stay convergent

    for (uint it = group_id.y; it < iterations; it += split_meshlets ? meshlet_cull_rows : 1u)
    {
        uint m                 = lid + it * meshlet_cull_group_size;
        bool is_visible        = false;
        MeshletInstance out_mi = (MeshletInstance)0;

        if (m < meshlet_count)
        {
            uint global_meshlet       = meshlet_offset + m;
            out_mi.draw_index_and_wind = draw_index | (cached_wind_slot != 0u ? 0x80000000u : 0u);
            out_mi.meshlet_index       = global_meshlet;
            out_mi.instance_index      = instance_index;

            if (skinned)
            {
                // Skinned bounds follow the deformed surface.
                // Phase A already tested the whole instance; retain it exactly once.
                is_visible = !instance_drawn_early;
            }
            else
            {
                MeshletBounds mb    = meshlet_bounds[global_meshlet];
                // dequantize the compressed bounds against the lod aabb the cpu packer used in build_meshlets
                float3 center_local = meshlet_decode_center(mb, draw.geometry_bounds_min, draw.geometry_bounds_extent);
                float  radius_local = meshlet_decode_radius(mb, draw.geometry_bounds_diag);
                float3 center_world = mul(float4(center_local, 1.0f), world).xyz;
                float  radius_world = radius_local * scale_max;
                float3 rest_center = center_world;
                float contribution_radius = radius_world;
                if (wind)
                {
                    float padding = tree_wind_cull_padding(center_world, radius_world, world[3].xyz);
                    contribution_radius += padding;
                    float3 offset = center_world - world[3].xyz;
                    float3 up = normalize(world[1].xyz);
                    float height = dot(offset, up);
                    float h = height - radius_world;
                    if (h > 3.6f && draw.impostor_layout == 0u &&
                        (material_parameters[draw.material_index].flags & ((1u << 11) | (1u << 12))) == 0u)
                    {
                        // Above the interaction zone, rotate the sphere by the midpoint of the
                        // slow sway range. Bound the remaining angle about the crown pivot, then
                        // the branch angle about its pivot, plus up to 6 cm of leaf flutter.
                        float h1 = height + radius_world;
                        float tree_height = draw.wind_height * length(world[1].xyz);
                        float pivot = tree_wind_pivot(tree_height);
                        float3 arm = offset - up * pivot;
                        float flex_max = tree_wind_flex(h1, pivot, tree_height);
                        float slow_min = tree_wind_flex(h, pivot, tree_height) * h / (h + 5.0f);
                        float slow_max = flex_max * h1 / (h1 + 5.0f);
                        float angle = axis_drive.w * (slow_min + slow_max) * 0.5f;
                        float fast = tree_wind_response() * (2.4f + 4.8f * gust) * DEG_TO_RAD / (1.0f + 0.4f * h);
                        float trunk = (0.5f * abs(axis_drive.w) * (slow_max - slow_min) + flex_max * fast) * (length(arm) + radius_world);
                        float branch = flex_max * (2.4f + 2.5f * gust) * DEG_TO_RAD * (length(offset - up * height) + radius_world);
                        center_world += mul(rotation_matrix(axis_drive.xyz, angle), arm) - arm;
                        padding = trunk + tree_wind_response() * (branch + 0.06f) + 0.005f;
                        padding += vegetation_blocker_padding(center_world, radius_world + padding);
                    }
                    radius_world += padding;
                }

                is_visible = sphere_in_side_planes(center_world, radius_world, plane_l, plane_r, plane_b, plane_t);

                // per-meshlet contribution, drops meshlets too thin on screen to touch a sample point
                if (is_visible)
                    is_visible = sphere_contributes(rest_center, contribution_radius, CULL_CONTRIBUTION_MESHLET_PX);

                // per-meshlet backface cone, skipped for two-sided materials and degenerate cones, sqrt-free form
                if (is_visible && !two_sided && !wind && cone_safe)
                {
                    int4 cone = unpack_cone_axis_cutoff(mb.cone_axis_cutoff);
                    if (cone.w < 127)
                    {
                        float3 cone_axis_local = float3(cone.xyz) / 127.0f;
                        float  cone_cutoff     = float(cone.w) / 127.0f;
                        float3 cone_axis_world = normalize(mul(cone_axis_local, (float3x3)world));
                        float3 to_meshlet      = center_world - buffer_frame.camera_position;
                        float  to_meshlet_sq   = dot(to_meshlet, to_meshlet);
                        float  lhs             = dot(to_meshlet, cone_axis_world);
                        float  lhs_off         = lhs - radius_world;
                        if (lhs_off > 0.0f && lhs_off * lhs_off >= cone_cutoff * cone_cutoff * to_meshlet_sq)
                            is_visible = false;
                    }
                }

                // Skip both pyramid walks for rejected meshlets. A surviving
                // meshlet already emitted by the early pass needs no retry.
                if (late)
                {
                    [branch] if (is_visible && instance_drawn_early)
                    {
                        is_visible = history_hiz && !skip_hiz;
                        if (is_visible)
                            is_visible = !sphere_hiz_visible_history(tex2, center_world, radius_world, max_mip_level, depth_bias);
                    }
                    [branch] if (is_visible && !skip_hiz)
                        is_visible = sphere_hiz_visible(tex, center_world, radius_world, max_mip_level, depth_bias);
                }
                // Phase A does not schedule a late retry for a single meshlet
                // that passed its instance test. Keep that result on disocclusion.
                else if (is_visible && !skip_hiz && history_hiz && meshlet_count > 1u)
                {
                    is_visible = sphere_hiz_visible_history(tex, center_world, radius_world, max_mip_level, depth_bias);
                }
            }
        }

        // wave-aggregated atomic, the first lane reserves a contiguous range for the whole wave
        uint wave_count = WaveActiveCountBits(is_visible);
        uint lane_off   = WavePrefixCountBits(is_visible);
        uint wave_base  = 0u;
        uint args_slot  = (split_opaque_alpha && is_alpha) ? 1u : 0u;
        uint write_base = (split_opaque_alpha && is_alpha) ? region_cap : 0u;
        uint half_cap   = split_opaque_alpha ? region_cap : max_meshlet_instances;
        if (WaveIsFirstLane() && wave_count > 0u)
        {
            InterlockedAdd(triangle_dispatch_args[args_slot].group_count_x, wave_count, wave_base);
            // Only the lane reserving this range needs to clamp the counter.
            if (wave_base + wave_count > half_cap)
                InterlockedMin(triangle_dispatch_args[args_slot].group_count_x, half_cap);
        }
        wave_base  = WaveReadLaneFirst(wave_base);

        // Mesh shaders emit these triangles directly. The vertex path has its own
        // triangle cull and reports its final indirect draw counts instead.
        if (split_opaque_alpha && pass_bool(pass_indirect_cull::collect_stats) && wave_count != 0u)
        {
            uint triangles = 0u;
            if (is_visible && wave_base + lane_off < half_cap)
                triangles = min(meshlet_decode_triangle_count(meshlet_bounds[out_mi.meshlet_index]), MESHLET_MAX_TRIANGLES);
            uint wave_triangles = WaveActiveSum(triangles);
            if (WaveIsFirstLane())
                InterlockedAdd(triangle_dispatch_args[GEOMETRY_STATS_SLOT].group_count_z, wave_triangles);
        }

        if (is_visible)
        {
            uint slot = write_base + wave_base + lane_off;
            if (wave_base + lane_off < half_cap)
                meshlet_instances[slot] = out_mi;
        }
    }
}
