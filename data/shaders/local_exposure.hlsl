/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common.hlsl"

// Bilateral grid in screen XY and log luminance. Overlapping tent footprints keep
// the grid continuous as edges move. The range filter keeps the two sides of a
// doorway separate even when both fall inside the same footprint.
groupshared uint sums[exposure_grid::slices];
groupshared uint weights[exposure_grid::slices];
groupshared float base_ev[exposure_grid::slices];

// A 16x16 group deposits at most 256 * 1024 * 256 * 15 into one bin.
// Even the 1:2:1 range filter's worst-case sum fits an unsigned integer.
static const float weight_scale = 1024.0f;
static const float value_scale = 256.0f;

void accumulate(uint slice, float value, float weight)
{
    uint w = uint(weight * weight_scale + 0.5f);
    InterlockedAdd(weights[slice], w);
    InterlockedAdd(sums[slice], uint(value * value_scale * w + 0.5f));
}

[numthreads(16, 16, 1)]
void main_cs(uint3 tile : SV_GroupID, uint3 tid : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    if (index < exposure_grid::slices)
    {
        sums[index] = 0;
        weights[index] = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    // Adjacent tiles share their stratified samples. Keep the pattern fixed
    // across frames so thin lights don't hit a whole column of taps at once.
    uint2 cell = tile.xy * 8u + tid.xy;
    uint seed = hash_mix(cell.x + cell.y * (exposure_grid::width + 1u) * 8u);
    float2 jitter = float2(seed & 65535u, seed >> 16u) / 65536.0f;
    float2 offset = (tid.xy + jitter) / 8.0f - 1.0f;
    float2 uv = (tile.xy + 0.5f + offset) / float2(exposure_grid::width, exposure_grid::height);
    float3 rgb = tex.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0).rgb;
    float nits = radiometric_to_photometric(luminance(max(rgb, 0.0f)));
    float ev = log2(max(isfinite(nits) ? nits : 0.0f, exp2(exposure_grid::min_ev)));
    float value = clamp((ev - exposure_grid::min_ev) / exposure_grid::step_ev, 0.0f, exposure_grid::slices - 1.0f);
    uint lo = min(uint(value), exposure_grid::slices - 2u);
    float2 tent = 1.0f - abs(offset);
    float w = tent.x * tent.y;
    accumulate(lo, value, w * (1.0f - (value - lo)));
    accumulate(lo + 1, value, w * (value - lo));
    GroupMemoryBarrierWithGroupSync();

    if (index < exposure_grid::slices)
    {
        // Smooth along the range axis. Give sparse bins a small prior at
        // their own luminance so the filter also handles isolated highlights.
        uint a = max(index, 1u) - 1u;
        uint b = min(index + 1u, exposure_grid::slices - 1u);
        float sum = float(sums[a] + 2u * sums[index] + sums[b]) / value_scale;
        float weight = float(weights[a] + 2u * weights[index] + weights[b]);
        const float prior = 2.0f * weight_scale * 4.0f; // two taps after the 1:2:1 filter
        base_ev[index] = exposure_grid::min_ev + exposure_grid::step_ev * (sum + prior * index) / (weight + prior);
    }
    GroupMemoryBarrierWithGroupSync();

    if (index < exposure_grid::slices)
    {
        // Limit the base gradient to 1.1 EV per input stop. Even at maximum
        // compression (0.85) a brighter input must still give a brighter output.
        float lower = base_ev[index];
        float upper = lower;
        [unroll]
        for (uint j = 0; j < exposure_grid::slices; ++j)
        {
            float span = (float(index) - float(j)) * (1.1f * exposure_grid::step_ev);
            lower = min(lower, base_ev[j] + max(span, 0.0f));
            upper = max(upper, base_ev[j] + min(span, 0.0f));
        }
        tex3d_uav[uint3(tile.xy, index)] = 0.5f * (lower + upper);
    }
}
