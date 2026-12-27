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
#include "common_distant_light.hlsl"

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

PixelInput main_vs(uint vertex_id : SV_VertexID)
{
    PixelInput output = (PixelInput)0;
    output.position   = float4(0.0f, 0.0f, 0.0f, 1.0f); // all corners in one place, nothing is drawn
    output.lamp       = distant_lamps[vertex_id / 12u].xyz;
    output.is_corona  = (vertex_id / 6u) & 1u;

    const float2 resolution = max(get_render_resolution_active(), float2(1.0f, 1.0f));
    const float4 clip       = mul(float4(output.lamp, 1.0f), get_view_projection());
    const float distance    = length(output.lamp - get_camera_position());
    if (clip.w <= 1.0f)
        return output;

    output.center    = distant_light_pixel(clip, resolution);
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

    if (output.strength <= 0.0f || distant_light_outside(clip, extent, resolution))
        return output;

    if (output.is_corona != 0u)
    {
        output.strength *= distant_light_visibility(output.center, distance);
        if (output.strength <= 0.0f)
            return output;
    }

    output.position = distant_light_quad(clip, vertex_id % 6u, extent, resolution);
    return output;
}

float distant_lamp_corona(PixelInput input, float scene_distance, float lamp_distance)
{
    // anchored to the brightness of the road that the lamp lights rather than to the bulb
    // the bulb itself is thousands of times brighter, which turns the whole glow into a white ball
    // from very far the lamps are the backdrop of the moving traffic, see distant_car.hlsl
    float backdrop = lerp(1.0f, 0.45f, smoothstep(2000.0f, 7000.0f, lamp_distance));
    return input.strength * 0.05f * backdrop * distant_light_glow(length(input.position.xy - input.center), input.size, input.footprint, scene_distance, lamp_distance);
}

float3 distant_lamp_pool(PixelInput input, float2 uv, float3 position)
{
    float3 to_lamp    = input.lamp - position;
    float distance_sq = max(dot(to_lamp, to_lamp), 0.0001f);
    if (distance_sq >= input.size * input.size)
        return 0.0f;

    // a pixel far away covers more ground than the bright spot under a lamp, spread the spot so that it does not flicker
    float3 l         = to_lamp / sqrt(distance_sq);
    float spread     = input.footprint * 1.5f;
    float irradiance = input.strength / (distance_sq + spread * spread) * lighting_range_window(sqrt(distance_sq), input.size) * lighting_spot_attenuation(l.y, pass_float(pass_distant_lamp::angle));
    return irradiance > 0.0f ? irradiance * distant_light_reflect(uv, position, l) * distant_light_gain(length(get_camera_position() - input.lamp)) : 0.0f;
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
