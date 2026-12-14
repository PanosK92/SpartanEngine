/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "grass_instance.hlsl"

// Scatter meshes such as stone chips each sample a small patch of the same texture.
void apply_scatter_patch(GrassInstance instance, inout float4x4 transform)
{
    float patch_size = pass_float(pass_grass_draw::uv_patch);
    if (patch_size <= 0.0f)
        return;

    uint h = (asuint(instance.pos_x) * 73856093u) ^
             (asuint(instance.pos_z) * 19349663u) ^
             (instance.normal_yaw_scale * 83492791u);
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;

    _draw.uv_tiling = patch_size;
    _draw.uv_offset = float2(h & 0xffffu, h >> 16u) * (1.0f / 65535.0f) * (1.0f - patch_size);

    // Beyond the blend range, sink each chip to the midpoint of the terrain
    // fade and skip ground shading. Stagger the transition over a factor of two.
    float reach = pass_float(pass_grass_draw::blend_reach);
    float band  = buffer_frame.terrain_blend_height * material_parameters[buffer_pass.material_index].terrain_blend;
    if (reach > 0.0f && band > 0.0f)
    {
        float3 offset = float3(instance.pos_x, instance.pos_y, instance.pos_z) - buffer_frame.camera_position;
        float distance_limit = reach * lerp(1.0f, 2.0f, float((h * 0x9e3779b9u) >> 8) * (1.0f / 16777215.0f));
        if (dot(offset, offset) > distance_limit * distance_limit)
        {
            transform[3].y -= band * 0.5f;
            _draw.flags    |= 1u << 6;
        }
    }
}

gbuffer_vertex grass_vertex(Vertex_PosUvNorTan_Cpu cpu_input, uint instance_id, uint view_id)
{
    GrassInstance instance = grass_instances[pass_uint(pass_grass_draw::lod_base) + instance_id];
    Vertex_PosUvNorTan input = to_full_vertex(cpu_input);
    input.instance_transform = grass_instance_transform(instance);
    setup_grass_draw();
    apply_scatter_patch(instance, input.instance_transform);
    return transform_draw_vertex(input, instance_id, view_id);
}

#ifdef GRASS_SPECIALIZED
gbuffer_scatter_vertex main_vs(Vertex_PosUvNorTan_Cpu input, uint instance_id : SV_InstanceID, uint view_id : SV_ViewID)
{
    return pack_gbuffer_scatter(grass_vertex(input, instance_id, view_id));
}
#else
gbuffer_vertex main_vs(Vertex_PosUvNorTan_Cpu input, uint instance_id : SV_InstanceID, uint view_id : SV_ViewID)
{
    return grass_vertex(input, instance_id, view_id);
}
#endif
