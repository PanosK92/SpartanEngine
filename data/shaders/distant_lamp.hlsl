/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// street lamps too far away to deserve a real light, two quads for each one in a single draw
// the pool lights the surfaces around the lamp from the g-buffer, the corona is the glow of the lantern itself
// both fade in exactly as the real light of the lamp fades out, so nothing pops while driving and no lamp has both

#define RESOURCES_DISTANT_LAMPS
#include "common.hlsl"
#include "brdf.hlsl"

struct PixelInput
{
    float4 position                    : SV_POSITION;
    nointerpolation float2 center      : TEXCOORD0; // pixels
    nointerpolation float3 lamp        : TEXCOORD1;
    nointerpolation float strength     : TEXCOORD2; // radiant intensity after fades and occlusion
    nointerpolation float size         : TEXCOORD3; // pool, metres it reaches, corona, pixels its halo reaches
    nointerpolation float footprint    : TEXCOORD4; // metres a pixel covers at the lamp
    nointerpolation uint is_corona     : TEXCOORD5;
};

float distant_lamp_visibility(float2 center, float lamp_distance)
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
        visible    += depth <= 0.0f || length(get_position(depth, render_uv_to_screen_uv(uv)) - get_camera_position()) > lamp_distance - 1.5f ? 0.2f : 0.0f;
    }
    return visible;
}

PixelInput main_vs(uint vertex_id : SV_VertexID)
{
    static const float2 corners[6] =
    {
        float2(-1.0f, -1.0f), float2(-1.0f, 1.0f), float2(1.0f, -1.0f),
        float2( 1.0f, -1.0f), float2(-1.0f, 1.0f), float2(1.0f,  1.0f)
    };

    PixelInput output = (PixelInput)0;
    output.position   = float4(0.0f, 0.0f, 0.0f, 1.0f); // all corners in one place, nothing is drawn
    output.lamp       = distant_lamps[vertex_id / 12u].xyz;
    output.is_corona  = (vertex_id / 6u) & 1u;

    const float2 resolution = max(get_render_resolution_active(), float2(1.0f, 1.0f));
    const float4 clip       = mul(float4(output.lamp, 1.0f), get_view_projection());
    const float distance    = length(output.lamp - get_camera_position());
    if (clip.w <= 1.0f)
        return output;

    output.center    = float2(clip.x / clip.w * 0.5f + 0.5f, 0.5f - clip.y / clip.w * 0.5f) * resolution;
    output.footprint = clip.w * pass_float(pass_distant_lamp::tan_half_fov) * 2.0f / resolution.y;

    // the exact opposite of what street_lamps gives the real light, a lamp has either that or this
    const float fade_start = pass_float(pass_distant_lamp::fade_start);
    const float fade_end   = pass_float(pass_distant_lamp::fade_end);
    const float real       = saturate((fade_end - length(output.lamp - pass_float3(pass_distant_lamp::fade_eye))) / max(fade_end - fade_start, 1.0f));
    output.strength        = pass_float(pass_distant_lamp::intensity) * (1.0f - real);

    float extent = 0.0f; // pixels
    if (output.is_corona != 0u)
    {
        output.size = clamp(3.0f / output.footprint, 2.5f, 9.0f);
        extent      = output.size + 1.0f;
    }
    else
    {
        output.size = pass_float(pass_distant_lamp::range) + output.footprint * 3.0f;
        extent      = output.size / output.footprint * 1.15f + 1.0f;
    }

    if (output.strength <= 0.0f || any(abs(clip.xy) > clip.w * (1.0f + 2.0f * extent / resolution)))
        return output;

    if (output.is_corona != 0u)
    {
        output.strength *= distant_lamp_visibility(output.center, distance);
        if (output.strength <= 0.0f)
            return output;
    }

    output.position    = float4(clip.xy, clip.w * 0.5f, clip.w);
    output.position.xy += corners[vertex_id % 6u] * extent * 2.0f / resolution * clip.w;
    return output;
}

float3 distant_lamp_corona(PixelInput input, float scene_distance, float lamp_distance)
{
    // a wall in front cuts the glow, one right behind the lantern does not
    float open = saturate((scene_distance - lamp_distance + 8.0f) / 4.0f);

    // a warm point with a faint glow, anchored to the brightness of the road that the lamp lights rather than to the bulb
    // the bulb itself is thousands of times brighter, which turns the whole glow into a white ball
    float peak   = input.strength * 0.05f * pow(400.0f / max(lamp_distance, 400.0f), 0.6f);
    float pixels = length(input.position.xy - input.center);
    float sigma  = clamp(0.25f / input.footprint, 0.65f, 1.1f);
    float core   = exp(-0.5f * pixels * pixels / (sigma * sigma));
    float halo   = pow(saturate(1.0f - pixels / input.size), 3.0f) * 0.04f;
    return peak * (core + halo) * open;
}

float3 distant_lamp_pool(PixelInput input, float2 uv, float3 position)
{
    float3 to_lamp    = input.lamp - position;
    float distance_sq = dot(to_lamp, to_lamp);
    if (distance_sq >= input.size * input.size)
        return 0.0f;

    float4 albedo = tex_albedo.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0);
    if (albedo.a <= 0.0f)
        return 0.0f;

    uint2 texel     = gbuffer_texel(uv);
    float3 normal   = gbuffer_unpack_normal(tex_normal[texel].x);
    float4 material = gbuffer_unpack_material(tex_material[texel]);
    float3 l        = to_lamp / sqrt(max(distance_sq, 0.0001f));
    float n_dot_l   = saturate(dot(normal, l));
    if (n_dot_l <= 0.0f)
        return 0.0f;

    // a pixel far away covers more ground than the bright spot under a lamp, spread the spot so that it does not flicker
    float spread      = input.footprint * 1.5f;
    float irradiance  = input.strength / (distance_sq + spread * spread) * lighting_range_window(sqrt(distance_sq), input.size) * n_dot_l * lighting_spot_attenuation(l.y, pass_float(pass_distant_lamp::angle));
    float3 v          = normalize(get_camera_position() - position);
    float3 h          = normalize(v + l);
    float n_dot_v     = max(dot(normal, v), 0.02f);
    float alpha       = D_GGX_Alpha(max(material.r, 0.35f));
    float3 f0         = lerp(0.04f, albedo.rgb, material.g);
    float3 specular   = D_GGX(saturate(dot(normal, h)), alpha * alpha) * V_SmithGGX(n_dot_v, n_dot_l, alpha * alpha) * F_Schlick(f0, 1.0f, saturate(dot(v, h)));
    float3 diffuse    = albedo.a >= 0.999f ? albedo.rgb * (1.0f - material.g) * INV_PI : 0.0f; // water only reflects
    float gain        = lerp(1.0f, 4.0f, smoothstep(400.0f, 1800.0f, length(get_camera_position() - input.lamp)));
    return irradiance * (diffuse + min(specular, 4.0f)) * gain;
}

float4 main_ps(PixelInput input) : SV_TARGET
{
    float2 uv      = (floor(input.position.xy) + 0.5f) / max(buffer_frame.resolution_render, float2(1.0f, 1.0f));
    float depth    = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
    bool is_sky    = depth <= 0.0f;
    float3 surface = is_sky ? 0.0f : get_position(depth, render_uv_to_screen_uv(uv));
    float3 light   = 0.0f;
    if (input.is_corona != 0u)
    {
        light = distant_lamp_corona(input, is_sky ? FLT_MAX_16 : length(surface - get_camera_position()), length(input.lamp - get_camera_position()));
    }
    else if (!is_sky)
    {
        light = distant_lamp_pool(input, uv, surface);
    }

    if (!any(light > 0.0f))
        discard;

    return float4(light * pass_float3(pass_distant_lamp::color), 0.0f);
}
