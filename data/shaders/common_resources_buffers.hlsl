/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_RESOURCES_BUFFERS
#define SPARTAN_COMMON_RESOURCES_BUFFERS

#include "shared_buffers.h"
#include "common_resources_bindless.hlsl"

// buffers
#if defined(API_D3D12) || defined(API_WEBGPU)
// d3d12 path: root 32-bit constants at b1 (vk::push_constant is ignored by dxil), webgpu has no push constants either
cbuffer BufferPass : register(b1) { PassBufferData buffer_pass; };
#else
[[vk::push_constant]]
PassBufferData buffer_pass;
#endif
cbuffer BufferFrame : register(b0) { FrameBufferData buffer_frame; };

// easy access to buffer_frame members
bool is_taa_enabled()                    { return any(buffer_frame.taa_jitter_current); }
bool is_ray_traced_reflections_enabled() { return buffer_frame.options & uint(1U << 0); }
bool is_ssao_enabled()                   { return buffer_frame.options & uint(1U << 1); }
#ifdef RT_SHADOWS_ONLY
bool is_ray_traced_shadows_enabled()
{
    return true;
}

bool is_restir_pt_enabled()
{
    return false;
}
#else
bool is_ray_traced_shadows_enabled()
{
    return (buffer_frame.options & frame_option::rt_shadows) != 0u;
}
bool is_restir_pt_enabled()              { return buffer_frame.options & uint(1U << 3); }
#endif
bool is_ray_traced_shadow_enabled_for_light(bool directional)
{
    uint group_mask = directional ? frame_option::rt_sun_shadows : frame_option::rt_local_shadows;
    return (buffer_frame.options & group_mask) != 0u;
}

bool is_ray_traced_gi_enabled()          { return buffer_frame.options & uint(1U << 4); }
bool is_subsurface_diffusion_enabled()   { return buffer_frame.options & uint(1U << 5); }
bool is_cloud_motion_enabled()           { return buffer_frame.options & uint(1U << 6); }
bool is_split_rc_enabled()
{
    return (buffer_frame.options & (1u << 7)) != 0u;
}

// per-draw data is stored in a static so both vertex and pixel shaders can access it
// vertex shaders populate this from the appropriate buffer (draw_data for cpu-driven, indirect_draw_data via MeshletInstance for gpu-driven)
static DrawData _draw;

// per-draw accessors - read from the static draw data populated by the vertex shader entry point
matrix pass_get_transform()          { return _draw.transform; }
matrix pass_get_transform_previous() { return _draw.transform_previous; }
uint   pass_get_material_index()     { return _draw.material_index; }

// pass-level state - read from push constant (works in both raster and compute shaders)
bool pass_is_transparent() { return buffer_pass.is_transparent != 0; }
bool pass_is_opaque()      { return buffer_pass.is_transparent == 0; }
uint pass_get_eye_index()  { return buffer_pass.eye_index; }

// stereo/per-eye matrix selectors
// compute passes run once per eye and push buffer_pass.eye_index so view-dependent math picks
// the correct eye; raster passes with SV_ViewID can pass the view id through this path as well.
// when multiview is off the right-eye members are not populated and these collapse to the
// primary matrices.
bool is_multiview_active()            { return buffer_frame.is_multiview != 0; }
// resolved once at the entry point, these are asked for dozens of times in the ray tracing shaders
static const bool   right_eye_active       = is_multiview_active() && buffer_pass.eye_index == 1;
static const float3 camera_position_active = right_eye_active ? buffer_frame.camera_position_right : buffer_frame.camera_position;
bool pass_is_right_eye()              { return right_eye_active; }

matrix get_view()                     { return pass_is_right_eye() ? buffer_frame.view_right                     : buffer_frame.view; }
matrix get_view_inverted()            { return pass_is_right_eye() ? buffer_frame.view_inverted_right            : buffer_frame.view_inverted; }
matrix get_projection()               { return pass_is_right_eye() ? buffer_frame.projection_right               : buffer_frame.projection; }
matrix get_projection_inverted()      { return pass_is_right_eye() ? buffer_frame.projection_inverted_right      : buffer_frame.projection_inverted; }
matrix get_view_projection()          { return pass_is_right_eye() ? buffer_frame.view_projection_right          : buffer_frame.view_projection; }
matrix get_view_projection_inverted() { return pass_is_right_eye() ? buffer_frame.view_projection_inverted_right : buffer_frame.view_projection_inverted; }
matrix get_view_projection_previous() { return pass_is_right_eye() ? buffer_frame.view_projection_previous_right : buffer_frame.view_projection_previous; }
matrix get_view_projection_previous_unjittered() { return pass_is_right_eye() ? buffer_frame.view_projection_previous_unjittered_right : buffer_frame.view_projection_previous_unjittered; }
float3 get_camera_position()          { return camera_position_active; }

// explicit-view variants: used by raster pixel shaders in multiview passes where a single draw
// covers both eyes, so buffer_pass.eye_index is static and the per-fragment eye must be
// selected from the interpolated SV_ViewID propagated through the vertex payload.
bool   is_right_eye_for_view(uint view_id)            { return is_multiview_active() && view_id == 1; }
matrix get_view_for_view(uint view_id)                { return is_right_eye_for_view(view_id) ? buffer_frame.view_right                     : buffer_frame.view; }
matrix get_view_inverted_for_view(uint view_id)       { return is_right_eye_for_view(view_id) ? buffer_frame.view_inverted_right            : buffer_frame.view_inverted; }
matrix get_view_projection_for_view(uint view_id)     { return is_right_eye_for_view(view_id) ? buffer_frame.view_projection_right          : buffer_frame.view_projection; }
matrix get_view_projection_inverted_for_view(uint v)  { return is_right_eye_for_view(v)       ? buffer_frame.view_projection_inverted_right : buffer_frame.view_projection_inverted; }
float3 get_camera_position_for_view(uint view_id)     { return is_right_eye_for_view(view_id) ? buffer_frame.camera_position_right          : buffer_frame.camera_position; }

// pass parameters, slot comes from the pass_* tables in shared_buffers.h
float  pass_float(uint slot)  { return buffer_pass.values[slot / 4][slot % 4]; }
float2 pass_float2(uint slot) { return float2(pass_float(slot), pass_float(slot + 1)); }
float3 pass_float3(uint slot) { return float3(pass_float(slot), pass_float(slot + 1), pass_float(slot + 2)); }
float4 pass_float4(uint slot) { return float4(pass_float(slot), pass_float(slot + 1), pass_float(slot + 2), pass_float(slot + 3)); }
uint   pass_uint(uint slot)   { return asuint(pass_float(slot)); }
bool   pass_bool(uint slot)   { return pass_uint(slot) != 0; }

// helper to populate _draw from the appropriate source
void pass_load_draw_data_from_buffer()          { _draw = draw_data[buffer_pass.draw_index]; }
void pass_load_draw_data_from_vertex(uint mi)   { _draw.material_index = mi; } // pixel shader: restore material_index from vertex output

// Compact GPU texture layout, matching gpu_texture_types in Renderer::UpdateMaterials.
// Roughness, metalness, occlusion and height use Packed; alpha uses Color.a.
static const uint material_texture_slots_per_type  = 4;
static const uint material_texture_index_albedo    = 0 * material_texture_slots_per_type;
static const uint material_texture_index_normal    = 1 * material_texture_slots_per_type;
static const uint material_texture_index_emission  = 2 * material_texture_slots_per_type;
static const uint material_texture_index_packed    = 3 * material_texture_slots_per_type;

static const uint sampler_compare_depth         = 0;
static const uint sampler_point_clamp           = 0;
static const uint sampler_point_clamp_border    = 1;
static const uint sampler_point_wrap            = 2;
static const uint sampler_bilinear_clamp        = 3;
static const uint sampler_bilinear_clamp_border = 4;
static const uint sampler_bilinear_wrap         = 5;
static const uint sampler_trilinear_clamp       = 6;
static const uint sampler_anisotropic_wrap      = 7;

// Material IDs must survive the RGBA16F normal targets without rounding above 2048.
// Use normal, finite half-float bit patterns for all 16384 material records.
float pack_material_index(uint index) { return f16tof32(index + 0x0400u); }
uint unpack_material_index(float value) { return max(f32tof16(value), 0x0400u) - 0x0400u; }

// bindless array access
uint get_material_texture_index(uint material_index, uint texture_slot)
{
    return material_parameters[material_index].texture_indices[texture_slot];
}
#define GET_TEXTURE(index_texture) material_textures[NonUniformResourceIndex(get_material_texture_index(pass_get_material_index(), index_texture))]
MaterialParameters GetMaterial() { return material_parameters[pass_get_material_index()]; }
#define GET_SAMPLER(index_sampler) samplers[index_sampler]

#endif
