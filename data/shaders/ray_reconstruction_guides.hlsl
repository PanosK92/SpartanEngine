/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ====================
#include "common.hlsl"
#include "restir_material_factors.hlsl"
//===============================

// surface guides for dlss ray reconstruction, it divides the noisy frame by the two albedos before filtering
// tex      = specular signal, hit distance in alpha
// tex_uav  = diffuse albedo
// tex_uav2 = specular albedo
// tex_uav3 = world normal, linear roughness in alpha
// tex_uav4 = motion of what the surface reflects, in the units of the velocity buffer

// how far the reflected image moved since the last frame, it sits behind the surface by the distance the ray travelled
float2 get_reflection_velocity(float2 uv, float3 position, float hit_distance, float roughness)
{
    float4 velocity        = tex_velocity.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0);
    float  previous_view_z = abs(velocity.w);
    float4 previous_clip   = mul(float4(position, 1.0f), get_view_projection_previous_unjittered());
    if (!isfinite(previous_view_z) || previous_view_z <= 0.0f || previous_view_z >= FLT_MAX_16U || previous_clip.w <= 1e-4f)
        return velocity.xy;

    // a car and its cabin travel with the camera, what they reflect stays roughly where it is on them
    float3 camera_delta  = get_camera_position() - buffer_frame.camera_position_previous;
    float  camera_move   = length(camera_delta);
    float2 previous_ndc  = uv_to_ndc(render_uv_to_screen_uv(uv)) - buffer_frame.taa_jitter_current - velocity.xy;
    float2 focal         = max(abs(float2(buffer_frame.projection_previous[0][0], buffer_frame.projection_previous[1][1])), 1e-4f);
    float3 previous_view = float3(previous_ndc / focal, 1.0f) * previous_view_z;
    float3 surface_delta = position - buffer_frame.camera_position_previous - mul((float3x3)buffer_frame.view_previous, previous_view);
    float  attached      = camera_move > 0.002f ? 1.0f - smoothstep(0.15f, 0.5f, length(surface_delta - camera_delta) / camera_move) : 0.0f;

    // a rough lobe looks glued to its surface, a mirror shows the image at its full depth
    float  smoothness    = 1.0f - roughness;
    float  dominant      = saturate(smoothness * (sqrt(smoothness) + roughness));
    float3 image         = position + normalize(position - get_camera_position()) * (hit_distance * dominant);
    float4 image_clip    = mul(float4(image, 1.0f), get_view_projection_previous_unjittered());
    if (image_clip.w <= 1e-4f)
        return velocity.xy;

    float2 parallax = previous_clip.xy / previous_clip.w - image_clip.xy / image_clip.w;
    return velocity.xy + parallax * (1.0f - attached);
}

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    if (any(thread_id.xy >= resolution))
        return;

    float2 uv   = (float2(thread_id.xy) + 0.5f) / float2(resolution);
    float depth = tex_depth[thread_id.xy].r;

    // the sky has no surface to divide by, white leaves its colour as it is
    if (depth <= 0.0f || any(thread_id.xy >= uint2(get_render_resolution_active())))
    {
        tex_uav[thread_id.xy]  = 1.0f;
        tex_uav2[thread_id.xy] = 0.0f;
        tex_uav3[thread_id.xy] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        tex_uav4[thread_id.xy] = 0.0f;
        return;
    }

    float3 position        = get_position(depth, render_uv_to_screen_uv(uv));
    float3 normal          = get_normal(uv);
    float4 material        = get_material(uv);
    float3 albedo          = saturate(tex_albedo[thread_id.xy].rgb);
    float  n_dot_v         = saturate(dot(normal, normalize(get_camera_position() - position)));
    MaterialParameters mat = material_parameters[get_material_index(uv)];

    float3 diffuse;
    float3 specular;
    float  roughness;
    if (restir_is_dielectric(mat))
    {
        // what is seen through glass and water carries the albedo of whatever is behind them
        roughness = max(material.r, 0.04f);
        diffuse   = 1.0f;
        specular  = max(0.01f, restir_integrated_specular(0.04f, ggx_alpha_from_roughness(roughness), n_dot_v));
    }
    else
    {
        restir_nrd_opaque_factors(mat, albedo, material.g, material.r, n_dot_v, false, diffuse, specular, roughness);
    }

    float hit_distance = tex.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).a;
    hit_distance       = isfinite(hit_distance) ? min(abs(hit_distance), FLT_MAX_16U) : 0.0f;

    tex_uav[thread_id.xy]  = float4(diffuse, 1.0f);
    tex_uav2[thread_id.xy] = float4(saturate(specular), 1.0f);
    tex_uav3[thread_id.xy] = float4(normal, roughness);
    tex_uav4[thread_id.xy] = float4(get_reflection_velocity(uv, position, hit_distance, roughness), 0.0f, 0.0f);
}
