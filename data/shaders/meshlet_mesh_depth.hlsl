/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========
#define CACHE_MESH_TREE_WIND_CURRENT_ONLY
#define CACHE_MESH_TREE_WIND_PER_THREAD
#define CACHE_MESH_TREE_WIND
#include "common.hlsl"
//====================

// depth/visibility pass mesh path, opaque emits position only, alpha emits slim uv+material for cutout ps
// one workgroup per survivor, the indirect group count bounds the dispatch

#ifdef VISIBILITY_ALPHA
#define DEPTH_ALPHA
#define VISIBILITY_PASS
#endif

// the opaque and alpha halves are separate shader variants, so the half is a compile time constant
// it used to come from a push constant, which never landed in the mesh stage and filtered out every survivor
#ifdef DEPTH_ALPHA
static const bool want_alpha = true;
#else
static const bool want_alpha = false;
#endif

// the late variants draw only the meshlets the late cull appended after the early survivors
#ifdef DEPTH_LATE
static const bool want_late = true;
#else
static const bool want_late = false;
#endif

struct MeshPrimitive
{
    bool cull_primitive : SV_CullPrimitive;
#ifdef VISIBILITY_PASS
    uint vis_id         : SV_PrimitiveID;
#endif
};

groupshared float3          gs_world[MESHLET_MAX_VERTICES];

[outputtopology("triangle")]
[numthreads(MESH_SHADER_NUMTHREADS, 1, 1)]
void main_ms(
    uint3 group_id : SV_GroupID,
    uint3 thread_id : SV_GroupThreadID,
    out indices uint3 out_indices[MESHLET_MAX_TRIANGLES],
#ifdef DEPTH_ALPHA
    out vertices depth_mesh_vertex out_vertices[MESHLET_MAX_VERTICES],
#else
    out vertices depth_mesh_position out_vertices[MESHLET_MAX_VERTICES],
#endif
    out primitives MeshPrimitive out_primitives[MESHLET_MAX_TRIANGLES]
)
{
    const uint tid = thread_id.x;
    // Each material category dispatches only its compacted half of the list.
    uint meshlet_capacity, meshlet_stride;
    meshlet_instances.GetDimensions(meshlet_capacity, meshlet_stride);
    // the grid rounds up to whole rows, groups past the meshlet count emit nothing
    const uint mesh_group = group_id.x + group_id.y * MESH_GRID_WIDTH;
    const uint mesh_count = cull_phase[CULL_PHASE_MESHLET_COUNT + (want_late ? 2u : 0u) + (want_alpha ? 1u : 0u)];
    uint mi_idx           = mesh_group + (want_alpha ? meshlet_capacity / 2u : 0u);
    if (want_late)
        mi_idx += cull_phase[want_alpha ? CULL_PHASE_MESHLET_BASE_ALPHA : CULL_PHASE_MESHLET_BASE_OPAQUE];

    // Keep the draw and wind state local to avoid a lane-zero staging barrier.
    // The default 32 threads can each emit two vertices of a full meshlet.
    // A nonempty dispatch may have a partial last row. Pad with its first valid
    // record and emit zero primitives for those groups.
    MeshletInstance mi = meshlet_instances[mesh_group < mesh_count ? mi_idx : mi_idx - mesh_group];
    DrawData draw = indirect_draw_data[meshlet_instance_draw_index(mi)];
    MeshletBounds mb = meshlet_bounds[mi.meshlet_index];
    bool emit_mesh = mesh_group < mesh_count && (((draw.flags & 16u) != 0u) == want_alpha);
    uint vertex_count = emit_mesh ? min(meshlet_decode_vertex_count(mb), MESHLET_MAX_VERTICES) : 0u;
    uint triangle_count = emit_mesh ? min(meshlet_decode_triangle_count(mb), MESHLET_MAX_TRIANGLES) : 0u;
    SetMeshOutputCounts(vertex_count, triangle_count);
    uint first_vertex = draw.meshlet_vertex_base + meshlet_decode_first_vertex(mb);
    uint first_micro = draw.meshlet_micro_base + mb.first_micro;
    bool skip_backface = (draw.flags & 9u) != 0u;
    _draw = draw;
    cache_mesh_instance(draw, mi.instance_index, meshlet_instance_wind_slot(mi, draw.instance_offset));
#ifdef DEPTH_ALPHA
    float lod_fade = 2.0f;
    if ((draw.flags & draw_flag_impostor) == 0u && draw.impostor_uv_scale.x > 0.0f)
    {
        float f = compute_tree_impostor_fade(draw.impostor_center, draw.impostor_radius, draw.impostor_uv_scale.x, mesh_transform);
        lod_fade = (f > 0.0f && f < 1.0f) ? f : 2.0f;
    }
#endif

    const uint vertex_loops = (MESHLET_MAX_VERTICES + MESH_SHADER_NUMTHREADS - 1) / MESH_SHADER_NUMTHREADS;
    [unroll]
    for (uint v_loop = 0; v_loop < vertex_loops; v_loop++)
    {
        uint v_index = tid + v_loop * MESH_SHADER_NUMTHREADS;
        if (v_index >= vertex_count)
        {
            continue;
        }

        uint local_vertex_id  = meshlet_vertices[first_vertex + v_index];
        uint global_vertex_id = local_vertex_id + draw.geometry_vertex_offset;
        Vertex_PosUvNorTan input = pull_vertex_cached(global_vertex_id);

        float3 position_world             = 0.0f;
        float3 position_world_previous    = 0.0f;
        float3 position_relative          = 0.0f;
        float3 position_relative_previous = 0.0f;
        gbuffer_vertex vertex             = transform_to_world_space(input, mi.instance_index, draw.transform, position_world, position_world_previous, position_relative, position_relative_previous);
        vertex.material_index             = draw.material_index;
        gbuffer_vertex clipped            = transform_to_clip_space(vertex, position_relative, position_relative_previous, 0);

#ifdef DEPTH_ALPHA
        depth_mesh_vertex out_v;
        out_v.position       = clipped.position;
        out_v.uv_misc        = clipped.uv_misc;
        out_v.uv_misc.w      = lod_fade;
        if ((draw.flags & draw_flag_impostor) != 0u)
        {
            out_v.uv_misc.z = -1.0f - (float)meshlet_instance_draw_index(mi);
        }
        out_v.material_index = clipped.material_index;
        out_v.view_id        = clipped.view_id;
        out_vertices[v_index] = out_v;
#else
        depth_mesh_position out_v;
        out_v.position        = clipped.position;
        out_vertices[v_index] = out_v;
#endif
        if (!skip_backface)
            gs_world[v_index] = position_world;
    }

    // Two-sided meshlets only need their topology. Fixed-function rasterization
    // handles subpixel coverage without sharing projected vertices across lanes.
    if (!skip_backface)
        GroupMemoryBarrierWithGroupSync();

    const uint triangle_loops = (MESHLET_MAX_TRIANGLES + MESH_SHADER_NUMTHREADS - 1) / MESH_SHADER_NUMTHREADS;
    [unroll]
    for (uint t_loop = 0; t_loop < triangle_loops; t_loop++)
    {
        uint t_index = tid + t_loop * MESH_SHADER_NUMTHREADS;
        if (t_index >= triangle_count)
        {
            continue;
        }

        uint corner = first_micro + t_index * 3u;
        uint i0     = meshlet_micro_index_load(corner + 0u);
        uint i1     = meshlet_micro_index_load(corner + 1u);
        uint i2     = meshlet_micro_index_load(corner + 2u);

        bool cull = false;

        if (!skip_backface)
        {
            float3 p0w = gs_world[i0];
            float3 p1w = gs_world[i1];
            float3 p2w = gs_world[i2];
            float3 face_normal = cross(p1w - p0w, p2w - p0w);
            float3 view_dir    = p0w - buffer_frame.camera_position;
            cull = dot(face_normal, view_dir) > 0.0f;
        }

        MeshPrimitive prim;
        prim.cull_primitive     = cull;
#ifdef VISIBILITY_PASS
        prim.vis_id             = VIS_FLAG_MESHLET | ((mi_idx & VIS_MESHLET_MASK) << VIS_TRI_BITS) | (t_index & VIS_TRI_MASK);
#endif
        out_primitives[t_index] = prim;
        out_indices[t_index]    = uint3(i0, i1, i2);
    }
}
