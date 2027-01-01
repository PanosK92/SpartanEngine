#ifndef SPARTAN_FOG_VOLUME
#define SPARTAN_FOG_VOLUME
#include "common.hlsl"
#include "shared_fog.h"

struct FogTransport
{
    float3 scattering;
    float3 transmittance;
};

float3 fog_view_direction(float2 uv)
{
    float4 view = mul(float4(uv_to_ndc(uv), 1.0f, 1.0f), get_projection_inverted());
    return normalize(mul(float4(normalize(view.xyz / view.w), 0.0f), get_view_inverted()).xyz);
}

float3 fog_froxel_world(float3 voxel)
{
    float2 uv = (voxel.xy + 0.5f) / float2(fog_width, fog_height);
    return get_camera_position() + fog_view_direction(uv)
        * fog_slice_to_distance((voxel.z + 0.5f) / float(fog_depth));
}

// A cell covers about 20 pixels. Bilinear filtering shows it as blocks and diamonds
// inside a beam, a cubic B-spline over the screen axes does not. Four bilinear taps.
float3 fog_sample_smooth(Texture3D volume, float3 coord)
{
    float2 grid = float2(fog_width, fog_height);
    float2 position = coord.xy * grid - 0.5f;
    float2 base = floor(position);
    float2 f = position - base;
    float2 f2 = f * f;
    float2 f3 = f2 * f;
    float2 w1 = 4.0f - 6.0f * f2 + 3.0f * f3;
    float2 right = 1.0f + 3.0f * f + 3.0f * f2 - 2.0f * f3;
    float2 p0 = (base - 0.5f + w1 / (6.0f - right)) / grid;
    float2 p1 = (base + 1.5f + f3 / right) / grid;
    float2 g1 = right / 6.0f;
    SamplerState samp = GET_SAMPLER(sampler_trilinear_clamp);
    float3 a = volume.SampleLevel(samp, float3(p0, coord.z), 0.0f).rgb;
    float3 b = volume.SampleLevel(samp, float3(p1.x, p0.y, coord.z), 0.0f).rgb;
    float3 c = volume.SampleLevel(samp, float3(p0.x, p1.y, coord.z), 0.0f).rgb;
    float3 d = volume.SampleLevel(samp, float3(p1, coord.z), 0.0f).rgb;
    return lerp(lerp(a, b, g1.x), lerp(c, d, g1.x), g1.y);
}

// Integrated textures store slice BOUNDARIES, including identity at the camera.
// Interpolate in metres within a cell, not logarithmic slice coordinates.
FogTransport sample_fog_ray(float2 uv, float distance_camera, bool smooth_light)
{
    float slice = min(fog_distance_to_slice(distance_camera) * float(fog_depth), float(fog_depth) - 0.0001f);
    float index = floor(slice);
    float d0 = fog_slice_to_distance(index / float(fog_depth));
    float d1 = fog_slice_to_distance((index + 1.0f) / float(fog_depth));
    float fraction = saturate((distance_camera - d0) / max(d1 - d0, 1e-5f));
    float3 coord0 = float3(uv, (index + 0.5f) / float(fog_depth + 1u));
    float3 s0 = smooth_light ? fog_sample_smooth(tex_fog_scattering, coord0)
        : tex_fog_scattering.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), coord0, 0.0f).rgb;
    float3 t0 = saturate(tex_fog_transmittance.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), coord0, 0.0f).rgb);
    float2 material = tex_fog_extinction.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp),
        float3(uv, (index + 0.5f) / float(fog_depth)), 0.0f).rg;
    float air = max(material.r, 0.0f);
    float water_fraction = saturate(material.g);
    float3 material_uv = float3(uv, (index + 0.5f) / float(fog_depth));
    float3 air_source = smooth_light ? fog_sample_smooth(tex_fog_air_source, material_uv)
        : tex_fog_air_source.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), material_uv, 0.0f).rgb;
    // Dry cells have a single, achromatic extinction. No ocean sample, ray transform
    // or per-channel interface integral is needed for this much more common case.
    FogTransport result;
    float partial_length = (d1 - d0) * fraction;
    [branch] if (water_fraction == 0.0f)
    {
        result.scattering = s0 + t0 * (air_source * fog_segment_weight(air, partial_length));
        result.transmittance = t0 * exp(-air * partial_length);
        return result;
    }
    float3 water_extinction = get_ocean_extinction();
    float3 water_source = tex_fog_water_source.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), material_uv, 0.0f).rgb;
    bool water_first = fog_view_direction(uv).y > 0.0f;
    float3 weight, partial_t;
    [unroll] for (uint channel = 0u; channel < 3u; channel++)
    {
        weight[channel] = fog_layered_weight(air, water_extinction[channel], air_source[channel],
            water_source[channel], d1 - d0, water_fraction, water_first, partial_length);
        partial_t[channel] = fog_layered_transmittance(air, water_extinction[channel],
            d1 - d0, water_fraction, water_first, partial_length);
    }
    result.scattering = s0 + t0 * weight;
    result.transmittance = t0 * partial_t;
    return result;
}

FogTransport sample_fog_volume(float2 uv, float distance_camera)
{
    // The volume is unjittered; surfaces/particles use the jittered raster UV.
    // Align the two before filtering, otherwise depth edges swim every frame.
    uv -= buffer_frame.taa_jitter_current * float2(0.5f, -0.5f);
    float cam_y = get_camera_position().y;
    float sea_level = buffer_frame.ocean_sea_level;
    const float wave_margin = 4.0f;

    // Even a vertical ray cannot reach the interface outside this range.
    [branch] if (buffer_frame.ocean_enabled >= 0.5f && abs(cam_y - sea_level) <= distance_camera + wave_margin)
    {
        float ray_y = fog_view_direction(uv).y;
        bool pixel_in_water = cam_y + ray_y * distance_camera < sea_level;
        bool cam_in_water = cam_y < sea_level;
        float2 grid = float2(fog_width, fog_height);
        float2 pixel = uv * grid - 0.5f;
        float2 base = floor(pixel);
        float2 blend = frac(pixel);
        float2 uv_min = (clamp(base, 0.0f, grid - 1.0f) + 0.5f) / grid;
        float2 uv_max = (clamp(base + 1.0f, 0.0f, grid - 1.0f) + 0.5f) / grid;
        float4 tap_y = float4(fog_view_direction(uv_min).y,
            fog_view_direction(float2(uv_max.x, uv_min.y)).y,
            fog_view_direction(float2(uv_min.x, uv_max.y)).y,
            fog_view_direction(uv_max).y);
        float4 tap_end_y = cam_y + tap_y * distance_camera;
        bool crosses_sea = cam_in_water
            ? (cam_y >= sea_level - wave_margin || any(tap_end_y >= sea_level - wave_margin))
            : (cam_y <= sea_level + wave_margin || any(tap_end_y <= sea_level + wave_margin));

        // Filter transport on the same side of the interface as the surface.
        // Keep the taps rolled so the full transport integral is emitted only once.
        if (crosses_sea && (pixel_in_water || any(tap_end_y < sea_level)))
        {
            FogTransport result = (FogTransport)0;
            float weight_sum = 0.0f;
            [loop] for (uint tap = 0u; tap < 4u; tap++)
            {
                float y = tap_y.x;
                tap_y = tap_y.yzwx;
                if ((cam_y + y * distance_camera < sea_level) != pixel_in_water)
                    continue;

                bool right = (tap & 1u) != 0u;
                bool bottom = (tap & 2u) != 0u;
                float2 tap_uv = float2(right ? uv_max.x : uv_min.x, bottom ? uv_max.y : uv_min.y);
                // Reproject only submerged taps viewed from air. Keep a finite
                // distance for grazing rays at the geometric horizon.
                float distance_tap = distance_camera;
                if (pixel_in_water && !cam_in_water && y < -1e-4f && ray_y < -1e-4f)
                    distance_tap = min(fog_far, distance_camera * clamp(ray_y / y, 0.35f, 2.5f));
                FogTransport value = sample_fog_ray(tap_uv, distance_tap, false);
                if (abs(distance_tap - distance_camera) > 1e-3f)
                {
                    float scale = distance_camera / max(distance_tap, 1e-5f);
                    value.scattering *= float3(
                        fog_rescale_scattering(value.transmittance.r, scale),
                        fog_rescale_scattering(value.transmittance.g, scale),
                        fog_rescale_scattering(value.transmittance.b, scale));
                    value.transmittance = pow(max(value.transmittance, 1e-20f), scale);
                }
                float weight = (right ? blend.x : 1.0f - blend.x) * (bottom ? blend.y : 1.0f - blend.y);
                result.scattering += value.scattering * weight;
                result.transmittance += value.transmittance * weight;
                weight_sum += weight;
            }
            if (weight_sum > 1e-6f)
            {
                result.scattering /= weight_sum;
                result.transmittance /= weight_sum;
                return result;
            }
        }
    }
    return sample_fog_ray(uv, distance_camera, true);
}

// Recover only the segment behind a transparent surface. Its foreground segment
// is applied once, after reflections, IBL, water and surface foam are composed.
float3 fog_transmit_segment(float3 radiance, float2 uv, float start_distance, float end_distance)
{
    FogTransport front = (FogTransport)0;
    FogTransport back = (FogTransport)0;
    [loop] for (uint end = 0u; end < 2u; end++)
    {
        front = back;
        back = sample_fog_volume(uv, end == 0u ? start_distance : max(start_distance, end_distance));
    }
    return (radiance * min(back.transmittance, front.transmittance)
        + max(back.scattering - front.scattering, 0.0f)) / max(front.transmittance, 1e-5f);
}

// A distant refracted water column is short compared with its camera distance.
// Subtracting two half-float camera integrals loses this segment to rounding and
// produces rings at slice boundaries. Integrate the SAME injected water source
// locally instead, filtering its centres continuously and normalizing coverage
// so air-only cells cannot darken the water. Near-camera shafts keep the dense
// grid's exact cumulative transport.
float3 fog_transmit_water_segment(float3 radiance, float2 uv, float start_distance, float end_distance)
{
    float blend = smoothstep(fog_detail_far, fog_detail_far * 2.0f, start_distance);
    if (get_camera_position().y < buffer_frame.ocean_sea_level)
        blend = 0.0f;
    float3 near_result = 0.0f;
    if (blend < 1.0f)
    {
        near_result = fog_transmit_segment(radiance, uv, start_distance, end_distance);
        if (blend <= 0.0f)
            return near_result;
    }
    float2 volume_uv = uv - buffer_frame.taa_jitter_current * float2(0.5f, -0.5f);
    float length = max(end_distance - start_distance, 0.0f);
    float3 extinction = get_ocean_extinction();
    // Four intervals concentrated within the first optical depth. Beyond eight
    // optical depths even the least absorbed channel contributes <0.04%.
    float limit = min(length, 8.0f / min(extinction.r, min(extinction.g, extinction.b)));
    float3 scattering = 0.0f;
    float3 transmission = 1.0f;
    [unroll] for (uint i = 0u; i < 4u; i++)
    {
        float a = limit * (exp2(float(i)) - 1.0f) / 15.0f;
        float b = limit * (exp2(float(i + 1u)) - 1.0f) / 15.0f;
        float d = start_distance + a + fog_segment_centroid(extinction.g, b - a);
        float4 source = tex_fog_water_source.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp),
            float3(volume_uv, fog_distance_to_slice(d)), 0.0f);
        float3 rate = source.rgb / max(source.a, 1e-5f);
        scattering += transmission * rate * float3(fog_segment_weight(extinction.r, b-a),
            fog_segment_weight(extinction.g, b-a), fog_segment_weight(extinction.b, b-a));
        transmission *= exp(-extinction * (b-a));
    }
    float3 result = radiance * exp(-extinction * length) + scattering;
    return blend < 1.0f ? lerp(near_result, result, blend) : result;
}
#endif
