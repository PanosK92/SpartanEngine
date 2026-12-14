/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========
#define CACHE_MESH_TREE_WIND
#include "common_meshlet.hlsl"
#undef MESH_SHADER_NUMTHREADS
#define MESH_SHADER_NUMTHREADS 64
//====================

// gbuffer mesh path, one workgroup per survivor, the indirect group count bounds the dispatch

#ifdef GBUFFER_ALPHA
static const bool want_alpha = true;
#else
static const bool want_alpha = false;
#endif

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

groupshared MeshletInstance gs_mi;
groupshared DrawData        gs_draw;
groupshared MeshletBounds   gs_mb;
groupshared uint            gs_vertex_count;
groupshared uint            gs_triangle_count;
groupshared uint            gs_first_vertex;
groupshared uint            gs_first_micro;
groupshared bool            gs_skip_backface;
groupshared bool            gs_emit;

[outputtopology("triangle")]
[numthreads(MESH_SHADER_NUMTHREADS, 1, 1)]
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
    const uint category   = want_alpha ? 1u : 0u;
    const uint mesh_group = group_id.x + group_id.y * MESH_GRID_WIDTH;
    const uint mesh_count = cull_phase[CULL_PHASE_MESHLET_COUNT + category];
    const uint mi_idx     = meshlet_list_base(want_alpha) + mesh_group;

    if (tid == 0)
    {
        gs_emit           = false;
        gs_vertex_count   = 0u;
        gs_triangle_count = 0u;
        gs_first_vertex   = 0u;
        gs_first_micro    = 0u;
        gs_skip_backface  = false;

        if (mesh_group < mesh_count)
        {
            gs_mi   = meshlet_instances[mi_idx];
            gs_draw = indirect_draw_data[meshlet_instance_draw_index(gs_mi)];
            gs_mb   = meshlet_bounds[gs_mi.meshlet_index];

            const bool is_alpha = (gs_draw.flags & 16u) != 0u;
            gs_emit             = (is_alpha == want_alpha);

            if (gs_emit)
            {
                gs_vertex_count   = min(meshlet_decode_vertex_count(gs_mb), MESHLET_MAX_VERTICES);
                gs_triangle_count = min(meshlet_decode_triangle_count(gs_mb), MESHLET_MAX_TRIANGLES);
                gs_first_vertex   = gs_draw.meshlet_vertex_base + meshlet_decode_first_vertex(gs_mb);
                gs_first_micro    = gs_draw.meshlet_micro_base + gs_mb.first_micro;
                gs_skip_backface  = meshlet_skip_backface(gs_draw);
                cache_mesh_instance(gs_draw, gs_mi.instance_index, meshlet_instance_wind_slot(gs_mi, gs_draw.instance_offset));
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // dxc rejects more than one SetMeshOutputCounts site, even on exclusive paths
    SetMeshOutputCounts(gs_vertex_count, gs_triangle_count);
    if (!gs_emit)
    {
        return;
    }

    _draw = gs_draw;

    const uint vertex_loops = (MESHLET_MAX_VERTICES + MESH_SHADER_NUMTHREADS - 1) / MESH_SHADER_NUMTHREADS;
    [unroll]
    for (uint v_loop = 0; v_loop < vertex_loops; v_loop++)
    {
        uint v_index = tid + v_loop * MESH_SHADER_NUMTHREADS;
        if (v_index >= gs_vertex_count)
        {
            continue;
        }

        float3 position_world;
        gbuffer_vertex clipped = meshlet_vertex(gs_mi.instance_index, gs_first_vertex, v_index, position_world);
#ifdef MESHLET_VISUALIZE
        MeshletDebugVertex debug_vertex;
        debug_vertex.position = clipped.position;
        debug_vertex.meshlet_index = gs_mi.meshlet_index;
        debug_vertex.triangle_base = mi_idx * MESHLET_MAX_TRIANGLES;
        out_vertices[v_index] = debug_vertex;
#else
        out_vertices[v_index] = pack_gbuffer_indirect(clipped, meshlet_instance_draw_index(gs_mi));
#endif
        if (!gs_skip_backface)
            gs_world[v_index] = position_world;
    }

    // Two-sided meshlets only need their topology. Fixed-function rasterization
    // handles subpixel coverage without sharing projected vertices across lanes.
    if (!gs_skip_backface)
        GroupMemoryBarrierWithGroupSync();

    const uint triangle_loops = (MESHLET_MAX_TRIANGLES + MESH_SHADER_NUMTHREADS - 1) / MESH_SHADER_NUMTHREADS;
    [unroll]
    for (uint t_loop = 0; t_loop < triangle_loops; t_loop++)
    {
        uint t_index = tid + t_loop * MESH_SHADER_NUMTHREADS;
        if (t_index >= gs_triangle_count)
        {
            continue;
        }

        uint3 indices = meshlet_triangle(gs_first_micro, t_index);
        MeshPrimitive prim;
        prim.cull_primitive = meshlet_cull_triangle(indices, gs_skip_backface);
#ifdef MESHLET_VISUALIZE
        prim.primitive_id = t_index;
#endif
        out_primitives[t_index] = prim;
        out_indices[t_index]    = indices;
    }
}
