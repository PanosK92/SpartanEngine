/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============
#include "fog.hlsl"
#include "sky/cloud_shadow.hlsl"
#include "fog_medium.hlsl"
#include "light_cluster.hlsl"
#include "sky/atmosphere.hlsl"
//=======================

struct FogSkyProbe
{
    float3 sun;
    float3 zenith;
    float3 isotropic;
    float3 light_dir;
};

#if defined(FOG_INJECT)

groupshared FogSkyProbe fog_group_sky;
static const uint fog_light_mask_words = 8u;
groupshared uint fog_group_air_lights[fog_light_mask_words];

// Cull local lights once for the entire group's air segments. A cone enclosing
// the four corner rays and the full depth interval gives a conservative sphere.
// Large light lists and displaced water samples retain the unrestricted path.
bool fog_air_light_visible(uint3 group_id, uint index)
{
    // One more cell on each side, the beam filter reaches into the neighbours.
    float2 uv0 = (float2(group_id.xy * 8u) - 1.0f) / float2(fog_width, fog_height);
    float2 uv1 = (float2(group_id.xy * 8u + 8u) + 1.0f) / float2(fog_width, fog_height);
    float3 direction = fog_view_direction((uv0 + uv1) * 0.5f);
    float cosine = 1.0f;
    [unroll] for (uint corner = 0u; corner < 4u; ++corner)
    {
        float2 uv = float2((corner & 1u) ? uv1.x : uv0.x, (corner & 2u) ? uv1.y : uv0.y);
        cosine = min(cosine, dot(direction, fog_view_direction(uv)));
    }
    if (cosine <= 0.0f) return true;
    cosine -= 1e-6f; // keep the cone conservative after normalized-dot roundoff
    float d0 = fog_slice_to_distance(float(group_id.z * 4u) / float(fog_depth));
    float d1 = fog_slice_to_distance(float(group_id.z * 4u + 4u) / float(fog_depth));
    float3 center = get_camera_position() + direction * ((d0 + d1) * 0.5f);
    float radius = (d1 - d0) * 0.5f + d1 * sqrt(max(2.0f * (1.0f - cosine), 0.0f));
    radius += 0.05f + max(max(abs(center.x), abs(center.y)), abs(center.z)) * 1e-6f;
    LightParameters light = light_parameters[volumetric_light_indices[index]];
    float extent = light.range;
    if ((light.flags & (1u << 6)) != 0u)
        extent += light.area_radius;
    float3 delta = light.position - center;
    if ((light.flags & 1u) == 0u)
    {
        if (dot(delta, delta) > (radius + extent) * (radius + extent))
            return false;
        // A rectangle emits only on its front side. Every point on its plane
        // has the same signed distance along the emitter normal.
        if ((light.flags & (1u << 6)) != 0u &&
            dot(delta, light.direction) > radius * length(light.direction))
            return false;
        // A spotlight's range sphere includes most of the space behind and
        // beside its beam. Cull that space before every cell constructs the
        // light and samples its IES profile. Area emitters use a different
        // attenuation model and retain their expanded range sphere.
        if ((light.flags & (1u << 2)) != 0u && (light.flags & (1u << 6)) == 0u &&
            light.angle > 0.0f && light.angle < 1.5697963f &&
            dot(light.direction, light.direction) > 1e-8f)
        {
            float angle = lighting_spot_half_angle(light.angle);
            if (light_ies_slot(light.flags) != 0u)
                angle = atan(1.414214f * tan(angle));
            if (!cone_intersects_sphere(light.position, normalize(light.direction), extent,
                cos(angle), sin(angle), center, radius))
                return false;
        }
    }
    return true;
}

#elif defined(FOG_SKY_VISIBILITY)

// mean albedo of what lies under the haze, land and sea together
static const float3 fog_ground_albedo = float3(0.15f, 0.15f, 0.13f);

// Sample three elevation bands, issuing all azimuth samples together.
groupshared float4 fog_ring_samples[18];

void fog_sample_sky_band(uint index)
{
    static const float elevation[3] = { 0.1745f, 0.5585f, 0.9948f };
    uint band = index / 6u;
    float azimuth = (float(index % 6u) + 0.5f * float(band)) * (PI2 / 6.0f);
    float3 dir = float3(cos(azimuth) * cos(elevation[band]), sin(elevation[band]), sin(azimuth) * cos(elevation[band]));
    float3 sky = min(tex.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(dir), 7).rgb, 50.0f);

    // The fog volume treats leaf cards as solid. Check for a roof separately
    // in 18 fixed world directions per camera, independent of the view angle.
    float covered = 0.0f;
    #ifdef RAY_TRACING_ENABLED
    if (pass_bool(pass_fog::trace_shadows))
    {
        RayDesc ray;
        ray.Origin = get_camera_position();
        ray.Direction = normalize(dir + float3(0.0f, 1.0f, 0.0f));
        ray.TMin = 0.8f; // ignore nearby geometry such as a car headliner
        ray.TMax = 12.0f;
        RayQuery<RAY_FLAG_CULL_NON_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
        query.TraceRayInline(tlas, RAY_FLAG_NONE, 0x11, ray);
        query.Proceed();
        covered = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 1.0f : 0.0f;
    }
    #endif
    fog_ring_samples[index] = float4(sky, covered);
}

// The probe is identical for every cell in the dispatch.
FogSkyProbe fog_build_sky_probe(out float ground_nits, out float cover)
{
    cover = 0.0f;
    const uint sky_mip = 7;
    FogSkyProbe probe;
    probe.light_dir = float3(0.0f, 1.0f, 0.0f);
    bool has_sun = buffer_frame.cluster_light_count > 0u &&
        (light_parameters[0].flags & (1u << 0)) != 0u;
    if (has_sun)
    {
        probe.light_dir = normalize(-light_parameters[0].direction);
    }

    float3 sun_sample_dir = float3(probe.light_dir.x, max(probe.light_dir.y, 0.0f), probe.light_dir.z);
    sun_sample_dir = dot(sun_sample_dir, sun_sample_dir) > 1e-8f
        ? normalize(sun_sample_dir) : float3(0.0f, 1.0f, 0.0f);
    probe.sun = tex.SampleLevel(
        GET_SAMPLER(sampler_trilinear_clamp),
        direction_sphere_uv(sun_sample_dir),
        sky_mip
    ).rgb;
    probe.zenith = tex.SampleLevel(
        GET_SAMPLER(sampler_trilinear_clamp),
        direction_sphere_uv(float3(0.0f, 1.0f, 0.0f)),
        sky_mip
    ).rgb;

    const float sky_color_max = 50.0f;
    probe.sun    = min(probe.sun, sky_color_max);
    probe.zenith = min(probe.zenith, sky_color_max);

    // haze scatters the whole dome above and the lit ground below, the zenith alone is the
    // darkest part of a clear sky and left the mist at half the horizon it covers, so the upper
    // hemisphere is averaged over four elevation bands by solid angle and by cosine (for the
    // irradiance the ground receives), and the ground sends back its albedo of sun plus sky
    static const float band_solid[4]     = { 0.342f, 0.365f, 0.233f, 0.060f };
    static const float band_cosine[4]    = { 0.117f, 0.383f, 0.383f, 0.117f };
    float3 sky_mean     = probe.zenith * band_solid[3];
    float3 sky_cos_mean = probe.zenith * band_cosine[3];
    [unroll]
    for (uint band = 0u; band < 3u; band++)
    {
        float3 ring = 0.0f;
        [unroll]
        for (uint i = 0u; i < 6u; i++)
        {
            float4 sample_value = fog_ring_samples[band * 6u + i];
            ring += sample_value.rgb;
            cover += sample_value.a / 18.0f;
        }
        ring         /= 6.0f;
        sky_mean     += ring * band_solid[band];
        sky_cos_mean += ring * band_cosine[band];
    }

    float3 ground_irradiance = PI * sky_cos_mean;
    if (has_sun)
    {
        // The sky probe represents the air around the camera. Clouds also
        // attenuate the direct sunlight that the ground bounces into that air.
        float3 camera = get_camera_position();
        float visibility = cloud_shadow_sample(tex5, GET_SAMPLER(sampler_bilinear_clamp), camera, probe.light_dir, camera);
        ground_irradiance += light_parameters[0].color.rgb * light_parameters[0].intensity * saturate(probe.light_dir.y) * visibility;
    }
    float3 ground = fog_ground_albedo * ground_irradiance / PI;
    // The exposure meter uses the same overcast or sunlit ground, independent of camera orientation.
    ground_nits = radiometric_to_photometric(luminance(ground));
    probe.isotropic = 0.5f * (sky_mean + ground);
    return probe;
}
#endif

#if defined(FOG_INJECT)

float3 fog_sky_ambient(FogSkyProbe probe, float2 uv, float distance, float3 ray_direction, bool in_water)
{
    float3 sky_sun = probe.sun;
    float3 sky_zenith = in_water ? probe.zenith : probe.isotropic;
    float sun_lobe = pow(saturate(dot(ray_direction, probe.light_dir)), 4.0f);

    // These low-frequency sky probes also need visibility. Without it every enclosed
    // room receives blue outdoor inscattering, which auto exposure then amplifies.
    // Visibility is traced once per coarse cell by the sky visibility pass.
    #ifdef RAY_TRACING_ENABLED
    if (pass_bool(pass_fog::trace_shadows))
    {
        float sky_visibility = tex_fog_sky_visibility.SampleLevel(
            GET_SAMPLER(sampler_trilinear_clamp),
            float3(uv, fog_distance_to_slice(distance)),
            0.0f
        ).r;
        sky_zenith *= sky_visibility;
        sky_sun *= sky_visibility;
    }
    #endif
    return lerp(sky_zenith, sky_sun, sun_lobe);
}

// what the medium at a sample sends toward the camera per unit of light arriving from light_dir
float3 fog_light_scattering(Light light, float3 sample_pos, float3 ray_direction, float3 light_dir, bool in_water, float3 sigma_s)
{
    // Keep sun shafts visible from oblique underwater views as well as looking
    // directly toward the sun; the previous narrow g=0.72 lobe hid most of them.
    float phase_g = in_water || light.is_directional() ? 0.4f : 0.6f;
    float phase = henyey_greenstein_phase(dot(ray_direction, light_dir), phase_g);
    float3 scattering = phase * sigma_s;
    if (!in_water && !light.is_directional())
    {
        // Local lights illuminate the same molecular air and aerosols as the
        // sun/sky. Mist adds particles; zero mist never removes the atmosphere.
        // Baseline extinction is applied once by integrate_camera_atmosphere,
        // which also supplies the sun/moon source (do not count those twice).
        float height = get_height(sample_pos);
        if (height >= 0.0f && height < atmosphere_radius - earth_radius)
        {
            float cosine = dot(ray_direction, light_dir);
            scattering += rayleigh_scatter * get_rayleigh_density(height) * rayleigh_phase(cosine)
                + mie_scatter * get_mie_density(height) * cornette_shanks_phase(cosine, mie_g);
        }
    }
    return scattering;
}

// Mean attenuation over a cell. Near the car the cutoff of a headlamp is a sheet a few
// centimetres thick, a cell is far deeper. A few samples catch it in one slice and miss it
// in the next, which draws bars across the beam that crawl as the camera moves.
// The R3 sequence spreads the taps evenly along any direction the sheet may have, and they
// reach into the neighbours so the edge ramps instead of stepping.
float fog_filter_attenuation(Light light, uint slot, float3 sample_pos, float3 ray_direction, uint2 pixel, float depth_reach, float sample_radius, uint stratum)
{
    float2 uv = (float2(pixel) + 0.5f) / float2(fog_width, fog_height);
    float distance = length(sample_pos - get_camera_position());
    float3 cell_x = (fog_view_direction(uv + float2(1.0f / float(fog_width), 0.0f)) - ray_direction) * distance;
    float3 cell_y = (fog_view_direction(uv + float2(0.0f, 1.0f / float(fog_height))) - ray_direction) * distance;

    // Work in the frame of the lamp, the profile is a function of xy / z there.
    float3x3 lamp = float3x3(light.right, cross(light.forward, light.right), light.forward);
    float3 centre = mul(lamp, sample_pos - light.position);
    float3 x = mul(lamp, cell_x);
    float3 y = mul(lamp, cell_y);
    float3 z = mul(lamp, ray_direction * depth_reach);

    // Most cells of a light never touch its beam.
    float3 reach = abs(x) + abs(y) + abs(z);
    float slope = tan(light.angle);
    if (any(abs(centre.xy) - reach.xy >= (centre.z + reach.z) * slope))
        return 0.0f;

    uint width, height;
    tex_ies.GetDimensions(width, height);
    float tiles = max(float(height) / float(max(width, 1u)), 1.0f);
    float inset = 0.5f / float(max(width, 1u));

    const uint tap_count = 8u;
    float sum = 0.0f;
    // Keep this flat. As a loop inside the light loop it made the whole pass two to three times slower.
    [unroll] for (uint i = 0u; i < tap_count; ++i)
    {
        float3 tap = frac(0.5f + float(i + stratum * tap_count) * float3(0.8191725f, 0.6710436f, 0.5497005f)) * 2.0f - 1.0f;
        float3 pos = centre + x * tap.x + y * tap.y + z * tap.z;
        float2 profile = pos.xy / (max(pos.z, 1e-4f) * slope);
        float edge = max(abs(profile.x), abs(profile.y));
        float2 texel = clamp(float2(0.5f + 0.5f * profile.x, 0.5f - 0.5f * profile.y), inset, 1.0f - inset);
        texel.y = (float(slot - 1u) + texel.y) / tiles;
        float inside = pos.z > 1e-4f && edge < 1.0f ? 1.0f : 0.0f;
        sum += inside * tex_ies.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), texel, 0.0f).r * lighting_ies_border(edge)
            * lighting_inverse_square(dot(pos, pos) + sample_radius * sample_radius);
    }
    return sum / float(tap_count) * light.compute_attenuation_range(length(centre));
}

float3 fog_evaluate_light(
    Light light,
    float3 sample_pos,
    float3 ray_direction,
    uint2 pixel,
    bool in_water,
    float3 sigma_s,
    float angular_footprint,
    float sample_radius,
    float depth_reach,
    uint stratum
)
{
    // Celestial scattering in clear air is already evaluated by the atmosphere.
    if (!in_water && light.is_directional() && !any(sigma_s > 0.0f)) return 0.0f;
    float3 light_dir;
    float local_atten;
    // Only a measured profile has edges finer than a cell, plain cones are soft.
    uint ies_slot = !in_water && light.is_spot() ? light_ies_slot(light.flags) : 0u;
    if (ies_slot != 0u)
    {
        light_dir = normalize(light.position - sample_pos);
        local_atten = fog_filter_attenuation(light, ies_slot, sample_pos, ray_direction, pixel, depth_reach, sample_radius, stratum);
    }
    else
    {
        compute_volumetric_light_sample(light, sample_pos, light_dir, local_atten, sample_radius);
    }
    if (local_atten <= 0.0f)
    {
        return 0.0f;
    }

    float3 tint = 1.0f;
    if (in_water && light.is_directional())
    {
        // Sunlight cannot survive hundreds of optical depths. Avoid tracing
        // shadows for deep cells whose incident energy is already negligible.
        float depth = max(buffer_frame.ocean_sea_level - sample_pos.y, 0.0f);
        if (all(depth * get_ocean_extinction() > 12.0f)) return 0.0f;
    }

    // a local light in air keeps its direction, so what it scatters is known before the shadow ray is paid for
    // a view ray crosses at most two ranges of its support, where even the unshadowed scattering over that whole length
    // stays below what the display can show the sample adds nothing, a headlight beam at noon ends a few meters out
    bool is_local_in_air = !in_water && !light.is_directional();
    float3 scattering = 0.0f;
    if (is_local_in_air)
    {
        scattering = fog_light_scattering(light, sample_pos, ray_direction, light_dir, in_water, sigma_s);
        if (!light_energy_is_visible(light.color * light.intensity * local_atten * scattering * (2.0f * light.far)))
        {
            return 0.0f;
        }
    }

    float visibility = 1.0f;
    if (light.has_shadows())
    {
    #ifdef RAY_TRACING_ENABLED
        // the atlas is not rendered with ray traced shadows, the tlas holds every caster
        if (pass_bool(pass_fog::trace_shadows))
        {
            visibility = fog_trace_shadow(light, sample_pos, light_dir);
        }
        else
    #endif
        if (pass_bool(pass_fog::sample_atlas))
        {
            visibility = visible(sample_pos, light, pixel);
        }
    }

    if (light.is_directional() && visibility > 0.0f)
    {
        visibility *= cloud_shadow_sample(
            tex5,
            GET_SAMPLER(sampler_bilinear_clamp),
            sample_pos,
            light_dir,
            get_camera_position()
        );

        if (in_water)
        {
            // Occluded sunlight contributes exactly zero. Its expensive FFT
            // caustic quadrature is only needed after visibility is known.
            // In particular, cells below the island's seabed never need it.
            if (visibility <= 0.0f) return 0.0f;
            float footprint = max(angular_footprint * length(sample_pos - get_camera_position()), 0.03f);
            tint = get_ocean_sun_transmission(sample_pos, light_dir, footprint);
            light_dir = -refract(-light_dir, float3(0.0f, 1.0f, 0.0f), 1.0f / 1.333f);
        }
    }

    // the sun's direction bends at the water surface above, so its scattering waits for the refracted direction
    if (!is_local_in_air)
    {
        scattering = fog_light_scattering(light, sample_pos, ray_direction, light_dir, in_water, sigma_s);
    }
    return light.color * light.intensity * local_atten * visibility * tint * scattering;
}

float3 fog_ambient_medium(FogSkyProbe probe, float2 uv, float distance, float3 sample_pos, float3 ray_direction, bool in_water)
{
    float3 ambient_transmission = 1.0f;
    if (in_water)
    {
        float depth = max(buffer_frame.ocean_sea_level - sample_pos.y, 0.0f);
        // Two-point quadrature of diffuse sky irradiance over the hemisphere.
        // With u = cos^2(theta) the cosine-weighted measure is uniform.
        float mu0, mu1;
        float t0 = ocean_entry_transmission(0.45970084f, mu0);
        float t1 = ocean_entry_transmission(0.88807383f, mu1);
        float3 optical_depth = get_ocean_extinction() * depth;
        ambient_transmission = 0.5f * (t0 * exp(-optical_depth / mu0) + t1 * exp(-optical_depth / mu1));
    }
    return any(ambient_transmission > 1e-5f)
        ? fog_sky_ambient(probe, uv, distance, ray_direction, in_water) * ambient_transmission : 0.0f;
}

// light parameters do not depend on the sample, build each light once per cell
float3 fog_light_samples(
    uint light_index,
    Surface surface,
    float3 positions[2],
    uint count,
    float3 ray_direction,
    bool in_water,
    float3 sigma_s,
    float angular_footprint,
    float sample_radius,
    float depth_reach
)
{
    LightParameters parameters = light_parameters[light_index];
    if (!in_water && (parameters.flags & 1u) != 0u && !any(sigma_s > 0.0f)) return 0.0f;
    if ((parameters.flags & 1u) == 0u)
    {
        float radius = parameters.range;
        if ((parameters.flags & (1u << 6)) != 0u)
            radius += parameters.area_radius;
        float3 delta0 = positions[0] - parameters.position;
        float3 delta1 = (count == 1u ? positions[0] : positions[1]) - parameters.position;
        // Every light sample is outside the finite attenuation support. Include
        // the area's full diagonal and roundoff slack to retain boundary samples.
        radius += 0.001f;
        if (dot(delta0, delta0) > radius * radius && dot(delta1, delta1) > radius * radius)
            return 0.0f;
    }
    Light light;
    light.Load(light_index);
    // The GPU bit now denotes the scattering distance budget, not an authored
    // enable switch. Celestial underwater transport always includes sunlight.
    if (!light.is_volumetric() && !(in_water && light.is_directional()))
    {
        return 0.0f;
    }

    float3 first_position = positions[0];
    if (!in_water && !light.is_directional())
    {
        // Renderer::UpdateLights stores the distance fade above the IES slot.
        light.intensity *= 1.0f - float(light.flags >> 24u) / 255.0f;
        // A long headlight beam can span much of the grid. Beyond its narrow
        // core use one stable shadow ray, keeping two only near the projector.
        if (count == 2u && light.has_shadows() && sample_radius > 0.25f)
        {
            float3 midpoint = lerp(positions[0], positions[1], 0.5f);
            float3 delta = midpoint - light.position;
            if (dot(delta, delta) > 20.0f * 20.0f)
            {
                first_position = midpoint;
                count = 1u;
                depth_reach *= 2.0f;
            }
        }
    }

    float3 rate = 0.0f;
    [loop]
    for (uint i = 0u; i < count; i++)
    {
        float3 position = i == 0u ? first_position : positions[1];
        rate += fog_evaluate_light(light, position, ray_direction, surface.pos, in_water, sigma_s, angular_footprint, sample_radius, depth_reach, i);
    }
    return rate / float(count);
}

float3 fog_light_medium(
    float3 positions[2],
    uint count,
    float3 ray_direction,
    uint3 thread_id,
    float2 uv,
    bool in_water,
    float3 sigma_s,
    float angular_footprint = 0.0f,
    float2 air_segment = float2(0.0f, 0.0f)
)
{
    // Clear air still scatters local lights through the baseline atmosphere.
    if (in_water && !any(sigma_s > 0.0f)) return 0.0f;
    Surface surface = fog_build_surface(positions[0], ray_direction, thread_id.xy, uv);
    float3 rate = 0.0f;
    uint sun_count = count;

    // A beam can fit entirely between the sun's alternating sample positions.
    // Always integrate the same two strata for local emitters in the fine grid.
    float3 local_positions[2] = { positions[0], positions[1] };
    float sample_radius = 0.0f;
    float depth_reach = 0.0f;
    if (!in_water)
    {
        float centre = air_segment.x;
        float width = air_segment.y;
        count = width >= 0.25f && centre < fog_slice_split ? 2u : 1u;
        float offset = count == 2u ? width * 0.25f : 0.0f;
        local_positions[0] = get_camera_position() + ray_direction * (centre - offset);
        local_positions[1] = get_camera_position() + ray_direction * (centre + offset);
        sample_radius = max(0.5f * centre / float(fog_height), 0.25f * width);
        depth_reach = width / float(count);
    }
    // The first mask holds just the sun. The remaining masks cover local
    // lights in ascending order. Sharing the inner loop keeps a single copy
    // of the shadow, scattering and underwater caustic code per medium.
    uint light_count = buffer_frame.volumetric_light_count;
    bool masked = !in_water && light_count <= fog_light_mask_words * 32u;
    uint words = (light_count + 31u) >> 5u;
    [loop] for (uint batch = 0u; batch <= words; ++batch)
    {
        bool sun = batch == 0u;
        uint lights = buffer_frame.cluster_light_count > 0u ? 1u : 0u;
        uint base = 0u;
        if (!sun)
        {
            base = (batch - 1u) * 32u;
            lights = 0xffffffffu >> (32u - min(32u, light_count - base));
            if (masked)
                lights = fog_group_air_lights[batch - 1u];
        }
        [loop] while (lights != 0u)
        {
            uint index = 0u;
            if (!sun)
                index = volumetric_light_indices[base + firstbitlow(lights)];
            lights &= lights - 1u;
            float3 samples[2] = {
                sun ? positions[0] : local_positions[0],
                sun ? positions[1] : local_positions[1]
            };
            rate += fog_light_samples(index, surface, samples, sun ? sun_count : count, ray_direction,
                in_water, sigma_s, angular_footprint, sun ? 0.0f : sample_radius, depth_reach);
        }
    }
    return rate;
}

// One density/lighting injection for both air and water. No camera-medium switch.
void fog_inject_cell(uint3 thread_id, inout bool water_cache_valid, inout float3 water_cache)
{
    if (any(thread_id >= uint3(fog_width, fog_height, fog_depth)))
        return;

    float2 uv = (float2(thread_id.xy) + 0.5f) / float2(fog_width, fog_height);
    float3 ray_direction = fog_view_direction(uv);
    float d0 = fog_slice_to_distance(float(thread_id.z) / float(fog_depth));
    float d1 = fog_slice_to_distance(float(thread_id.z + 1u) / float(fog_depth));
    float centre_distance = fog_slice_to_distance((float(thread_id.z) + 0.5f) / float(fog_depth));
    float3 sample_pos = get_camera_position() + ray_direction * centre_distance;
    // Filter unresolved density noise to the cell footprint, along and across the ray.
    float cell_footprint = max((d1 - d0) * 0.5f, centre_distance / float(fog_height));
    FogMedium medium = fog_sample_medium(sample_pos, get_camera_position().y + ray_direction.y * d0, get_camera_position().y + ray_direction.y * d1, cell_footprint, true);
    // Clear, dry cells outside every local light have no source or extinction.
    // The atmosphere pass already supplies celestial scattering. Avoid the
    // lighting quadrature and history setup for these provably empty cells.
    if (medium.water == 0.0f && medium.air_extinction == 0.0f &&
        buffer_frame.volumetric_light_count <= fog_light_mask_words * 32u)
    {
        uint local_lights = 0u;
        [unroll] for (uint word = 0u; word < fog_light_mask_words; ++word)
            local_lights |= fog_group_air_lights[word];
        if (local_lights == 0u)
        {
            tex_fog_water_source_uav[thread_id] = 0.0f;
            tex3d_uav[thread_id] = 0.0f;
            tex_fog_extinction_uav[thread_id] = 0.0f;
            return;
        }
    }
    // Preserve both source terms in interface cells. Lighting the entire cell
    // from its submerged centre makes the air above distant water alternate dark/light.
    float water_length = (d1 - d0) * medium.water;
    float air_length = (d1 - d0) - water_length;
    bool water_first = ray_direction.y > 0.0f;
    float air_start = d0 + (water_first ? water_length : 0.0f);
    float water_start = d0 + (water_first ? 0.0f : air_length);
    // Density and lighting belong to world-space media, independent of opaque
    // screen depth. Clamping a column to its centre pixel imprints silhouettes
    // into neighbouring rays and changes entire cells while approaching terrain.
    float air_distance = air_start + air_length * 0.5f;
    float3 air_position = get_camera_position() + ray_direction * air_distance;
    float3 scatter_rate = 0.0f;
    float air_extinction = 0.0f;
    if (air_length > 0.0f)
    {
        // Density is smooth within a cell. Pure air cells reuse the filtered
        // centre sample; interface cells resample the air segment they keep.
        air_extinction = medium.air_extinction;
        if (medium.water >= 0.001f)
        {
            air_extinction = fog_sample_medium(air_position, air_position.y, air_position.y, cell_footprint).air_extinction;
        }
        // Two strata along the ray resolve shadow edges, which carry the shafts.
        // Diffuse skylight is low frequency, evaluate it once per cell.
        float3 positions[2];
        positions[0] = get_camera_position() + ray_direction * (air_start + air_length * 0.25f);
        positions[1] = get_camera_position() + ray_direction * (air_start + air_length * 0.75f);
        float3 sigma_s = (air_extinction * 0.95f).xxx;
        // Subdivide near long segments where shadow edges move fast across a cell.
        // Beyond 28 m temporal reprojection already integrates ~11 frames, so alternating
        // the two strata across frames keeps shaft smoothness at half the RT ray count.
        uint air_samples = (air_length >= 0.25f && d1 < 28.0f) ? 2u : 1u;
        if (air_samples == 1u)
        {
            if (air_length < 0.25f)
            {
                positions[0] = air_position;
            }
            else
            {
                float stratum_t = (((buffer_frame.frame ^ thread_id.z) & 1u) == 0u) ? 0.25f : 0.75f;
                positions[0] = get_camera_position() + ray_direction * (air_start + air_length * stratum_t);
            }
        }
        scatter_rate = fog_light_medium(positions, air_samples, ray_direction, thread_id, uv, false, sigma_s, 0.0f, float2(air_distance, air_length));
        if (air_extinction > 0.0f)
            scatter_rate += fog_ambient_medium(fog_group_sky, uv, air_distance, air_position, ray_direction, false) * sigma_s;
    }
    medium.air_extinction = air_extinction;
    float water_distance = water_start + fog_segment_centroid(get_ocean_extinction().g, water_length);
    float water_sample_start = water_start;
    float water_sample_length = water_length;
    bool stable_water_sample = false;
    // Limit the source sample to the physical water column, not the screen's
    // opaque depth. A far cell can extend beneath the seabed by hundreds of
    // metres; lighting it there makes alternating black coastal rings.
    if (water_length > 0.0f && ray_direction.y < -0.001f)
    {
        float sea_entry = (buffer_frame.ocean_sea_level - get_camera_position().y) / ray_direction.y;
        // Far cells can be wider than the entire optically visible water
        // column. Anchor their representative lighting to the ocean entry,
        // rather than letting the sample jump with the frustum's slice phase.
        // Dense near-camera / underwater cells retain their local sampling.
        bool distant_entry = get_camera_position().y > buffer_frame.ocean_sea_level && sea_entry > fog_detail_far;
        stable_water_sample = distant_entry && d1 > fog_detail_far;
        float entry_distance = distant_entry ? sea_entry : water_start;
        float3 extinction = get_ocean_extinction();
        float column = distant_entry ? 8.0f / min(extinction.r, min(extinction.g, extinction.b)) : water_length;
        float3 entry = get_camera_position() + ray_direction * entry_distance;
        float valid;
        float bed = sample_ocean_terrain_height(entry.xz, valid);
        if (valid > 0.5f)
            column = min(column, max(entry.y - bed, 0.0f) / -ray_direction.y);
        water_distance = entry_distance + fog_segment_centroid(get_ocean_extinction().g, column);
        water_sample_start = entry_distance;
        water_sample_length = column;
    }
    float3 water_rate = 0.0f;
    // A seabed above the entry leaves no physical water column to illuminate.
    // Keep the medium/extinction data, but skip rays and caustics inside land.
    if (water_length > 0.0f && water_sample_length > 0.0f)
    {
        float angular_footprint = max(
            length(fog_view_direction(uv + float2(1.0f / float(fog_width), 0.0f)) - ray_direction),
            length(fog_view_direction(uv + float2(0.0f, 1.0f / float(fog_height))) - ray_direction));
        // Two spatial strata resolve variation along nearby cells as well as
        // across their footprint. Distant interface samples retain the stable
        // physical ocean-entry anchor above, including its seabed bound.
        uint water_samples = d1 <= fog_detail_far ? 2u : 1u;
        float3 positions[2];
        [unroll] for (uint j = 0u; j < 2u; ++j)
        {
            float offset = water_samples == 2u ? (float(j) * 2.0f - 1.0f) * 0.288675135f * water_sample_length : 0.0f;
            float d = water_samples == 2u ? clamp(water_distance + offset, water_sample_start, water_sample_start + water_sample_length) : water_distance;
            positions[j] = get_camera_position() + ray_direction * d;
        }
        if (stable_water_sample && water_cache_valid)
        {
            water_rate = water_cache;
        }
        else
        {
            water_rate = fog_light_medium(positions, water_samples, ray_direction, thread_id, uv, true, get_ocean_scattering(), angular_footprint);
            water_rate += fog_ambient_medium(fog_group_sky, uv, water_distance, get_camera_position() + ray_direction * water_distance, ray_direction, true) * get_ocean_scattering();
            // Far cells in this column use the same ocean-entry anchor, seabed
            // limit, footprint and single lighting sample. Reuse that exact
            // result for the next depth slice handled by this thread.
            if (stable_water_sample)
            {
                water_cache = water_rate;
                water_cache_valid = true;
            }
        }
    }
    // History texels represent cells, not their displaced lighting quadrature
    // points. Reproject the grid centre so a stationary camera samples exactly
    // the same texel each frame. Reprojecting the shortened air-segment midpoint
    // repeatedly mixed neighbouring cells, accumulating coastal rings.
    // Interface cells stay current; their split cannot be reprojected as air.
    float density = medium.air_extinction;
    if (!pass_bool(pass_fog::reset_history) && density > 0.0f && medium.water < 0.001f)
    {
        float4 previous = mul(float4(sample_pos, 1.0f), get_view_projection_previous_unjittered());
        float previous_distance = length(sample_pos - buffer_frame.camera_position_previous);
        float2 previous_uv = ndc_to_uv(previous.xy / max(previous.w, 1e-5f));
        float previous_u = fog_distance_to_slice(previous_distance);
        if (previous.w > 0.0f && is_valid_uv(previous_uv) && previous_distance < fog_far)
        {
            float4 history = tex3d.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), float3(previous_uv, previous_u), 0.0f);
            float density_change = abs(history.a - density) / max(density, 1e-5f);
            float keep = exp(-max(buffer_frame.delta_time_real, 0.001f) / 0.18f);
            keep *= 1.0f - smoothstep(0.25f, 0.75f, density_change);
            // The beams of the car the camera follows move with the camera, not with the
            // world. Take the history of whichever of the two agrees with this frame.
            float current = luminance(scatter_rate);
            float3 locked = tex3d.Load(int4(thread_id, 0)).rgb;
            if (abs(luminance(locked) - current) < abs(luminance(history.rgb) - current))
                history.rgb = locked;
            // Reprojection already accounts for camera motion. Retain small
            // shadow changes to filter grid aliasing; reject real light changes.
            float change = abs(luminance(history.rgb) - current)
                / max(max(luminance(history.rgb), current), 1e-6f);
            keep *= 1.0f - smoothstep(0.5f, 1.0f, change);
            scatter_rate = lerp(scatter_rate, history.rgb, keep);
        }
    }
    if (!pass_bool(pass_fog::reset_history) && medium.water > 0.999f && d1 <= fog_detail_far)
    {
        float4 previous = mul(float4(sample_pos, 1.0f), get_view_projection_previous_unjittered());
        float previous_distance = length(sample_pos - buffer_frame.camera_position_previous);
        float2 previous_uv = ndc_to_uv(previous.xy / max(previous.w, 1e-5f));
        if (previous.w > 0.0f && is_valid_uv(previous_uv) && previous_distance < fog_detail_far)
        {
            float4 history = tex_fog_water_source.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp),
                float3(previous_uv, fog_distance_to_slice(previous_distance)), 0.0f);
            float keep = min(exp(-max(buffer_frame.delta_time_real, 0.001f) / 0.06f), 0.85f);
            // Alpha is coverage, not luminance. Reject samples straddling air.
            keep *= smoothstep(0.99f, 1.0f, history.a);
            float change = abs(luminance(history.rgb) - luminance(water_rate))
                / max(max(luminance(history.rgb), luminance(water_rate)), 1e-6f);
            keep *= 1.0f - smoothstep(0.6f, 1.0f, change);
            water_rate = lerp(water_rate, history.rgb, keep);
        }
    }
    tex_fog_water_source_uav[thread_id] = float4(water_rate, water_length > 0.0f ? 1.0f : 0.0f);
    tex3d_uav[thread_id] = float4(scatter_rate, density);
    tex_fog_extinction_uav[thread_id] = float4(medium.air_extinction, medium.water, 0.0f, 0.0f);
}

[numthreads(8, 8, 2)]
void main_cs(uint3 group_id : SV_GroupID, uint3 local_id : SV_GroupThreadID, uint group_index : SV_GroupIndex)
{
    if (group_index < fog_light_mask_words)
        fog_group_air_lights[group_index] = 0u;
    uint light_count = min(buffer_frame.volumetric_light_count, fog_light_mask_words * 32u);
    if (light_count > 0u)
        GroupMemoryBarrierWithGroupSync();

    // Load the per-view probe while the other waves cull local lights.
    if (group_index == 0u)
    {
        fog_group_sky.sun       = tex4.Load(int3(0, 0, 0)).rgb;
        fog_group_sky.zenith    = tex4.Load(int3(1, 0, 0)).rgb;
        fog_group_sky.isotropic = tex4.Load(int3(2, 0, 0)).rgb;
        fog_group_sky.light_dir = tex4.Load(int3(3, 0, 0)).rgb;
    }
    for (uint i = group_index; i < light_count; i += 128u)
    {
        if (fog_air_light_visible(group_id, i))
            InterlockedOr(fog_group_air_lights[i >> 5u], 1u << (i & 31u));
    }
    GroupMemoryBarrierWithGroupSync();
    // Retain the CPU's 8x8x4 cell tiling with fewer resident threads per group.
    bool water_cache_valid = false;
    float3 water_cache = 0.0f;
    [loop] for (uint z = 0u; z < 4u; z += 2u)
        fog_inject_cell(group_id * uint3(8u, 8u, 4u) + local_id + uint3(0u, 0u, z), water_cache_valid, water_cache);
}

#elif defined(FOG_SKY_VISIBILITY)

// diffuse skylight is low frequency, trace its visibility once per coarse cell
[numthreads(8, 8, 4)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint3 group_id : SV_GroupID, uint group_index : SV_GroupIndex)
{
    // All injection groups see the same sky. Build it once per view, before
    // the bounds check so the entire first group participates in the barrier.
    if (all(group_id == 0u))
    {
        if (group_index < 18u)
            fog_sample_sky_band(group_index);
        GroupMemoryBarrierWithGroupSync();
        if (group_index == 0u)
        {
            float ground_nits, cover;
            FogSkyProbe probe = fog_build_sky_probe(ground_nits, cover);
            tex_uav[uint2(0, 0)] = float4(probe.sun, 0.0f);
            tex_uav[uint2(1, 0)] = float4(probe.zenith, 0.0f);
            tex_uav[uint2(2, 0)] = float4(probe.isotropic, ground_nits);
            tex_uav[uint2(3, 0)] = float4(probe.light_dir, cover);
        }
    }

    uint3 dims;
    tex_fog_sky_visibility_uav.GetDimensions(dims.x, dims.y, dims.z);
    if (any(thread_id >= dims))
        return;
    float visibility = 1.0f;
    #ifdef RAY_TRACING_ENABLED
    if (pass_bool(pass_fog::trace_shadows))
    {
        float2 uv = (float2(thread_id.xy) + 0.5f) / float2(dims.xy);
        float distance = fog_slice_to_distance((float(thread_id.z) + 0.5f) / float(dims.z));
        float3 position = get_camera_position() + fog_view_direction(uv) * distance;
        visibility = fog_trace_visibility(position, float3(0.0f, 1.0f, 0.0f), 10000.0f);
    }
    #endif
    tex_fog_sky_visibility_uav[thread_id] = visibility;
}

#elif defined(FOG_INTEGRATE)

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    if (thread_id.x >= fog_width || thread_id.y >= fog_height)
        return;
    float3 transmittance = 1.0f;
    float3 inscatter = 0.0f;
    tex_fog_scattering_uav[uint3(thread_id.xy, 0u)] = 0.0f;
    tex_fog_transmittance_uav[uint3(thread_id.xy, 0u)] = 1.0f;
    // loop invariants, the column direction and water extinction never change along the ray
    bool water_first = fog_view_direction((float2(thread_id.xy) + 0.5f) / float2(fog_width, fog_height)).y > 0.0f;
    float3 water_extinction = get_ocean_extinction();
    float d_start = 0.0f;
    [loop]
    for (uint z = 0u; z < fog_depth; z++)
    {
        float3 scatter = tex_fog_air_source[uint3(thread_id.xy, z)].rgb;
        float2 material = max(tex_fog_extinction[uint3(thread_id.xy, z)].rg, 0.0f);
        float air = material.r;
        float water_fraction = saturate(material.g);
        float d_end = fog_slice_to_distance(float(z + 1u) / float(fog_depth));
        float dt = d_end - d_start;
        d_start = d_end;
        float3 weight, step_t;
        // Most columns stay dry. Skip the water load and integrate grey air once.
        [branch] if (water_fraction == 0.0f)
        {
            weight = scatter * fog_segment_weight(air, dt);
            step_t = exp(-air * dt);
        }
        else
        {
            float3 water_scatter = tex_fog_water_source[uint3(thread_id.xy, z)].rgb;
            [unroll] for (uint channel = 0u; channel < 3u; channel++)
            {
                weight[channel] = fog_layered_weight(air, water_extinction[channel], scatter[channel],
                    water_scatter[channel], dt, water_fraction, water_first, dt);
                step_t[channel] = fog_layered_transmittance(air, water_extinction[channel], dt,
                    water_fraction, water_first, dt);
            }
        }
        inscatter += transmittance * weight;
        transmittance *= step_t;
        tex_fog_scattering_uav[uint3(thread_id.xy, z + 1u)] = float4(inscatter, 0.0f);
        tex_fog_transmittance_uav[uint3(thread_id.xy, z + 1u)] = float4(transmittance, 1.0f);
    }
}

#elif defined(FOG_COMPOSITE)

#include "fog_camera.hlsl"

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    float2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    if (any(thread_id.xy >= uint2(resolution)))
        return;

    // Only ocean surfaces need the material flag. Avoid a full Surface::Build.
    float2 uv = (float2(thread_id.xy) + 0.5f) / resolution;
    float2 screen_uv = render_uv_to_screen_uv(uv);
    float depth = tex_depth[thread_id.xy].r;
    bool is_sky = depth <= 0.0f;
    float3 surface_pos = is_sky ? 0.0f : get_position(depth, screen_uv);
    bool ocean_surface = false;
    if (!is_sky && buffer_frame.ocean_enabled > 0.5f && get_camera_position().y >= buffer_frame.ocean_sea_level)
    {
        uint material_index = gbuffer_unpack_material_index(tex_normal[thread_id.xy].x, tex_material[thread_id.xy]);
        ocean_surface = material_is_open_water(material_parameters[material_index]);
    }
    FogTransport volume = sample_camera_fog(screen_uv, noise_blue2(float2(thread_id.xy)), is_sky, surface_pos, ocean_surface);
    float4 color = tex_uav[thread_id.xy];
    float mode = pass_float(pass_fog::debug_mode);
    if (mode < 0.5f)
        color.rgb = color.rgb * volume.transmittance + volume.scattering;
    else if (mode < 1.5f)
        color.rgb = volume.scattering;
    else if (mode < 2.5f)
        color.rgb = volume.transmittance;
    tex_uav[thread_id.xy] = validate_output(color);
}
#endif
