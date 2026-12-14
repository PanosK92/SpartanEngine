/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ======================
#include "common_vertex_processing.hlsl"
//=================================

// debug pass that draws every post-cull indirect entry to debug_output as a flat hashed color
// uses depth read-equal so only the visible fragment of each meshlet is colored

struct vis_vertex
{
    float4 position                    : SV_POSITION;
    nointerpolation uint meshlet_index : TEXCOORD0;
    nointerpolation uint draw_id       : TEXCOORD1;
};

float3 meshlet_color(uint id)
{
    uint h  = hash_mix(id + 0x9e3779b9u);
    float r = ((h      ) & 0xffu) / 255.0f;
    float g = ((h >> 8 ) & 0xffu) / 255.0f;
    float b = ((h >> 16) & 0xffu) / 255.0f;
    // lift saturation a bit so adjacent meshlets read clearly
    float3 c = float3(r, g, b);
    return lerp(0.15f, 1.0f, c);
}

vis_vertex main_vs(uint vertex_id : SV_VertexID, uint view_id : SV_ViewID)
{
    MeshletInstance mi;
    Vertex_PosUvNorTan input = pull_visible_triangle_vertex(vertex_id, mi);
    gbuffer_vertex base = transform_draw_vertex(input, mi.instance_index, view_id);

    vis_vertex o;
    o.position      = base.position;
    o.meshlet_index = mi.meshlet_index;
    o.draw_id       = pass_uint(pass_visible_triangles::region_base);
    return o;
}

float4 main_ps(vis_vertex v, uint primitive_id : SV_PrimitiveID) : SV_Target0
{
    // f3_value.x: 0 = color by global meshlet index, 1 = color by post-cull draw id
    uint id = pass_bool(pass_meshlet_visualize::color_by_draw_id) ? v.draw_id + primitive_id : v.meshlet_index;
    return float4(meshlet_color(id), 1.0f);
}
