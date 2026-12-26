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

// one bit per task lane, the early cull writes whether it drew the instance and the late cull reads it back
// a stored bit, not a replayed test, because the early cull rewrites the lod bounds the test would read
RWStructuredBuffer<uint>              instance_visibility : register(u89);
// direct phase-a impostor survivors bypass phase-b meshlet expansion and batch 16 quads per mesh shader group
RWStructuredBuffer<SurvivingInstance> impostor_instances  : register(u95);

groupshared uint gs_visibility[INSTANCE_CULL_BATCH_SIZE / 32u];
groupshared uint gs_in_frustum[INSTANCE_CULL_BATCH_SIZE / 32u];

// phase a of the gpu cull, one thread per renderable instance
// rebuilds the per-instance world transform, runs distance + side-frustum + hi-z on the instance bounds and
// compacts survivors into surviving_instances and builds the indirect grid for meshlet expansion
// this replaces the old single-phase path that emitted one cull task per (meshlet x instance), the task count
// now scales with instance count instead of meshlets x instances so dense world-spanning entities stay cheap
// the early cull tests last frame's hi-z, the late cull this frame's early depth hi-z, both arrive on the tex slot
// frustum + hi-z helpers live in common_culling.hlsl

void cull_task(uint task_index, uint3 thread_id, bool late, uint late_mask, bool single = false)
{
    uint task_count = pass_uint(pass_instance_cull::task_count);

    // wave-uniform inputs, the planes are extracted once and the compiler scalarizes the load across the wave
    float max_mip_level = pass_float(pass_instance_cull::max_hiz_mip);
    uint  max_instances = pass_uint(pass_instance_cull::max_instances);
    bool  history_hiz   = pass_bool(pass_instance_cull::history_hiz);
    float depth_bias    = pass_float(pass_instance_cull::hiz_depth_bias);
    uint  max_impostors = pass_uint(pass_instance_cull::max_impostors);
    float4 plane_l, plane_r, plane_b, plane_t;
    get_frustum_side_planes(plane_l, plane_r, plane_b, plane_t);

    bool     survives              = false;
    bool     in_frustum            = false;
    bool     drawn_early           = false;
    bool     is_impostor_batch     = false;
    bool     crossfade_impostor    = false;
    uint     crossfade_proxy_index = 0u;
    CullTask task                  = (CullTask)0;
    const uint vis_words_per_task  = INSTANCE_CULL_BATCH_SIZE / 32u;
    uint     vis_task_base         = task_index * (vis_words_per_task * 2u);
    uint     visible_word          = vis_task_base + (thread_id.x >> 5u);
    uint     frustum_word          = vis_task_base + vis_words_per_task + (thread_id.x >> 5u);
    uint     visible_bit           = 1u << (thread_id.x & 31u);

    if (task_index >= task_count) return;
#if !defined(API_WEBGPU) && (!defined(API_D3D12) || defined(API_METAL))
    if (late)
    {
        // Uniform workgroup-level exit: if zero instances in this 64-instance batch passed
        // distance/frustum/contribution in the early pass, skip the entire task before any fetches.
        // Disabled on WebGPU because Tint flags reads of RWStructuredBuffer before the !late barrier.
        uint frustum_any = 0u;
        [unroll]
        for (uint w = 0u; w < vis_words_per_task; ++w)
        {
            frustum_any |= instance_visibility[vis_task_base + vis_words_per_task + w];
        }
        if (frustum_any == 0u) return;
    }
#endif
    task = cull_tasks[task_index];
    const uint instance_index = (task.last_instance / INSTANCE_CULL_BATCH_SIZE) * INSTANCE_CULL_BATCH_SIZE + thread_id.x;
#if defined(API_D3D12) && !defined(API_METAL)
    // A short final batch often uses only the first wave. Clear the unused
    // half of the visibility record without fetching its draw or material.
    if (!late && WaveGetLaneCount() == 32u && !WaveActiveAnyTrue(instance_index <= task.last_instance))
    {
        if (WaveIsFirstLane())
        {
            instance_visibility[visible_word] = 0u;
            instance_visibility[frustum_word] = 0u;
        }
        return;
    }
#endif

    // Multi-instance tasks share draw metadata across the workgroup.
    const DrawData draw                = indirect_draw_data[task.draw_index];
    const bool     skinned             = (draw.flags & 1u) != 0u;
    const bool     is_per_instance     = (draw.flags & 2u) != 0u;
    const bool     skip_hiz            = (draw.flags & 32u) != 0u;
    const bool     has_canopy          = task.canopy_draw != 0u;
    const uint     canopy_proxy_idx    = has_canopy ? ((task.canopy_draw & 0x7fffffffu) - 1u) : 0u;
    DrawData       canopy_proxy        = draw;
    if (has_canopy)
    {
        canopy_proxy = indirect_draw_data[canopy_proxy_idx];
    }
    // CommitPlanWithProxyAt copies material, distance and transform from
    // the same render into every cluster and its canopy proxy.
    const bool     wind_animated       = (material_parameters[draw.material_index].flags & (1u << 9)) != 0u;
    const float    split               = draw.instance_lod_distance;
    const float    max_dist_base       = sqrt(draw.max_render_distance_squared);
    const float    base_draw_scale     = is_per_instance ? max_world_scale(draw.transform) : 1.0f;
    const float    base_local_bound_r  = max(
        length(draw.cluster_center) + draw.cluster_radius,
        has_canopy ? (length(canopy_proxy.cluster_center) + canopy_proxy.cluster_radius) : 0.0f
    );
    const float    geometry_res_y      = max(get_render_resolution_active().y, buffer_frame.resolution_output.y);
    const float    proj_m11_res_y      = abs(buffer_frame.projection[1][1]) * geometry_res_y;
    const float    proj_m23_abs        = abs(buffer_frame.projection[2][3]);

    uint meshlet_rows = 1u;
    bool needs_late   = false;
    if (instance_index <= task.last_instance)
    {
        // In the late pass, any instance that failed distance/frustum/contribution in the early pass of
        // this same frame (or already finished all its work in early) cannot produce late survivors.
        bool skip_late = false;
        if (late)
        {
#if !defined(API_D3D12) || defined(API_METAL)
            late_mask = instance_visibility[frustum_word];
#endif
            bool in_frustum_early = (late_mask & visible_bit) != 0u;
            if (!in_frustum_early)
            {
                skip_late = true;
            }
            else
            {
                drawn_early = (instance_visibility[visible_word] & visible_bit) != 0u;
            }
        }

        if (!skip_late)
        {
        // Fast conservative frustum + distance reject on PackedInstance position/scale before quaternion unpack + 4x4 mul.
        PackedInstance packed_inst = (PackedInstance)0;
        const bool has_packed_inst = is_per_instance && (draw.instance_offset != 0u);
        if (has_packed_inst)
        {
            packed_inst = geometry_instances[draw.instance_offset + instance_index];
            if (!late)
            {
                float3 inst_pos_w = mul(float4(packed_inst.pos_x, packed_inst.pos_y, packed_inst.pos_z, 1.0f), draw.transform).xyz;
                float  inst_scale = max(abs(packed_inst.scale_x), max(abs(packed_inst.scale_y), abs(packed_inst.scale_z)));
                float  coarse_r   = base_local_bound_r * (inst_scale * base_draw_scale);
                if (wind_animated)
                {
                    coarse_r = coarse_r * 1.16f + 0.05f;
                }
                // Most world-spanning scatter is out of range. Check distance
                // before the four side planes and reuse it across both LOD tests.
                float3 to_cam = inst_pos_w - buffer_frame.camera_position;
                float distance_sq = dot(to_cam, to_cam);
                bool coarse_ok = true;
                if (split != 0.0f)
                {
                    // The prepass crossfades only the overlap. Cull everything
                    // outside it before the meshlet work is scheduled.
                    float edge = split < 0.0f ? split * STREAM_LOD_BEGIN : split;
                    coarse_ok = (distance_sq >= edge * edge) == (split < 0.0f);
                }
                if (coarse_ok && max_dist_base > 0.0f)
                {
                    float  max_d  = max_dist_base + coarse_r;
                    // Stagger the distant cutoff per placement to avoid a moving line of trees.
                    if (split < 0.0f)
                        max_d *= lerp(0.78f, 1.0f, hash(inst_pos_w.xz));
                    coarse_ok     = distance_sq <= (max_d * max_d);
                }
                [branch] if (coarse_ok)
                    coarse_ok = sphere_in_side_planes(inst_pos_w, coarse_r, plane_l, plane_r, plane_b, plane_t);
                if (!coarse_ok)
                {
                    skip_late = true;
                }
            }
        }

        if (!skip_late)
        {
        // per-instance world transform, non-instanced draws keep draw.transform, instanced rebuild from the packed instance buffer
        float4x4 world_xform = has_packed_inst
            ? mul(compose_packed_instance(packed_inst), draw.transform)
            : draw.transform;
        float world_scale = max_world_scale(world_xform);

        // Choose the parent once for this canopy. All its cluster ranges use
        // the same crown sphere, including ranges outside the camera frustum.
        bool used_proxy = false;
        float3 proxy_center = 0.0f;
        float  proxy_radius = 0.0f;
        if (has_canopy)
        {
            proxy_center    = mul(float4(canopy_proxy.cluster_center, 1.0f), world_xform).xyz;
            proxy_radius    = canopy_proxy.cluster_radius * world_scale;
            float w         = mul(float4(proxy_center, 1.0f), buffer_frame.view_projection).w;
            float nearest   = w - proxy_radius * proj_m23_abs;
            float diameter  = proxy_radius * proj_m11_res_y;
            if (nearest > 0.0f && diameter <= canopy_proxy.cluster_error * nearest)
            {
                if ((task.canopy_draw & 0x80000000u) != 0u)
                {
                    skip_late = true;
                }
                else
                {
                    used_proxy           = true;
                    task.draw_index      = canopy_proxy_idx;
                    task.refinement_draw = 0u;
                }
            }
            else if (nearest > 0.0f && (task.canopy_draw & 0x80000000u) == 0u &&
                     (canopy_proxy.flags & draw_flag_impostor) != 0u &&
                     diameter < canopy_proxy.cluster_error * TREE_IMPOSTOR_FADE_BAND * nearest)
            {
                // Crossfade band: keep the 3D canopy active and also emit its impostor for screen-door blending
                crossfade_impostor    = (max_impostors > 0u);
                crossfade_proxy_index = canopy_proxy_idx;
            }
        }

        if (!skip_late)
        {
        // instance bounding sphere, skinned uses the cpu-updated dynamic world aabb because deformation invalidates the static lod aabb
        float3 center_world;
        float  radius_world;
        if (skinned)
        {
            Aabb aabb    = aabbs[draw.aabb_index];
            center_world = (aabb.min + aabb.max) * 0.5f;
            radius_world = length(aabb.max - aabb.min) * 0.5f;
        }
        else if (used_proxy)
        {
            center_world = proxy_center;
            radius_world = proxy_radius;
        }
        else
        {
            // The conservative range covers every resident version of these clusters.
            center_world = mul(float4(draw.cluster_center, 1.0f), world_xform).xyz;
            radius_world = draw.cluster_radius * world_scale;
        }

        const float unpadded_radius = radius_world;

        if (late)
        {
            // in_frustum_early already proved !skip_range, passes_distance, side frustum, and contribution
            // for this exact frame; only apply wind padding needed for the Hi-Z sphere test below.
            if (wind_animated)
            {
                radius_world += tree_wind_cull_padding(center_world, radius_world, world_xform[3].xyz);
            }
            in_frustum = true;
            survives   = true;
        }
        else
        {
            if (wind_animated)
            {
                radius_world += tree_wind_cull_padding(center_world, radius_world, world_xform[3].xyz);
            }

            // Frustum side planes first (4 dot products, no sqrt), then render distance, then screen contribution.
            bool passes = sphere_in_side_planes(center_world, radius_world, plane_l, plane_r, plane_b, plane_t);
            if (passes && max_dist_base > 0.0f)
            {
                float3 to_camera = center_world - buffer_frame.camera_position;
                float dist_sq    = dot(to_camera, to_camera);
                float max_dist   = max_dist_base + radius_world;
                passes           = dist_sq <= (max_dist * max_dist);
            }
            in_frustum = passes && sphere_contributes(center_world, radius_world, CULL_CONTRIBUTION_MESH_PX);
            survives   = in_frustum;
        }

        // Select an available cluster refinement independently for each instance.
        if (survives && (task.refinement_draw & 0xc0000000u) == CULL_TASK_CLUSTER_REFINEMENT)
        {
            float3 cluster_center = skinned ? mul(float4(draw.cluster_center, 1.0f), world_xform).xyz : center_world;
            float  cluster_radius = skinned ? (draw.cluster_radius * world_scale) : unpadded_radius;
            float  clip_w         = mul(float4(cluster_center, 1.0f), buffer_frame.view_projection).w;
            float  nearest        = max(1e-4f, clip_w - cluster_radius * proj_m23_abs);
            float  pixels         = 0.5f * proj_m11_res_y;
            uint first = task.refinement_draw & CULL_TASK_LEVEL_MASK;
            uint count = 1u + ((task.refinement_draw >> CULL_TASK_LEVEL_SHIFT) & 15u);
            float threshold = nearest / max(1e-8f, world_scale * pixels);
            float error = draw.cluster_error;
            for (uint j = 0; j < count && error > threshold; ++j)
            {
                task.draw_index = first + j;
                error = indirect_draw_data[task.draw_index].cluster_error;
            }
        }

        const uint selected_flags = used_proxy ? canopy_proxy.flags : draw.flags;
        is_impostor_batch = (max_impostors > 0u) && ((selected_flags & draw_flag_impostor) != 0u);
        if (survives)
        {
            // The early mask already excludes every drawn instance with no
            // remaining meshlets. A late lane needs only the current Hi-Z test.
            if (late)
                survives = sphere_hiz_visible(tex, center_world, radius_world, max_mip_level, depth_bias);
            else if (!skip_hiz && history_hiz)
                survives = sphere_hiz_visible_history(tex, center_world, radius_world, max_mip_level, depth_bias);
        }
        const bool split_candidate = task_count <= 128u && !is_per_instance;
        needs_late = !late && in_frustum && !survives;
        const bool check_remaining = !late && !skip_hiz && !skinned && !is_impostor_batch;
        if (survives && (check_remaining || split_candidate))
        {
            uint meshlet_count = indirect_draw_data[task.draw_index].geometry_meshlet_count;
            needs_late = check_remaining && meshlet_count > 1u;
            if (split_candidate && meshlet_count >= 256u)
                meshlet_rows = min((meshlet_count + meshlet_cull_group_size - 1u) / meshlet_cull_group_size, meshlet_cull_rows);
        }
        }
        }
        }
    }

    if (!late && single)
    {
        instance_visibility[vis_task_base + 0u] = uint(survives);
        instance_visibility[vis_task_base + 1u] = 0u;
        instance_visibility[vis_task_base + 2u] = uint(needs_late);
        instance_visibility[vis_task_base + 3u] = 0u;
    }
    else if (!late)
    {
        const uint lane_count = WaveGetLaneCount();
        if (lane_count == 32u)
        {
            uint surv_mask = WaveActiveBallot(survives).x;
            uint frus_mask = WaveActiveBallot(needs_late).x;
            if (WaveIsFirstLane())
            {
                uint word_idx = thread_id.x >> 5u;
                instance_visibility[vis_task_base + word_idx]                      = surv_mask;
                instance_visibility[vis_task_base + vis_words_per_task + word_idx] = frus_mask;
            }
        }
        else if (lane_count == 64u)
        {
            uint4 surv_mask = WaveActiveBallot(survives);
            uint4 frus_mask = WaveActiveBallot(needs_late);
            if (WaveIsFirstLane())
            {
                instance_visibility[vis_task_base + 0u]                      = surv_mask.x;
                instance_visibility[vis_task_base + 1u]                      = surv_mask.y;
                instance_visibility[vis_task_base + vis_words_per_task + 0u] = frus_mask.x;
                instance_visibility[vis_task_base + vis_words_per_task + 1u] = frus_mask.y;
            }
        }
        else
        {
            if (thread_id.x < vis_words_per_task)
            {
                gs_visibility[thread_id.x] = 0u;
                gs_in_frustum[thread_id.x] = 0u;
            }
            GroupMemoryBarrierWithGroupSync();
            if (survives)
                InterlockedOr(gs_visibility[thread_id.x >> 5u], visible_bit);
            if (needs_late)
                InterlockedOr(gs_in_frustum[thread_id.x >> 5u], visible_bit);
            GroupMemoryBarrierWithGroupSync();
            if (thread_id.x < vis_words_per_task)
            {
                instance_visibility[vis_task_base + thread_id.x]                      = gs_visibility[thread_id.x];
                instance_visibility[vis_task_base + vis_words_per_task + thread_id.x] = gs_in_frustum[thread_id.x];
            }
        }
    }

    if (!WaveActiveAnyTrue(survives))
        return;

    // Count the first survival of each candidate. A late replay of an early survivor
    // can add meshlets, and an impostor crossfade can emit two draws for one candidate.
    if (pass_bool(pass_instance_cull::collect_stats))
    {
        uint first_count = WaveActiveCountBits(survives && !drawn_early);
        if (WaveIsFirstLane() && first_count != 0u)
            InterlockedAdd(triangle_dispatch_args[GEOMETRY_STATS_SLOT].group_count_x, first_count);
    }

    // impostor survivors bypass phase-b meshlet expansion and compact straight into impostor_instances
    bool impostor_survives = survives && (is_impostor_batch || (crossfade_impostor && !(late && drawn_early)));
    uint imp_count         = WaveActiveCountBits(impostor_survives);
    uint imp_off           = WavePrefixCountBits(impostor_survives);
    uint imp_base          = 0u;
    uint imp_overflow      = 0u;
    if (WaveIsFirstLane() && imp_count > 0u)
    {
        InterlockedAdd(triangle_dispatch_args[IMPOSTOR_ARGS_SLOT].group_count_x, imp_count, imp_base);
        imp_overflow = (imp_base + imp_count) > max_impostors ? 1u : 0u;
    }
    imp_base     = WaveReadLaneFirst(imp_base);
    imp_overflow = WaveReadLaneFirst(imp_overflow);
    if (imp_overflow != 0u && WaveIsFirstLane())
        InterlockedMin(triangle_dispatch_args[IMPOSTOR_ARGS_SLOT].group_count_x, max_impostors);

    if (impostor_survives)
    {
        uint imp_slot = imp_base + imp_off;
        if (imp_slot < max_impostors)
        {
            SurvivingInstance isi;
            isi.draw_index              = crossfade_impostor ? crossfade_proxy_index : task.draw_index;
            isi.instance_index          = instance_index;
            impostor_instances[imp_slot] = isi;
        }
    }

    // wave-aggregated compaction, the first lane reserves a contiguous range so dense visibility doesn't hammer one address
    bool regular_survives = survives && !is_impostor_batch;
    uint wave_count = WaveActiveCountBits(regular_survives);
    uint lane_off   = WavePrefixCountBits(regular_survives);
    uint wave_base  = 0u;
    if (WaveIsFirstLane() && wave_count > 0u)
    {
        uint counter = INSTANCE_COUNT_SLOT + (late ? 1u : 0u);
        InterlockedAdd(triangle_dispatch_args[counter].group_count_x, wave_count, wave_base);
        uint end = min(wave_base + wave_count, max_instances);
        if (wave_base + wave_count > max_instances)
            InterlockedMin(triangle_dispatch_args[counter].group_count_x, max_instances);

        // Only the first row grows X. Each subsequent row is opened by the
        // wave that reserves its first slot. Y is reserved for split meshlets.
        if (wave_base < MESH_GRID_WIDTH)
            InterlockedMax(instance_dispatch_args[0].group_count_x, min(end, MESH_GRID_WIDTH));
        uint rows = (end + MESH_GRID_WIDTH - 1u) / MESH_GRID_WIDTH;
        if (rows > 1u && wave_base <= (rows - 1u) * MESH_GRID_WIDTH)
            InterlockedMax(instance_dispatch_args[0].group_count_z, rows);
    }
    wave_base  = WaveReadLaneFirst(wave_base);

    if (!regular_survives)
        return;

    uint slot = wave_base + lane_off;
    if (slot >= max_instances)
        return;

    SurvivingInstance si;
    const uint wave_rows = WaveActiveMax(meshlet_rows);
    if (wave_rows > 1u && WaveIsFirstLane())
        InterlockedMax(instance_dispatch_args[0].group_count_y, wave_rows);
    si.draw_index     = task.draw_index | (meshlet_rows > 1u ? survivor_split_draw : 0u);
    si.instance_index = instance_index | (drawn_early ? SURVIVING_INSTANCE_DRAWN_EARLY : 0u);
    surviving_instances[slot] = si;
}

[numthreads(INSTANCE_CULL_BATCH_SIZE, 1, 1)]
void main_cs(uint3 group_id : SV_GroupID, uint3 thread_id : SV_GroupThreadID)
{
    uint task_index = group_id.x + group_id.y * INSTANCE_CULL_DISPATCH_WIDTH;
    bool late = pass_bool(pass_instance_cull::late);
#if defined(API_D3D12) && !defined(API_METAL)
    if (late)
    {
        uint count = pass_uint(pass_instance_cull::task_count);
        uint base = task_index * INSTANCE_CULL_LATE_TASKS;
        if (base >= count)
            return;

        // Each wave checks its half of 32 adjacent tasks. A 64-lane wave
        // combines both masks. Smaller waves replay the original task loop.
        uint mask = 0xffffffffu;
        uint word = 0u;
        if (WaveGetLaneCount() == 32u || WaveGetLaneCount() == 64u)
        {
            uint task = base + (WaveGetLaneIndex() & 31u);
            word = task < count ? instance_visibility[task * 4u + 2u + (thread_id.x >> 5u)] : 0u;
            // A single remaining instance can be tested directly by the lane
            // holding its mask. Only multi-bit words need a full wave replay.
            if (countbits(word) == 1u)
            {
                uint lane = (thread_id.x & 32u) + firstbitlow(word);
                cull_task(task, uint3(lane, 0, 0), true, word);
                word = 0u;
            }
            uint2 bits = WaveActiveBallot(word != 0u).xy;
            mask = bits.x | bits.y;
        }
        while (mask != 0u)
        {
            uint bit = firstbitlow(mask);
            uint task = base + bit;
            if (task >= count)
                break;
            // Reuse the word already loaded by the ballot. Wave64 holds
            // the two 32-instance halves in corresponding lanes of each half.
            uint late_mask;
            if (WaveGetLaneCount() == 32u || WaveGetLaneCount() == 64u)
                late_mask = WaveReadLaneAt(word, bit + (WaveGetLaneIndex() & 32u));
            else
                late_mask = instance_visibility[task * 4u + 2u + (thread_id.x >> 5u)];
            if (WaveActiveAnyTrue(late_mask != 0u))
                cull_task(task, thread_id, true, late_mask);
            mask &= mask - 1u;
        }
        return;
    }
    // The first group in each block also handles the single-instance draws,
    // one per lane. Each task retains its own four visibility words for late.
    uint count = pass_uint(pass_instance_cull::task_count);
    if (task_index >= count)
        return;
    if (WaveGetLaneCount() == 32u || WaveGetLaneCount() == 64u)
    {
        if (task_index % INSTANCE_CULL_BATCH_SIZE == 0u)
        {
            uint t = task_index + thread_id.x;
            if (t < count && cull_tasks[min(t, count - 1u)].last_instance == 0u)
                cull_task(t, uint3(0, 0, 0), false, 0u, true);
        }
        if (cull_tasks[task_index].last_instance == 0u)
            return;
    }
    cull_task(task_index, thread_id, false, 0u);
#else
    if (late)
    {
        // A late group covers a run of tasks. Tasks past the end return at once.
        [loop]
        for (uint i = 0u; i < INSTANCE_CULL_LATE_TASKS; ++i)
            cull_task(task_index * INSTANCE_CULL_LATE_TASKS + i, thread_id, true, 0u);
        return;
    }
    cull_task(task_index, thread_id, false, 0u);
#endif
}
