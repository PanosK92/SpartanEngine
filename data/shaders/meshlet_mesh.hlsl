/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========
#define CACHE_MESH_TREE_WIND
#define RASTER_INTERIORS
#include "common_meshlet.hlsl"
//====================

// gbuffer mesh path, one workgroup per survivor, the indirect group count bounds the dispatch

#ifdef MESHLET_VISUALIZE
struct MeshletDebugVertex
{
    float4 position : SV_POSITION;
    nointerpolation uint meshlet_index : TEXCOORD0;
    nointerpolation uint triangle_base : TEXCOORD1;
};
#endif

struct MeshPrimitive
{
    bool cull_primitive : SV_CullPrimitive;
#ifdef MESHLET_VISUALIZE
    uint primitive_id : SV_PrimitiveID;
#endif
};

[outputtopology("triangle")]
[numthreads(MESHLET_MAX_VERTICES, 1, 1)]
void main_ms(
    uint3 group_id : SV_GroupID,
    uint3 thread_id : SV_GroupThreadID,
    out indices uint3 out_indices[MESHLET_MAX_TRIANGLES],
#ifdef MESHLET_VISUALIZE
    out vertices MeshletDebugVertex out_vertices[MESHLET_MAX_VERTICES],
#else
    out vertices gbuffer_indirect_vertex out_vertices[MESHLET_MAX_VERTICES],
#endif
    out primitives MeshPrimitive out_primitives[MESHLET_MAX_TRIANGLES]
)
{
    const uint tid = thread_id.x;
    // The final grid row may contain padding groups.
    const uint list_base  = pass_uint(pass_visible_triangles::region_base);
    const bool want_alpha = list_base != 0u;
    const uint category   = want_alpha ? 1u : 0u;
    const uint mesh_group = pass_uint(pass_visible_triangles::meshlet_base) + group_id.x + group_id.y * MESH_GRID_WIDTH;
    const uint mesh_count = cull_phase[CULL_PHASE_MESHLET_COUNT + category];
    const uint mi_idx     = list_base + mesh_group;

    // The meshlet and draw are uniform across the group. Read them directly like the depth path
    // instead of copying an entire DrawData and wind cache through shared memory in lane zero.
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

    if (tid < vertex_count)
    {
        float3 position_world;
        gbuffer_vertex clipped = meshlet_vertex(mi.instance_index, first_vertex, tid, position_world);
#ifdef MESHLET_VISUALIZE
        MeshletDebugVertex debug_vertex;
        debug_vertex.position = clipped.position;
        debug_vertex.meshlet_index = mi.meshlet_index;
        debug_vertex.triangle_base = mi_idx * MESHLET_MAX_TRIANGLES;
        out_vertices[tid] = debug_vertex;
#else
        out_vertices[tid] = pack_gbuffer_indirect(clipped, meshlet_instance_draw_index(mi));
#endif
        if (!skip_backface)
            gs_world[tid] = position_world;
    }

    // Two-sided meshlets only need their topology. Fixed-function rasterization
    // handles subpixel coverage without sharing projected vertices across lanes.
    if (!skip_backface)
        GroupMemoryBarrierWithGroupSync();

    [loop]
    for (uint t_index = tid; t_index < triangle_count; t_index += MESHLET_MAX_VERTICES)
    {
        uint3 indices = meshlet_triangle(first_micro, t_index);
        MeshPrimitive prim;
        prim.cull_primitive = meshlet_cull_triangle(indices, skip_backface);
#ifdef MESHLET_VISUALIZE
        prim.primitive_id = t_index;
#endif
        out_primitives[t_index] = prim;
        out_indices[t_index]    = indices;
    }
}
