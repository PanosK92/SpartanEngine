/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_RESTIR
#include "common.hlsl"
#include "restir_reservoir.hlsl"

// Reconstruction cannot estimate a surface absent from the low-resolution
// guides. Trace the existing independent path estimator at that surface instead
// of substituting black or unoccluded analytic lighting. The missing-sample mask
// depends only on geometry, not the random radiance draw.
[numthreads(8, 8, 1)]
void main_cs(uint3 dispatch_id : SV_DispatchThreadID)
{
    uint2 pixel = dispatch_id.xy;
    uint2 size;
    tex_uav.GetDimensions(size.x, size.y);
    if (any(pixel >= size))
        return;
    if (tex_uav[pixel].a >= 0.0f)
        return;

    float2 uv = restir_primary_uv(pixel, size);
    float3 position = restir_primary_position(uv);
    float3 normal = get_normal(uv);
    float3 geometric_normal = get_geometric_normal(uv);
    float4 material = get_material(uv);
    float3 albedo = saturate(tex_albedo.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).rgb);
    float roughness = max(material.r, 0.04f);
    float metallic = material.g;
    float3 view = normalize(get_camera_position() - position);
    uint2 block = pixel / 8u;
    restir_light_tile_index = xxhash32(block.x ^ xxhash32(block.y) ^ buffer_frame.frame) % RESTIR_LIGHT_TILE_COUNT;
    restir_load_primary_material(uv);
    PathSurface surface = restir_camera_primary(position, normal, geometric_normal, view, albedo, roughness, metallic);
    // These pixels bypass NRD entirely. Average independent paths with outlier clamping
    // so a single high-weight specular glint on a thin edge cannot explode into a bloom flare.
    const uint sample_count = 4u;
    float3 samples[4];
    float sample_luma[4];
    bool smooth_dielectric = restir_is_smooth_dielectric_primary(surface);
    uint branch_count = smooth_dielectric ? 2u : 1u;
    [loop] for (uint i = 0; i < sample_count; ++i)
    {
        float3 sample_sum = 0.0f;
        [loop] for (uint branch = 0u; branch < branch_count; ++branch)
        {
            uint seed = create_seed_for_pass(pixel, buffer_frame.frame, 7u + i * branch_count + branch);
            uint replay_seed = seed;
            float3 sample_radiance;
            trace_path_from_primary(surface, view, get_camera_position(), replay_seed, seed, sample_radiance, false, (PathSample)0, smooth_dielectric ? int(branch) : -1);
            sample_radiance = all(isfinite(sample_radiance)) ? max(sample_radiance, 0.0f) : 0.0f;
            sample_sum += sample_radiance;
        }
        float l = luminance(sample_sum);
        const float knee = 10.0f;
        const float ceiling = 24.0f;
        if (l > knee)
        {
            float excess = l - knee;
            float span = ceiling - knee;
            sample_sum *= (knee + span * (excess / (excess + span))) / l;
            l = luminance(sample_sum);
        }
        samples[i] = sample_sum;
        sample_luma[i] = l;
    }

    // Clamp outliers against the lower-median (2nd-lowest) of the 4-sample batch.
    // Even if 2 of 4 rays hit noisy specular glints on a thin silhouette edge, they cannot
    // explode into bloom starbursts, while genuinely bright surfaces (3+ bright samples) stay intact.
    float l0 = sample_luma[0], l1 = sample_luma[1], l2 = sample_luma[2], l3 = sample_luma[3];
    float t;
    if (l0 > l1) { t = l0; l0 = l1; l1 = t; }
    if (l2 > l3) { t = l2; l2 = l3; l3 = t; }
    if (l0 > l2) { t = l0; l0 = l2; l2 = t; }
    if (l1 > l3) { t = l1; l1 = l3; l3 = t; }
    if (l1 > l2) { t = l1; l1 = l2; l2 = t; }
    float median_ref = 0.5f * (l0 + l1);
    float outlier_cap = max(median_ref * 2.5f + 0.25f, 0.5f);
    float3 radiance = 0.0f;
    [unroll] for (uint j = 0u; j < sample_count; ++j)
    {
        float3 c = samples[j];
        if (sample_luma[j] > outlier_cap && sample_luma[j] > 1e-6f)
        {
            c *= outlier_cap / sample_luma[j];
        }
        radiance += c / float(sample_count);
    }
    // Alpha zero is valid lighting but is not a denoised accumulation history.
    tex_uav[pixel] = float4(all(isfinite(radiance)) ? radiance : 0.0f, 0.0f);
}
