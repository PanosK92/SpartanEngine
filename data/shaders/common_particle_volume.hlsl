/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_PARTICLE_VOLUME
#define SPARTAN_PARTICLE_VOLUME

#include "common_particle_fluid.hlsl"

static const float volume_min_distance     = 0.5f;
static const float volume_max_distance     = 64.0f;
static const float volume_extinction_scale = 1.40f;

float volume_slice_to_distance(float slice_u)
{
    float k = volume_max_distance / volume_min_distance;
    return (pow(k, saturate(slice_u)) - 1.0f) / (k - 1.0f) * volume_max_distance;
}

float volume_distance_to_slice(float dist)
{
    float k = volume_max_distance / volume_min_distance;
    return saturate(log(max(dist, 0.0f) / volume_max_distance * (k - 1.0f) + 1.0f) / log(k));
}

// The same light path integrates extinction inside a plume and at an opaque
// receiver. Only the screen grid stops at the frustum. The air continues offscreen.
float particle_transmittance(float3 origin, float3 direction, float reach, uint taps, bool use_volume)
{
    float3 end = origin + direction * reach;
    bool use_air = fluid_enabled() && all(max(origin, end) >= fluid_origin()) &&
                   all(min(origin, end) <= fluid_origin() + fluid_size());
    use_volume = use_volume && distance(origin, get_camera_position()) < volume_max_distance + reach;
    if ((!use_air && !use_volume) || reach <= 0.001f)
        return 1.0f;

    float optical_depth = 0.0f;
    float near_t = 0.0f;
    [loop]
    for (uint i = 1u; i <= taps; ++i)
    {
        // Quadratic spacing keeps the first sample against the road even at low sun.
        float u = (float)i / (float)taps;
        float far_t = reach * u * u;
        float3 p = origin + direction * ((near_t + far_t) * 0.5f);
        float density = use_air ? fluid_sample_density(p) : 0.0f;
        if (use_volume)
        {
            float4 clip = mul(float4(p, 1.0f), get_view_projection());
            float dist = distance(p, get_camera_position());
            if (clip.w > 0.0f && all(abs(clip.xy) < clip.w) && dist < volume_max_distance)
            {
                float3 uvw = float3(ndc_to_uv(clip.xy / clip.w), volume_distance_to_slice(dist));
                float d = tex3d.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), uvw, 0.0f).a;
                if (isfinite(d)) density += max(d, 0.0f);
            }
        }

        // Filter out detail below the light step. Erosion removes proportionally
        // more mass at the dilute edge of a puff than in its dense core.
        optical_depth += density * lerp(0.45f, 0.84f, saturate(density)) * (far_t - near_t);
        near_t = far_t;
        if (optical_depth > 5.0f)
            break;
    }
    return exp(-optical_depth * volume_extinction_scale);
}

#endif
