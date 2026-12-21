/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifdef INDIRECT_DRAW
#define RASTER_INTERIORS
#endif
#include "common_vertex_processing.hlsl"

#ifdef INDIRECT_DRAW
gbuffer_indirect_vertex main_vs(uint vertex_id : SV_VertexID, uint view_id : SV_ViewID)
{
    MeshletInstance instance;
    Vertex_PosUvNorTan input = pull_visible_triangle_vertex(vertex_id, instance);
    gbuffer_vertex vertex = transform_draw_vertex(input, instance.instance_index, view_id);
    return pack_gbuffer_indirect(vertex, meshlet_instance_draw_index(instance));
}
#else
// Tessellated depth and material passes must use the same projection.
gbuffer_vertex main_vs(Vertex_PosUvNorTan_Cpu input, uint instance_id : SV_InstanceID, uint view_id : SV_ViewID)
{
    _draw = draw_data[buffer_pass.draw_index];
    return transform_draw_vertex(to_full_vertex(input), instance_id, view_id);
}
#endif
