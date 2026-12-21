/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= includes =========
#include "common.hlsl"
#include "shared_fog.h"
//====================

// histogram based metering as described in lagarde and de rousiers, moving frostbite to pbr
static const uint  thread_count            = 256;
static const uint  histogram_bin_count     = 256;
static const float histogram_log2_min      = -8.0f;  // log2 nits, histogram floor
static const float histogram_log2_max      = 18.0f;  // log2 nits, histogram ceiling
static const float percentile_low          = 0.4f;   // keep shaded subjects in the meter
static const float percentile_high         = 0.9f;   // reject the brightest tail so the sun doesn't darken the frame
static const float avg_nits_min            = 0.01f;  // adaptation floor, keeps night scenes dark
static const float avg_nits_max            = 20000.0f; // adaptation ceiling, sun drenched scene
static const float metering_edge_weight    = 0.45f;  // a pan should not change the importance of a window too much
static const uint2 meter_size              = uint2(128, 72);
static const float weight_fixed_point      = 1024.0f;

groupshared uint g_histogram[histogram_bin_count];
groupshared uint g_bin_fraction[histogram_bin_count];

// Estimate incident light around the camera instead of letting the brightest
// surface in view determine whether we are in the shade. The sky probe already
// integrates sky and direct sun through clouds. Near-field visibility is a soft
// cue only: trees and a car roof can occlude the sky as well as a building.
float environment_reference(float meter)
{
    if (!pass_bool(pass_auto_exposure::has_sky_probe))
        return meter;

    float ground = tex4.Load(int3(2, 0, 0)).a;
    if (!isfinite(ground) || ground <= 0.0f)
        return meter;

    float daylight = smoothstep(1.0f, 6.0f, log2(ground));
    float open_sky = 0.5f;
    float confidence = 0.45f;
    if (is_ray_traced_shadows_enabled() || is_restir_pt_enabled())
    {
        open_sky = 0.0f;
        [unroll]
        for (uint i = 0; i < 4; ++i)
        {
            float2 uv = float2(i & 1u, i >> 1u) * 0.5f + 0.25f;
            open_sky += 0.25f * tex_fog_sky_visibility.SampleLevel(
                GET_SAMPLER(sampler_trilinear_clamp), float3(uv, fog_distance_to_slice(0.45f)), 0);
        }
        confidence = 1.0f;
    }

    // Ground is horizontal and fully lit. A typical subject receives less,
    // particularly under cover. Bound the bias for tunnels and artificial light.
    float reference = log2(ground) - lerp(4.85f, 1.5f, open_sky);
    return clamp(meter + daylight * confidence * clamp(reference - meter, -2.5f, 2.5f), log2(avg_nits_min), log2(avg_nits_max));
}

[numthreads(16, 16, 1)]
void main_cs(uint group_index : SV_GroupIndex)
{
    g_histogram[group_index] = 0;
    g_bin_fraction[group_index] = 0;
    GroupMemoryBarrierWithGroupSync();

    // Fixed stratified taps work at every output size without building a mip chain.
    for (uint i = group_index; i < meter_size.x * meter_size.y; i += thread_count)
    {
        uint seed = hash_mix(i);
        float2 jitter = float2(seed & 65535u, seed >> 16u) / 65536.0f;
        float2 uv = (uint2(i % meter_size.x, i / meter_size.x) + jitter) / float2(meter_size);
        float3 color = tex.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0).rgb;
        color = max(select(isfinite(color), color, 0.0f), 0.0f);
        float lum_nits = luminance(radiometric_to_photometric(color));

        // photographic center weighted metering mask
        float2 ndc   = uv * 2.0f - 1.0f;
        float weight = lerp(metering_edge_weight, 1.0f, exp(-dot(ndc, ndc) * 1.5f));

        // Meter the subject when a large part of the frame is sky. Keep a small
        // sky contribution so looking straight up still gives a valid meter.
        // Depth is reverse-Z at the internal resolution, before upscaling.
        if (pass_bool(pass_auto_exposure::has_depth))
        {
            float2 depth_uv = screen_uv_to_render_uv(uv);
            float depth = tex3.SampleLevel(samplers[sampler_point_clamp], depth_uv, 0).r;
            weight *= depth > 0.0f ? 1.0f : 0.12f;
        }

        float log2_lum   = log2(max(lum_nits, exp2(histogram_log2_min)));
        float normalized = saturate((log2_lum - histogram_log2_min) / (histogram_log2_max - histogram_log2_min));
        // Retain the mean within each bin so a uniform patch meters continuously
        // instead of jumping by 0.1 EV. 128x72 samples * 1024 * 255 fits in uint.
        float position = normalized * (histogram_bin_count - 1);
        uint bin = (uint)position;
        uint sample_weight = (uint)(weight * weight_fixed_point);
        InterlockedAdd(g_histogram[bin], sample_weight);
        InterlockedAdd(g_bin_fraction[bin], (uint)(frac(position) * 255.0f * sample_weight + 0.5f));
    }
    GroupMemoryBarrierWithGroupSync();

    if (group_index != 0)
    {
        return;
    }

    float total_weight = 0.0f;
    for (uint bin = 0; bin < histogram_bin_count; bin++)
    {
        total_weight += g_histogram[bin];
    }

    // average log2 luminance over the percentile band, tails are excluded from the meter
    float weight_low  = total_weight * percentile_low;
    float weight_high = total_weight * percentile_high;
    float log2_sum    = 0.0f;
    float weight_sum  = 0.0f;
    float cumulative  = 0.0f;
    for (uint bin = 0; bin < histogram_bin_count; bin++)
    {
        float bin_weight  = g_histogram[bin];
        if (bin_weight == 0.0f)
            continue;
        float band_weight = max(min(cumulative + bin_weight, weight_high) - max(cumulative, weight_low), 0.0f);
        float position    = bin + g_bin_fraction[bin] / (255.0f * bin_weight);
        float bin_log2    = lerp(histogram_log2_min, histogram_log2_max, position / (histogram_bin_count - 1));
        log2_sum         += bin_log2 * band_weight;
        weight_sum       += band_weight;
        cumulative       += bin_weight;
    }
    float meter = clamp(log2_sum / max(weight_sum, 0.000001f), log2(avg_nits_min), log2(avg_nits_max));
    float reference = environment_reference(meter);
    const float view_weight = 0.16f;
    float adapted = lerp(reference, meter, view_weight);

    float previous = tex2.Load(int3(0, 0, 0)).r;
    float previous_reference = tex2.Load(int3(1, 0, 0)).r;
    float previous_adapted = tex2.Load(int3(2, 0, 0)).r;
    float speed = pass_float(pass_auto_exposure::adaptation_speed);
    if (speed > 0.0f && previous > 0.0f && isfinite(previous) && isfinite(previous_reference) && isfinite(previous_adapted))
    {
        // Track weather slowly, but let the reference catch up quickly through a
        // tunnel entrance. Limit fast view-dependent motion to a stop either way.
        float dt = speed * buffer_frame.delta_time_real;
        float rate = lerp(6.0f, 12.0f, smoothstep(0.25f, 1.5f, abs(reference - previous_reference)));
        reference = lerp(previous_reference, reference, 1.0f - exp(-dt * rate));
        float target = reference + clamp(view_weight * (meter - reference), -1.0f, 1.0f);
        float delta = target - previous_adapted;
        float response = delta > 0.0f ? 14.0f : 9.0f;
        // Ignore sub-perceptual meter jitter instead of chasing it on every frame.
        adapted = previous_adapted + (delta - clamp(delta, -0.05f, 0.05f)) * (1.0f - exp(-dt * response));
    }

    // Match manual camera calibration. Keep the night limit and artistic
    // compensation outside the feedback loop and local contrast calculation.
    float ev100 = lighting_meter_ev100(exp2(adapted));
    float exposure = min(lighting_exposure_from_ev100(ev100), 0.30f);
    tex_uav[uint2(0, 0)] = exposure * exp2(pass_float(pass_auto_exposure::exposure_compensation));
    tex_uav[uint2(1, 0)] = reference;
    tex_uav[uint2(2, 0)] = adapted;
}
