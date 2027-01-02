/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// Traffic after dark. One beam lights the road and four separate glows mark the corners of the car.

#define RESOURCES_DISTANT_CARS
#include "common_distant_light.hlsl"

static const float beam_intensity = 9.0f;  // per steradian
static const float beam_angle     = 0.65f; // half of the cone
static const float beam_ahead     = 17.0f; // the middle of the lit stretch, metres in front of the car
static const float beam_radius    = 19.0f;
static const float bumper         = 2.0f;  // from the middle of a car to its lamps
static const float lamp_offset    = 0.7f;  // metres either side of the centre line

struct PixelInput
{
    float4 position                 : SV_POSITION;
    nointerpolation float2 center   : TEXCOORD0; // pixels
    nointerpolation float3 lamp     : TEXCOORD1;
    nointerpolation float3 forward  : TEXCOORD2;
    nointerpolation float3 color    : TEXCOORD3;
    nointerpolation float size      : TEXCOORD4; // pixels the glow reaches
    nointerpolation float footprint : TEXCOORD5; // metres a pixel covers at the car
    nointerpolation uint is_point   : TEXCOORD6;
};

// old bulbs, common lamps and modern led ones
float3 headlight_color(float seed)
{
    float kind   = frac(seed * 7.31f);
    float3 color = kind < 0.3f ? float3(1.0f, 0.74f, 0.45f) : kind < 0.7f ? float3(1.0f, 0.9f, 0.76f) : float3(0.8f, 0.92f, 1.12f);
    return color * lerp(0.75f, 1.25f, frac(seed * 53.17f));
}

float3 tail_light_color(float seed)
{
    return float3(1.0f, lerp(0.02f, 0.09f, frac(seed * 17.9f)), 0.015f);
}

PixelInput main_vs(uint vertex_id : SV_VertexID)
{
    PixelInput output  = (PixelInput)0;
    output.position    = float4(0.0f, 0.0f, 0.0f, 1.0f); // all corners in one place, nothing is drawn
    const uint quad         = vertex_id / 6u;
    const DistantCar car    = distant_cars[quad / 5u];
    const uint lamp         = quad % 5u; // 0 road beam, 1-2 headlights, 3-4 tail lights
    const float seed        = frac(car.look);
    const bool braking      = car.look >= 1.0f;
    const float2 resolution = max(get_render_resolution_active(), float2(1.0f, 1.0f));
    const float metres      = pass_float(pass_distant_car::tan_half_fov) * 2.0f / resolution.y; // in a pixel, one metre away
    const float3 to_camera  = get_camera_position() - car.position;
    const float distance    = length(to_camera);
    output.is_point         = lamp != 0u;
    output.forward          = car.forward;

    if (output.is_point == 0u)
    {
        output.lamp  = car.position + car.forward * bumper;
        output.color = headlight_color(seed) * beam_intensity * car.strength * distant_light_gain(distance);
        const float3 middle = car.position + car.forward * beam_ahead;
        const float4 clip   = mul(float4(middle, 1.0f), get_view_projection());
        output.footprint    = max(distance, 1.0f) * metres;
        if (length(middle - get_camera_position()) < beam_radius * 1.5f)
        {
            output.position = float4(distant_light_corners[vertex_id % 6u], 0.5f, 1.0f); // the camera is in the beam
            return output;
        }
        const float extent = beam_radius / (max(clip.w, 0.01f) * metres) * 1.3f + 1.0f;
        if (clip.w > 1.0f && !distant_light_outside(clip, extent, resolution))
        {
            output.position = distant_light_quad(clip, vertex_id % 6u, extent, resolution);
        }
        return output;
    }

    // a real car shows its own lenses until they are too small, a long lens brings them back
    const float apparent = distance * min(pass_float(pass_distant_car::tan_half_fov) / 0.5625f, 1.0f); // 1 at 90 degrees across
    const float strength = car.strength * smoothstep(70.0f, 160.0f, apparent);
    // seen from the sky a car still counts as coming or going, or the island would look empty from above
    const float2 heading = car.forward.xz / max(length(car.forward.xz), 0.0001f);
    const float facing   = dot(heading, to_camera.xz / max(length(to_camera.xz), 0.01f));
    const bool tail      = lamp >= 3u;
    const float visible  = smoothstep(-0.1f, 0.1f, tail ? -facing : facing);
    if (strength <= 0.0f || visible <= 0.0f)
        return output;

    const float3 side = float3(heading.y, 0.0f, -heading.x) * ((lamp & 1u) ? -1.0f : 1.0f);
    output.lamp       = car.position + car.forward * (tail ? -bumper : bumper) + side * lamp_offset;
    const float4 lens = mul(float4(output.lamp, 1.0f), get_view_projection());
    if (lens.w <= 1.0f)
        return output;

    const float front = tail ? 0.0f : smoothstep(-0.05f, 0.7f, facing);
    const float rear  = smoothstep(0.02f, 0.45f, -facing);
    output.color      = tail ? tail_light_color(seed) * lerp(0.006f, braking ? 0.1f : 0.04f, rear)
                             : headlight_color(seed) * (0.006f + 0.05f * front);
    output.footprint  = lens.w * metres;
    output.size       = clamp((2.0f + 2.0f * front) / output.footprint, 2.5f, 9.0f);

    // Spread only the glow, leaving depth tests at the physical lens. Head-on the two cores
    // stay just over two pixels apart, then foreshorten as the car turns across the view.
    const float extra = max(1.2f * output.footprint - lamp_offset, 0.0f);
    const float4 clip = lens + mul(float4(side * extra, 0.0f), get_view_projection());
    if (distant_light_outside(clip, output.size + 1.0f, resolution))
        return output;

    output.center     = distant_light_pixel(clip, resolution);

    // the lamps along the road are many and steady, from very far the cars have to stand out from them
    output.color *= lerp(1.0f, 5.0f, smoothstep(700.0f, 6000.0f, distance));
    output.color *= 0.5f * strength * visible * distant_light_visibility(distant_light_pixel(lens, resolution), length(output.lamp - get_camera_position()));
    if (any(output.color > 0.0f))
    {
        output.position = distant_light_quad(clip, vertex_id % 6u, output.size + 1.0f, resolution);
    }
    return output;
}

float3 distant_car_beam(PixelInput input, float2 uv, float3 position)
{
    float from_middle = length(position - input.lamp - input.forward * (beam_ahead - bumper));
    if (from_middle >= beam_radius)
        return 0.0f;

    float3 to_lamp    = input.lamp - position;
    float distance_sq = max(dot(to_lamp, to_lamp), 0.0001f);
    float3 l          = to_lamp / sqrt(distance_sq);
    float3 axis       = normalize(input.forward - float3(0.0f, 0.05f, 0.0f));
    float cone        = smoothstep(cos(beam_angle), cos(beam_angle * 0.25f), dot(-l, axis)); // no hard edge on the road

    // a low beam ends below the height of the lamps, it lights neither the houses along the street nor the back of the next
    // car in a queue, and what is right in front of the bumper gets little of it
    float3 up = normalize(float3(0.0f, 1.0f, 0.0f) - input.forward * input.forward.y);
    cone     *= smoothstep(0.05f, -0.4f, dot(-to_lamp, up)) * smoothstep(0.0f, 12.0f, sqrt(distance_sq));
    if (cone <= 0.0f)
        return 0.0f;

    // a low beam is aimed so that the road is lit evenly, there is no bright spot right in front of the car
    float spread = input.footprint * 1.5f;
    return input.color * distant_light_reflect(uv, position, l) * cone * lighting_range_window(from_middle, beam_radius) / (distance_sq + 40.0f + spread * spread);
}

float4 main_ps(PixelInput input) : SV_TARGET
{
    float2 uv      = (floor(input.position.xy) + 0.5f) / max(buffer_frame.resolution_render, float2(1.0f, 1.0f));
    float depth    = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
    bool is_sky    = depth <= 0.0f;
    float3 surface = is_sky ? 0.0f : get_position(depth, render_uv_to_screen_uv(uv));
    float3 light   = 0.0f;
    if (input.is_point != 0u)
    {
        float scene_distance = is_sky ? FLT_MAX_16 : length(surface - get_camera_position());
        light                = input.color * distant_light_glow(length(input.position.xy - input.center), input.size, input.footprint, scene_distance, length(input.lamp - get_camera_position()));
    }
    else if (!is_sky)
    {
        light = distant_car_beam(input, uv, surface);
    }

    if (!any(light > 0.0f))
        discard;

    return float4(light, 0.0f);
}
