/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common.hlsl"
#include "restir_material_factors.hlsl"

// MetalFX reconstructs the shaded frame using noise-free primary surface properties.
// Use signed world normals and the width of the same GGX lobe used for the reflection ray.
[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 pixel = thread_id.xy;
    if (any(pixel >= uint2(get_render_resolution_active())))
        return;

    float3 diffuse = 0.0f;
    float3 specular = 0.0f;
    float3 normal = float3(0, 0, 1);
    float roughness = 1.0f;
    float distance = 0.0f;
    float depth = tex_depth[pixel].r;
    if (depth > 0.0f)
    {
        float2 uv = (float2(pixel) + 0.5f) / buffer_frame.resolution_render;
        float3 position = get_position(depth, render_uv_to_screen_uv(uv));
        normal = gbuffer_unpack_normal(tex_normal[pixel]);
        float no_v = saturate(dot(normal, normalize(get_camera_position() - position)));
        float4 material = gbuffer_unpack_material(tex_material[pixel]);
        float3 albedo = tex_albedo[pixel].rgb;
        restir_nrd_material_factors_full(uv, albedo, material.g, material.r, no_v, diffuse, specular, roughness);

        // Hit distance is in world units. The sign marks emissive hits.
        uint2 size;
        tex.GetDimensions(size.x, size.y);
        if (size.x > 1)
            distance = abs(tex.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).a);
    }

    tex_uav[pixel]  = float4(diffuse, 1.0f);
    tex_uav2[pixel] = float4(specular, 1.0f);
    tex_uav3[pixel] = float4(normal, 0.0f);
    tex_uav4[pixel] = roughness;
    tex_uav5[pixel] = distance;
}
