/*
Copyright(c) 2015-2026 Panos Karabelas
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
// tex_uav4 = specular hit distance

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
    hit_distance       = isfinite(hit_distance) ? clamp(hit_distance, 0.0f, FLT_MAX_16U) : 0.0f;

    tex_uav[thread_id.xy]  = float4(diffuse, 1.0f);
    tex_uav2[thread_id.xy] = float4(saturate(specular), 1.0f);
    tex_uav3[thread_id.xy] = float4(normal, roughness);
    tex_uav4[thread_id.xy] = float4(hit_distance, 0.0f, 0.0f, 0.0f);
}
