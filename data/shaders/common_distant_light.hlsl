/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_DISTANT_LIGHT
#define SPARTAN_COMMON_DISTANT_LIGHT

#include "common.hlsl"
#include "brdf.hlsl"

// what the lights without a light share, distant_lamp.hlsl and distant_car.hlsl

static const float2 distant_light_corners[6] =
{
    float2(-1.0f, -1.0f), float2(-1.0f, 1.0f), float2(1.0f, -1.0f),
    float2( 1.0f, -1.0f), float2(-1.0f, 1.0f), float2(1.0f,  1.0f)
};

float2 distant_light_pixel(float4 clip, float2 resolution)
{
    return float2(clip.x / clip.w * 0.5f + 0.5f, 0.5f - clip.y / clip.w * 0.5f) * resolution;
}

bool distant_light_outside(float4 clip, float extent, float2 resolution)
{
    return any(abs(clip.xy) > clip.w * (1.0f + 2.0f * extent / resolution));
}

// extent is in pixels
float4 distant_light_quad(float4 clip, uint corner, float extent, float2 resolution)
{
    float4 position = float4(clip.xy, clip.w * 0.5f, clip.w);
    position.xy    += distant_light_corners[corner] * extent * 2.0f / resolution * clip.w;
    return position;
}

float distant_light_visibility(float2 center, float light_distance)
{
    static const float2 taps[5] =
    {
        float2(0.0f, 0.0f), float2(-1.5f, 0.0f), float2(1.5f, 0.0f), float2(0.0f, -1.5f), float2(0.0f, 1.5f)
    };

    float visible = 0.0f;
    [unroll]
    for (uint i = 0u; i < 5u; i++)
    {
        float2 uv   = (center + taps[i]) / max(buffer_frame.resolution_render, float2(1.0f, 1.0f));
        float depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
        visible    += depth <= 0.0f || length(get_position(depth, render_uv_to_screen_uv(uv)) - get_camera_position()) > light_distance - 1.5f ? 0.2f : 0.0f;
    }
    return visible;
}

// a point with a faint glow around it, size is the reach of the glow in pixels and footprint the metres in a pixel
float distant_light_glow(float pixels, float size, float footprint, float scene_distance, float light_distance)
{
    // a wall in front cuts the glow, one right behind the light does not
    float open  = saturate((scene_distance - light_distance + 8.0f) / 4.0f);
    float sigma = clamp(0.25f / footprint, 0.65f, 1.1f);
    float core  = exp(-0.5f * pixels * pixels / (sigma * sigma));
    float halo  = pow(saturate(1.0f - pixels / size), 3.0f) * 0.04f;
    return (core + halo) * open * pow(400.0f / max(light_distance, 400.0f), 0.6f);
}

// what the surface in a pixel reflects of a light of one unit, without its falloff
float3 distant_light_reflect(float2 uv, float3 position, float3 l)
{
    float4 albedo = tex_albedo.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0);
    if (albedo.a <= 0.0f)
        return 0.0f;

    uint2 texel     = gbuffer_texel(uv);
    float3 normal   = gbuffer_unpack_normal(tex_normal[texel].x);
    float4 material = gbuffer_unpack_material(tex_material[texel]);
    float n_dot_l   = saturate(dot(normal, l));
    if (n_dot_l <= 0.0f)
        return 0.0f;

    float3 v        = normalize(get_camera_position() - position);
    float3 h        = normalize(v + l);
    float n_dot_v   = max(dot(normal, v), 0.02f);
    float alpha     = D_GGX_Alpha(max(material.r, 0.35f));
    float3 f0       = lerp(0.04f, albedo.rgb, material.g);
    float3 specular = D_GGX(saturate(dot(normal, h)), alpha * alpha) * V_SmithGGX(n_dot_v, n_dot_l, alpha * alpha) * F_Schlick(f0, 1.0f, saturate(dot(v, h)));
    float3 diffuse  = albedo.a >= 0.999f ? albedo.rgb * (1.0f - material.g) * INV_PI : 0.0f; // water only reflects
    return (diffuse + min(specular, 4.0f)) * n_dot_l;
}

// the ground under far lights is lifted, or a road that is a pixel wide would look unlit
float distant_light_gain(float light_distance)
{
    return lerp(1.0f, 4.0f, smoothstep(400.0f, 1800.0f, light_distance));
}

#endif
