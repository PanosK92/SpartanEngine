/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_FOG_CAMERA
#define SPARTAN_FOG_CAMERA
#include "fog_volume.hlsl"
#include "sky/atmosphere.hlsl"

// A visible ocean fragment is the first water crossing. At grazing angles
// the neighbouring froxel columns can enter the sea many metres earlier.
// Integrating their water in front of the actual surface hides distant chop.
// Reconstruct only the air on this segment, retaining local mist and lights.
FogTransport fog_above_ocean(float2 uv, float distance)
{
    FogTransport result;
    result.scattering = 0.0f;
    result.transmittance = 1.0f;
    const uint samples = 6u;
    float step_length = distance / float(samples);
    float2 volume_uv = clamp(uv, 0.0f, 1.0f);
    [loop] for (uint i = 0u; i < samples; ++i)
    {
        float3 coord = float3(volume_uv, fog_distance_to_slice((float(i) + 0.5f) * step_length));
        float air = max(tex_fog_extinction.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), coord, 0).r, 0.0f);
        float3 light = tex_fog_air_source.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), coord, 0).rgb;
        result.scattering += result.transmittance * light * fog_segment_weight(air, step_length);
        result.transmittance *= exp(-air * step_length);
    }
    return result;
}

// Fast atmosphere source with precomputed phase functions and LUT dimensions hoisted outside the raymarch loop.
float3 atmosphere_source_precomputed(
    float3 position,
    float height,
    float3 light_dir,
    float phase_r,
    float phase_m,
    float2 ms_size,
    Texture2D transmittance_lut,
    Texture2D multiscatter_lut,
    SamplerState samp
)
{
    float h = max(height, 0.0f);
    float cos_sun = dot(normalize(position - earth_center), light_dir);
    float3 trans_sun = planet_transmittance(transmittance_lut, samp, h + earth_radius, cos_sun);
    float3 rayleigh = rayleigh_scatter * get_rayleigh_density(h);
    float3 mie = mie_scatter * get_mie_density(h);
    float3 single_scatter = (rayleigh * phase_r + mie * phase_m) * trans_sun;
    float2 ms_uv = float2(cos_sun * 0.5f + 0.5f,
        sqrt(saturate(h / (atmosphere_radius - earth_radius))));
    ms_uv = (ms_uv * (ms_size - 1.0f) + 0.5f) / ms_size;
    float3 clear_air = single_scatter + (rayleigh + mie) * multiscatter_lut.SampleLevel(samp, ms_uv, 0).rgb;
    // Below a closed deck the same diffuse sky that lights surfaces also
    // illuminates the air. The hemispheric mean of the overcast distribution
    // over 4pi is 3/(7pi) times horizontal illuminance. Keep extinction intact.
    float deck = overcast_fraction(h, cos_sun);
    float3 diffuse_air = (rayleigh + mie) * trans_sun * (saturate(cos_sun) * overcast_diffuse_transmission * (3.0 / (7.0 * PI)));
    return lerp(clear_air, diffuse_air, deck);
}

// Integrate finite camera rays through the same atmosphere used by the sky.
// The local fog/water integral supplies transport over each interval. Recover
// its effective extinction and combine the media before Beer integration, so
// neither medium's in-scattering bypasses attenuation by the other.
FogTransport integrate_camera_atmosphere(float2 screen_uv, float3 surface_pos, float3 direction, float ray_length, FogTransport local_end)
{
    float3 origin = get_camera_position();
    if (buffer_frame.ocean_enabled > 0.5f && max(origin.y, surface_pos.y) < buffer_frame.ocean_sea_level)
        return local_end;

    float3 sun_direction = normalize(-light_parameters[0].direction);
    float moon_scale = night_moon_to_sun * buffer_frame.celestial_moon.w;
    bool use_sun = sun_direction.y > -0.31f;
    bool use_moon = moon_scale > 0.0f && sun_direction.y < 0.05f;
    if (!use_sun && !use_moon)
    {
        // Still apply extinction for finite geometry when neither sun nor moon contributes in-scatter
        float mid_h = get_height(origin + direction * (ray_length * 0.5f));
        bool submerged = buffer_frame.ocean_enabled > 0.5f && (origin.y + direction.y * (ray_length * 0.5f)) < buffer_frame.ocean_sea_level;
        if (!submerged && mid_h >= 0.0f && mid_h < atmosphere_radius - earth_radius)
            local_end.transmittance *= exp(-get_extinction(mid_h) * ray_length);
        return local_end;
    }

    float3 sun_radiance_toa = get_sun_radiance_toa();
    float mu_sun = dot(direction, sun_direction);
    float phase_r_sun = rayleigh_phase(mu_sun);
    float phase_m_sun = cornette_shanks_phase(mu_sun, mie_g);
    float3 moon_dir = buffer_frame.celestial_moon.xyz;
    float mu_moon = use_moon ? dot(direction, moon_dir) : 0.0f;
    float phase_r_moon = use_moon ? rayleigh_phase(mu_moon) : 0.0f;
    float phase_m_moon = use_moon ? cornette_shanks_phase(mu_moon, mie_g) : 0.0f;
    float2 ms_size;
    tex2.GetDimensions(ms_size.x, ms_size.y);

    bool has_local_transport = any(local_end.transmittance < 0.9999f) || any(local_end.scattering > 1e-7f);

    FogTransport result;
    result.scattering = 0.0f;
    result.transmittance = 1.0f;
    float3 atmosphere_transmittance = 1.0f;

    FogTransport local_start;
    local_start.scattering = 0.0f;
    local_start.transmittance = 1.0f;
    float previous_distance = 0.0f;
    uint steps = has_local_transport
        ? clamp(uint(ceil(ray_length / (mie_height * 1.5f))), 1u, 4u)
        : clamp(uint(ceil(ray_length / mie_height)), 1u, 6u);
    [loop]
    for (uint i = 0u; i < steps; ++i)
    {
        float fraction = float(i + 1u) / float(steps);
        float distance = ray_length * fraction * fraction;
        float dt = max(distance - previous_distance, 1e-6f);
        float3 position = origin + direction * ((distance + previous_distance) * 0.5f);
        float height = get_height(position);
        float3 extinction = 0.0f;
        float3 source = 0.0f;
        bool submerged = buffer_frame.ocean_enabled > 0.5f && position.y < buffer_frame.ocean_sea_level;
        if (!submerged && height >= 0.0f && height < atmosphere_radius - earth_radius)
        {
            extinction = get_extinction(height);
            if (use_sun)
            {
                source = atmosphere_source_precomputed(position, height, sun_direction, phase_r_sun, phase_m_sun,
                    ms_size, tex, tex2, GET_SAMPLER(sampler_bilinear_clamp)) * sun_radiance_toa;
            }
            if (use_moon)
            {
                source += atmosphere_source_precomputed(position, height, moon_dir, phase_r_moon, phase_m_moon,
                    ms_size, tex, tex2, GET_SAMPLER(sampler_bilinear_clamp)) * (sun_radiance_toa * moon_scale);
            }
        }
        // Clear rays use the same atmosphere samples without a second copy of
        // the LUT and phase code. They need no froxel reads or local ratios.
        if (!has_local_transport)
        {
            float3 weight;
            [unroll] for (uint channel = 0u; channel < 3u; ++channel)
                weight[channel] = fog_segment_weight(extinction[channel], dt);
            result.scattering += atmosphere_transmittance * source * weight;
            atmosphere_transmittance *= exp(-extinction * dt);
            previous_distance = distance;
            continue;
        }
        FogTransport local_next = local_end;
        if (i + 1u != steps)
            local_next = sample_fog_volume(screen_uv, distance);
        float3 local_ratio = saturate(local_next.transmittance / max(local_start.transmittance, 1e-20f));
        float3 local_extinction = -log(max(local_ratio, 1e-20f)) / dt;
        float3 combined_extinction = local_extinction + extinction;
        float3 combined_weight;
        float3 local_weight;
        [unroll] for (uint channel = 0u; channel < 3u; ++channel)
        {
            combined_weight[channel] = fog_segment_weight(combined_extinction[channel], dt);
            local_weight[channel] = fog_segment_weight(local_extinction[channel], dt);
        }
        float3 local_scattering = max(local_next.scattering - local_start.scattering, 0.0f);
        result.scattering += atmosphere_transmittance * (
            local_scattering * combined_weight / max(local_weight, 1e-20f)
            + local_start.transmittance * source * combined_weight);
        atmosphere_transmittance *= exp(-extinction * dt);
        local_start = local_next;
        previous_distance = distance;
    }
    result.transmittance = has_local_transport ? atmosphere_transmittance * local_end.transmittance : atmosphere_transmittance;
    return result;
}

// A sky sample already includes the full atmosphere. Finite camera rays
// integrate it only up to the first surface, including the air before water.
FogTransport sample_camera_fog(float2 screen_uv, float2 jitter, bool is_sky, float3 surface_pos, bool ocean_surface)
{
    float3 delta = surface_pos - get_camera_position();
    float ray_length = is_sky ? fog_far : length(delta);

    FogTransport volume;
    [branch] if (ocean_surface)
        volume = fog_above_ocean(screen_uv, ray_length);
    else
    {
        // Only a dither against banding, the volume itself is sampled smoothly.
        float2 cell_jitter = (jitter * 2.0f - 1.0f) * 0.2f / float2(fog_width, fog_height);
        // Jitter must not carry a ray across the sea level. The sky just above the
        // horizon otherwise picks up water columns, a noisy dark strip one cell tall.
        if (buffer_frame.ocean_enabled > 0.5f)
        {
            float sea_offset = buffer_frame.ocean_sea_level - get_camera_position().y;
            bool below = fog_view_direction(screen_uv).y * ray_length < sea_offset;
            bool below_jittered = fog_view_direction(screen_uv + cell_jitter).y * ray_length < sea_offset;
            if (below != below_jittered)
            {
                cell_jitter = 0.0f;
            }
        }
        volume = sample_fog_volume(screen_uv + cell_jitter, ray_length);
    }
    if (!is_sky && buffer_frame.cluster_light_count > 0u)
        volume = integrate_camera_atmosphere(screen_uv, surface_pos, delta / max(ray_length, 1e-6f), ray_length, volume);
    return volume;
}
#endif
