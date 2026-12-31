/*
Copyright(c) 2015-2027 Panos Karabelas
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
    if (_draw.instance_lod_distance != 0.0f)
        vertex.uv_misc.w = stream_lod_coverage(_draw.instance_lod_distance, mul(input.instance_transform, _draw.transform)[3].xyz);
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
    const bool distant = uv_misc.w < 0.0f;
    // Opposite sides of the same noise threshold keep the overlap hole-free.
    // Opaque bark also participates before returning from the cutout path.
    // Normal cutouts use 2 and fully faded-in crowns use -1. Neither needs a noise fetch.
    [branch] if (distant ? uv_misc.w < -1.0f : uv_misc.w < 1.5f)
    {
        float coverage = distant ? -uv_misc.w - 1.0f : uv_misc.w;
        float d = noise_blue(position.xy, false);
        if ((is_impostor || distant) ? (d < coverage) : (d >= coverage))
            discard;
    }
    if (!material.is_alpha_tested() && !is_impostor)
        return;

    // Preserve alpha coverage even when viewing a crown atlas edge-on or beyond 4 km.
    float alpha_threshold = (!distant && linearize_depth(position.z) >= 4000.0f) ? 0.0f : saturate(material.alpha_cutoff);
    [branch] if (material.is_hair())
        alpha_threshold = get_hair_alpha_threshold(position.xy, material.alpha_cutoff, is_taa_enabled());

    // impostor cards carry -(draw index + 1) in z so the texel lookup can reach their draw record,
    // opaque sub-meshes (bark) still need the cutout, their card is empty outside the baked silhouette
    if (is_impostor)
    {
        _draw = indirect_draw_data[(uint)round(-uv_misc.z) - 1u];
        if (!impostor_alpha_test(uv_misc.xy, GET_TEXTURE(material_texture_index_albedo), alpha_threshold))
            discard;
        return;
    }

#if defined(API_WEBGPU)
    // WebGPU expands the fixed sampler array into separate bindings.
    float a = distant
        ? GET_TEXTURE(material_texture_index_albedo).Sample(samplers[sampler_anisotropic_wrap], uv_misc.xy).a
        : GET_TEXTURE(material_texture_index_albedo).Sample(samplers[sampler_bilinear_wrap], uv_misc.xy).a;
#else
    // Select a single sampler before the implicit-derivative fetch. Selecting
    // between two sampled values can issue an anisotropic fetch for every leaf.
    uint filter_index = distant ? sampler_anisotropic_wrap : sampler_bilinear_wrap;
    float2 uv_dx = ddx(uv_misc.xy);
    float2 uv_dy = ddy(uv_misc.xy);
    if (!distant)
    {
        // A plain bilinear fetch picks its mip from the longest axis. A tilted leaf card then
        // reads a tiny mip and its separate leaves fuse into one solid lobe. Follow the shorter
        // axis, up to 4:1, and match the upscaling bias of the anisotropic color sampler.
        float axis_x = length(uv_dx);
        float axis_y = length(uv_dy);
        float major  = max(max(axis_x, axis_y), 1e-9f);
        float sharpen = max(min(axis_x, axis_y) / major, 0.25f);
        if (buffer_frame.resolution_output.x > buffer_frame.resolution_render.x)
            sharpen *= 0.5f * buffer_frame.resolution_render.x / buffer_frame.resolution_output.x;
        uv_dx *= sharpen;
        uv_dy *= sharpen;
    }
    float a = GET_TEXTURE(material_texture_index_albedo).SampleGrad(samplers[NonUniformResourceIndex(filter_index)], uv_misc.xy, uv_dx, uv_dy).a;
#endif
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
