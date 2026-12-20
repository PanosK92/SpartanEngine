/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========
#define CACHE_MESH_TREE_WIND_CURRENT_ONLY
#define CACHE_MESH_TREE_WIND
#include "common_meshlet.hlsl"
//====================

// depth/visibility pass mesh path, opaque emits position only, alpha emits slim uv+material for cutout ps
// one workgroup per survivor, the indirect group count bounds the dispatch

#ifdef VISIBILITY_ALPHA
#define DEPTH_ALPHA
#define VISIBILITY_PASS
#endif

#ifdef DEPTH_ALPHA
static const bool want_alpha = true;
#else
static const bool want_alpha = false;
#endif

struct MeshPrimitive
{
    bool cull_primitive : SV_CullPrimitive;
#ifdef VISIBILITY_PASS
    uint vis_id         : SV_PrimitiveID;
#endif
};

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
    // The final grid row may contain padding groups.
    const uint category   = want_alpha ? 1u : 0u;
    const uint mesh_group = pass_uint(pass_visible_triangles::meshlet_base) + group_id.x + group_id.y * MESH_GRID_WIDTH;
    const uint mesh_count = cull_phase[CULL_PHASE_MESHLET_DRAW_COUNT + category];
    const uint phase_base = cull_phase[CULL_PHASE_MESHLET_BASE_OPAQUE + category];
    const uint list_base  = meshlet_list_base(want_alpha) + phase_base;
    const uint mi_idx     = list_base + mesh_group;

    // Keep the draw and wind state local to avoid a lane-zero staging barrier.
    // The default 32 threads can each emit two vertices of a full meshlet.
    // A nonempty dispatch may have a partial last row. Pad with its first valid
    // record and emit zero primitives for those groups.
    MeshletInstance mi = meshlet_instances[mesh_group < mesh_count ? mi_idx : list_base];
    DrawData draw = indirect_draw_data[meshlet_instance_draw_index(mi)];
    MeshletBounds mb = meshlet_bounds[mi.meshlet_index];
    bool emit_mesh = mesh_group < mesh_count && (((draw.flags & 16u) != 0u) == want_alpha);
    uint vertex_count = emit_mesh ? min(meshlet_decode_vertex_count(mb), MESHLET_MAX_VERTICES) : 0u;
    uint triangle_count = emit_mesh ? min(meshlet_decode_triangle_count(mb), MESHLET_MAX_TRIANGLES) : 0u;
    SetMeshOutputCounts(vertex_count, triangle_count);
    uint first_vertex = draw.meshlet_vertex_base + meshlet_decode_first_vertex(mb);
    uint first_micro = draw.meshlet_micro_base + mb.first_micro;
    bool skip_backface = meshlet_skip_backface(draw);
    _draw = draw;
    cache_mesh_instance(draw, mi.instance_index, meshlet_instance_wind_slot(mi, draw.instance_offset));
#ifdef DEPTH_ALPHA
    float lod_fade = 2.0f;
    if (draw.instance_lod_distance != 0.0f)
    {
        lod_fade = stream_lod_coverage(draw.instance_lod_distance, mesh_transform[3].xyz);
    }
    else if ((draw.flags & draw_flag_impostor) == 0u && draw.impostor_uv_scale.x > 0.0f)
    {
        float f = compute_tree_impostor_fade(draw.impostor_center, draw.impostor_radius, draw.impostor_uv_scale.x, mesh_transform);
        lod_fade = (f > 0.0f && f < 1.0f) ? f : 2.0f;
    }
#endif

    // Loop over live vertices. Unrolling duplicates the entire displacement and wind path.
    [loop]
    for (uint v_index = tid; v_index < vertex_count; v_index += MESH_SHADER_NUMTHREADS)
    {
        float3 position_world;
        gbuffer_vertex clipped = meshlet_vertex(mi.instance_index, first_vertex, v_index, position_world);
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

#ifdef VISIBILITY_PASS
    // The material is uniform across the meshlet. Resolve its bin here to avoid chasing draw
    // and material pointers in both the full-screen classifier and every mixed-tile dispatch.
    MaterialParameters mat = material_parameters[draw.material_index];
    const uint bin = want_alpha ? VIS_CATEGORY_ALPHA : material_resolve_bin(mat);
    // A late draw can cross the block boundary even in its first dispatch.
    const uint relative = phase_base + mesh_group;
    const bool road = !want_alpha && relative != 0u && (mat.flags & VIS_ROAD_SURFACE) != 0u &&
        (mat.flags & ~VIS_ROAD_MATERIAL_FLAGS) == 0u && (draw.flags & VIS_ROAD_EXCLUDED_DRAW_FLAGS) == 0u &&
        mat.terrain_coating == 0.0f && mat.flake_strength == 0.0f;
    const uint tag = relative < MESH_GRID_MAX_GROUPS ? (road ? 0u : VIS_CATEGORY_TAG(bin)) : ((VIS_SECOND_BLOCK_TAG + category) << VIS_CATEGORY_SHIFT);
    const uint vis_base = tag | ((relative & VIS_MESHLET_MASK) << VIS_TRI_BITS);
#endif

    [loop]
    for (uint t_index = tid; t_index < triangle_count; t_index += MESH_SHADER_NUMTHREADS)
    {
        uint3 indices = meshlet_triangle(first_micro, t_index);
        MeshPrimitive prim;
        prim.cull_primitive = meshlet_cull_triangle(indices, skip_backface);
#ifdef VISIBILITY_PASS
        prim.vis_id = vis_base | t_index;
#endif
        out_primitives[t_index] = prim;
        out_indices[t_index]    = indices;
    }
}
