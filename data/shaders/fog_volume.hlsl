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

// Integrated textures store slice BOUNDARIES, including identity at the camera.
// Interpolate in metres within a cell, not logarithmic slice coordinates.
FogTransport sample_fog_ray(float2 uv, float distance_camera)
{
    float slice = min(fog_distance_to_slice(distance_camera) * float(fog_depth), float(fog_depth) - 0.0001f);
    float index = floor(slice);
    float d0 = fog_slice_to_distance(index / float(fog_depth));
    float d1 = fog_slice_to_distance((index + 1.0f) / float(fog_depth));
    float fraction = saturate((distance_camera - d0) / max(d1 - d0, 1e-5f));
    float3 coord0 = float3(uv, (index + 0.5f) / float(fog_depth + 1u));
    float3 s0 = tex_fog_scattering.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), coord0, 0.0f).rgb;
    float3 t0 = saturate(tex_fog_transmittance.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), coord0, 0.0f).rgb);
    float2 material = tex_fog_extinction.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp),
        float3(uv, (index + 0.5f) / float(fog_depth)), 0.0f).rg;
    float air = max(material.r, 0.0f);
    float water_fraction = saturate(material.g);
    float3 water_extinction = get_ocean_extinction();
    float3 material_uv = float3(uv, (index + 0.5f) / float(fog_depth));
    float3 air_source = tex_fog_air_source.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), material_uv, 0.0f).rgb;
    float3 water_source = tex_fog_water_source.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), material_uv, 0.0f).rgb;
    bool water_first = fog_view_direction(uv).y > 0.0f;
    float3 weight, partial_t;
    [unroll] for (uint channel = 0u; channel < 3u; channel++)
    {
        weight[channel] = fog_layered_weight(air, water_extinction[channel], air_source[channel],
            water_source[channel], d1 - d0, water_fraction, water_first, (d1 - d0) * fraction);
        partial_t[channel] = fog_layered_transmittance(air, water_extinction[channel],
            d1 - d0, water_fraction, water_first, (d1 - d0) * fraction);
    }
    FogTransport result;
    result.scattering = s0 + t0 * weight;
    result.transmittance = t0 * partial_t;
    return result;
}

FogTransport sample_fog_volume(float2 uv, float distance_camera)
{
    // The volume is unjittered; surfaces/particles use the jittered raster UV.
    // Align the two before filtering, otherwise depth edges swim every frame.
    uv -= buffer_frame.taa_jitter_current * float2(0.5f, -0.5f);
    if (buffer_frame.ocean_enabled < 0.5f)
        return sample_fog_ray(uv, distance_camera);

    float3 ray = fog_view_direction(uv);
    float cam_y = get_camera_position().y;
    float sea_level = buffer_frame.ocean_sea_level;
    float y = cam_y + ray.y * distance_camera;

    // Only engage the ocean-interface filter when at least one tap in the 2x2 froxel
    // footprint actually crosses sea level within [0, distance_camera]. Dry-land rays
    // above sea level must use continuous trilinear filtering with zero horizon seam.
    float2 pixel = uv * float2(fog_width, fog_height) - 0.5f;
    float2 base = floor(pixel);
    float2 blend = frac(pixel);
    const float wave_margin = 4.0f;
    bool pixel_in_water = y < sea_level;
    bool cam_in_water = cam_y < sea_level;

    float tap_y_arr[4];
    float2 tap_uv_arr[4];
    bool tap_crosses_sea[4];
    bool any_crosses_sea = false;
    bool all_same_medium = true;
    [unroll] for (uint tap = 0u; tap < 4u; tap++)
    {
        float2 offset = float2(tap & 1u, tap >> 1u);
        float2 tap_uv = (clamp(base + offset, 0.0f, float2(fog_width - 1u, fog_height - 1u)) + 0.5f)
            / float2(fog_width, fog_height);
        float tap_y = fog_view_direction(tap_uv).y;
        float tap_end_y = cam_y + tap_y * distance_camera;
        bool crosses = cam_in_water
            ? (max(cam_y, tap_end_y) >= sea_level - wave_margin)
            : (min(cam_y, tap_end_y) <= sea_level + wave_margin);
        tap_uv_arr[tap] = tap_uv;
        tap_y_arr[tap] = tap_y;
        tap_crosses_sea[tap] = crosses;
        any_crosses_sea = any_crosses_sea || crosses;
        if ((tap_end_y < sea_level) != pixel_in_water)
            all_same_medium = false;
    }

    if (!any_crosses_sea || (all_same_medium && !pixel_in_water))
        return sample_fog_ray(uv, distance_camera);

    // Reconstruct transport before filtering it across the actual sea-level interface
    // so water columns never bleed into air rays (or vice versa), without dividing by
    // near-zero ray.y at the geometric horizon.
    FogTransport result = (FogTransport)0;
    float weight_sum = 0.0f;
    [unroll] for (uint tap = 0u; tap < 4u; tap++)
    {
        float2 offset = float2(tap & 1u, tap >> 1u);
        float tap_y = tap_y_arr[tap];
        float tap_end_y = cam_y + tap_y * distance_camera;
        bool tap_in_water = tap_end_y < sea_level;
        if (tap_in_water != pixel_in_water)
            continue;

        // Keep air taps at the true camera distance; for water taps crossing sea level,
        // clamp any height-matching rescaling so grazing rays never collapse distance_tap to ~0.
        float distance_tap = distance_camera;
        if (pixel_in_water && !cam_in_water && tap_y < -1e-4f && ray.y < -1e-4f)
        {
            float ratio = clamp(ray.y / tap_y, 0.35f, 2.5f);
            distance_tap = min(fog_far, distance_camera * ratio);
        }
        FogTransport value = sample_fog_ray(tap_uv_arr[tap], distance_tap);
        if (abs(distance_tap - distance_camera) > 1e-3f)
        {
            float scale = distance_camera / max(distance_tap, 1e-5f);
            float3 scaled_t = pow(max(value.transmittance, 1e-20f), scale);
            value.scattering *= float3(
                fog_rescale_scattering(value.transmittance.r, scale),
                fog_rescale_scattering(value.transmittance.g, scale),
                fog_rescale_scattering(value.transmittance.b, scale));
            value.transmittance = scaled_t;
        }
        float weight = (offset.x > 0.5f ? blend.x : 1.0f - blend.x)
            * (offset.y > 0.5f ? blend.y : 1.0f - blend.y);
        result.scattering += value.scattering * weight;
        result.transmittance += value.transmittance * weight;
        weight_sum += weight;
    }
    if (weight_sum <= 1e-6f)
        return sample_fog_ray(uv, distance_camera);
    result.scattering /= weight_sum;
    result.transmittance /= weight_sum;
    return result;
}

// Recover only the segment behind a transparent surface. Its foreground segment
// is applied once, after reflections, IBL, water and surface foam are composed.
float3 fog_transmit_segment(float3 radiance, float2 uv, float start_distance, float end_distance)
{
    FogTransport front = sample_fog_volume(uv, start_distance);
    FogTransport back = sample_fog_volume(uv, max(start_distance, end_distance));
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
    if (blend <= 0.0f || get_camera_position().y < buffer_frame.ocean_sea_level)
        return fog_transmit_segment(radiance, uv, start_distance, end_distance);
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
    return blend < 1.0f ? lerp(fog_transmit_segment(radiance, uv, start_distance, end_distance), result, blend) : result;
}
#endif
