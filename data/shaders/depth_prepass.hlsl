/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common_vertex_processing.hlsl"

// Tessellated draws use gbuffer_v in both passes. Only the vertex-pulling path
// needs a separate prepass vertex shader to pass cutout data to the pixel stage.
#ifdef INDIRECT_DRAW
gbuffer_vertex main_vs(uint vertex_id : SV_VertexID, uint view_id : SV_ViewID)
{
    MeshletInstance mi;
    Vertex_PosUvNorTan input = pull_visible_triangle_vertex(vertex_id, mi);
    gbuffer_vertex vertex = transform_draw_vertex(input, mi.instance_index, view_id);

    vertex.uv_misc.w = 2.0f;
    if ((_draw.flags & draw_flag_impostor) != 0u)
    {
        vertex.uv_misc.z = -1.0f - (float)meshlet_instance_draw_index(mi);
    }
    return vertex;
}

#elif defined(VISIBILITY_OPAQUE)
[earlydepthstencil]
uint main_ps(uint vis_id : SV_PrimitiveID) : SV_Target0
{
    return vis_id;
}

#else
void test_cutout(uint material_index, float4 uv_misc, float4 position)
{
    pass_load_draw_data_from_vertex(material_index);

    MaterialParameters material = GetMaterial();
    const bool is_impostor = uv_misc.z < -0.5f;
    if (!material.is_alpha_tested() && !is_impostor)
    {
        return;
    }

    // complementary screen-door dither across the 3D-tree <-> impostor transition band
    if (uv_misc.w < 1.5f)
    {
        float d = noise_blue(position.xy, false);
        if (is_impostor ? (d < uv_misc.w) : (d >= uv_misc.w))
            discard;
    }

    const float alpha_threshold = material.is_hair()
        ? get_hair_alpha_threshold(position.xy, material.alpha_cutoff, is_taa_enabled())
        : ((linearize_depth(position.z) >= 4000.0f) ? 0.0f : saturate(material.alpha_cutoff));

    // impostor cards carry -(draw index + 1) in z so the texel lookup can reach their draw record,
    // opaque sub-meshes (bark) still need the cutout, their card is empty outside the baked silhouette
    if (is_impostor)
    {
        _draw = indirect_draw_data[(uint)round(-uv_misc.z) - 1u];
        if (!impostor_alpha_test(uv_misc.xy, GET_TEXTURE(material_texture_index_albedo), alpha_threshold))
            discard;
        return;
    }

    float a = GET_TEXTURE(material_texture_index_albedo).Sample(samplers[sampler_bilinear_wrap], uv_misc.xy).a;
    if (a <= alpha_threshold)
        discard;
}

#ifdef VISIBILITY_ALPHA
uint main_ps(depth_mesh_vertex vertex, uint vis_id : SV_PrimitiveID) : SV_Target0
{
    test_cutout(vertex.material_index, vertex.uv_misc, vertex.position);
    return vis_id;
}
#elif defined(DEPTH_MESH_ALPHA)
void main_ps(depth_mesh_vertex vertex)
{
    test_cutout(vertex.material_index, vertex.uv_misc, vertex.position);
}
#else
void main_ps(gbuffer_vertex vertex)
{
    test_cutout(vertex.material_index, vertex.uv_misc, vertex.position);
}
#endif
#endif
