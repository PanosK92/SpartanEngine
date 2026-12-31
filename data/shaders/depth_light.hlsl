/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===========================
#include "common.hlsl"
#include "common_terrain.hlsl"
#include "common_vertex_processing.hlsl"
//======================================

#if defined(VIRTUAL_SHADOW)
#include "virtual_shadow.hlsl"
StructuredBuffer<uint4> vsm_visible : register(t97);
StructuredBuffer<uint4> vsm_slots   : register(t98);
#if defined(API_D3D12) || defined(API_WEBGPU)
StructuredBuffer<uint>  vsm_offsets : register(t99);
#endif
#endif

// Cutouts need the wind-displaced world position because SV_POSITION is in light space.
struct shadow_vertex
{
    precise float4 position             : SV_POSITION;
    float3 position_world               : TEXCOORD0;
    float2 uv                           : TEXCOORD1;
    nointerpolation uint material_index : TEXCOORD2;
#if defined(VIRTUAL_SHADOW)
    float4 tile_clip                    : SV_ClipDistance0;
#endif
};

shadow_vertex main_vs(Vertex_PosUvNorTan_Cpu cpu_input, uint instance_id : SV_InstanceID
#if defined(API_D3D12) && defined(SP_BASE_INSTANCE)
    , uint start_instance : SV_StartInstanceLocation
#endif
)
{
    Vertex_PosUvNorTan input = to_full_vertex(cpu_input);
#if defined(API_D3D12) && defined(SP_BASE_INSTANCE)
    // Vulkan already includes firstInstance in SV_InstanceID.
    instance_id += start_instance;
#endif
#if defined(SHADOW_GPU_DRIVEN) || defined(VIRTUAL_SHADOW)
#if defined(VIRTUAL_SHADOW)
#if defined(API_D3D12) || defined(API_WEBGPU)
    // D3D12, Metal and WebGPU draw with firstInstance zero and supply their own visible range.
    instance_id += vsm_offsets[pass_uint(pass_depth_light::instance_base)];
#endif
    uint4 visible            = vsm_visible[instance_id];
#else
    uint2 visible            = shadow_visible[instance_id];
#endif
    _draw                    = draw_data[visible.x];
    input.instance_transform = pull_instance_transform(visible.y, 0u);
    instance_id              = visible.y;
#else
    // CPU batches encode the draw record in firstInstance and contain only non-instanced meshes.
    const bool is_multi_draw = buffer_pass.draw_index == 0xffffffffu;
    _draw                    = draw_data[is_multi_draw ? instance_id : buffer_pass.draw_index];
    if (is_multi_draw)
    {
        instance_id = _draw.instance_index;
    }
    else
    {
        // Direct draws start at zero on every API. Pull the same transform as the camera pass.
        uint base = pass_uint(pass_depth_light::instance_base);
        input.instance_transform = pull_instance_transform(base, instance_id);
        instance_id += base;
    }
#endif

    uint index_light = pass_uint(pass_depth_light::light_index);
    uint index_array = pass_uint(pass_depth_light::array_index);

    // validate light index to prevent out-of-bounds buffer access
#if defined(API_WEBGPU)
    // tint can't take the length of a buffer of row major matrices, webgpu clamps out of bounds reads anyway
    if (index_array >= 6)
        return (shadow_vertex)0;
#else
    uint light_count, light_stride;
    light_parameters.GetDimensions(light_count, light_stride);
    if (index_light >= light_count || index_array >= 6)
        return (shadow_vertex)0;
#endif

    float3 position_world          = 0.0f;
    float3 position_world_previous = 0.0f;
    gbuffer_vertex vertex          = transform_to_world_space(input, instance_id, _draw.transform, position_world, position_world_previous);

    // the camera passes displace tessellated terrain in the domain shader, this pass has no hull or domain
    // stage so the same displacement is applied per vertex here, otherwise the shadow is cast by flat ground
    MaterialParameters material = material_parameters[_draw.material_index];
    Surface surface;
    surface.flags = material.flags;
    if (surface.is_terrain() && surface.is_tessellated())
    {
        float distance_to_camera = fast_length(position_world - get_camera_position());
        float fade               = terrain_displacement_fade(distance_to_camera);
        if (fade > 0.0f)
        {
            float height    = terrain_displacement(material, position_world, vertex.normal, vertex.uv_misc.xy);
            position_world += vertex.normal * height * fade;
        }
    }

    shadow_vertex output;
#if defined(VIRTUAL_SHADOW)
    // Clip to all four sides of this padded tile so large triangles cannot touch neighbouring pages.
    uint4 slot            = vsm_slots[visible.z];
    float3 projected      = vsm_project(position_world, index_light);
    float2 page_uv        = projected.xy / vsm_page_size(slot.z) - float2(asint(slot.xy));
    float2 tile           = page_uv * vsm_page_texels + vsm_border;
    output.tile_clip      = float4(tile, vsm_tile_size - tile);
    output.position       = float4(uv_to_ndc((vsm_pool_origin(visible.z) + tile) / vsm_atlas_size), projected.z, 1.0f);
#else
    output.position       = mul(float4(position_world, 1.0f), light_parameters[index_light].transform[index_array]);
#endif
    output.position_world = position_world;
    output.uv             = vertex.uv_misc.xy;
    output.material_index = _draw.material_index;
    return output;
}

void main_ps(shadow_vertex vertex)
{
    pass_load_draw_data_from_vertex(vertex.material_index);
    MaterialParameters material = GetMaterial();
    float alpha_threshold       = material.is_hair()
        ? get_hair_alpha_threshold(vertex.position.xy, material.alpha_cutoff, false)
        : get_alpha_threshold(vertex.position_world, material.alpha_cutoff);

    if (material.has_texture_albedo() && GET_TEXTURE(material_texture_index_albedo).Sample(samplers[sampler_anisotropic_wrap], vertex.uv).a <= alpha_threshold)
        discard;
}
