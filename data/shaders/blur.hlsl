/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========
#include "common_resources.hlsl"
//====================

#ifndef BLUR_LENS
float compute_gaussian_weight(int sample_distance, const float sigma2)
{
    float g = 1.0f / sqrt(6.28318530f * sigma2);
    return (g * exp(-(sample_distance * sample_distance) / (2.0f * sigma2)));
}

// A linear fetch at the weighted centroid integrates two adjacent Gaussian taps.
static const uint max_pairs = 64u;
groupshared float2 gs_pairs[max_pairs];

float3 gaussian_blur(const uint2 pos, float2 resolution_in, float2 resolution_out, const float2 uv, const float radius, const float sigma2, const float2 direction)
{
    const float2 texel_size      = 1.0f / resolution_in;
    const float2 direction_texel = direction * texel_size;

    float3 color  = 0.0f;
    float weights = 0.0f;
    const uint pairs = uint(max(1, int(ceil(radius)))) + 1u;
    if (radius > 0.0f && pairs <= max_pairs)
    {
        float2 source_size = direction.y != 0.0f ? resolution_out : resolution_in;
        for (uint pair = 0u; pair < pairs; ++pair)
        {
            float2 tap = gs_pairs[pair];
            float2 pixel = clamp(float2(pos) + direction * tap.x, 0.0f, resolution_in - 1.0f);
            color += tex.SampleLevel(samplers[sampler_bilinear_clamp], (pixel + 0.5f) / source_size, 0).rgb * tap.y;
            weights += tap.y;
        }
        return color / weights;
    }

    for (int i = -radius; i < radius; i++)
    {
        float2 sample_uv = uv + (i * direction_texel);

        float weight = compute_gaussian_weight(i, sigma2);
        // during the vertical pass, the input texture is secondary scratch texture which belongs to the blur pass
        // it's at least as big as the original input texture (to be blurred), so we have to adapt the sample uv
        // clamp to the populated region, not the larger scratch texture's edge
        float2 sample_pos = clamp(floor(sample_uv * resolution_in), 0.0f, resolution_in - 1.0f);
        sample_uv  = lerp(sample_uv, (sample_pos + 0.5f) / resolution_out, direction.y != 0.0f);
        color     += tex.SampleLevel(samplers[sampler_bilinear_clamp], sample_uv, 0).rgb * weight;
        weights   += weight;
    }

    return color / (weights + 1e-8f);
}

// antialiased downsample for frosted glass backdrops: four bilinear taps average an entire 4x4 block for a 4x shrink,
// and a five-tap kawase tent pre-filters a 2x step so the blurred backdrop never shimmers or shows blocks
void downsample_backdrop(uint3 thread_id)
{
    float2 resolution_out;
    tex_uav.GetDimensions(resolution_out.x, resolution_out.y);
    if (any(thread_id.xy >= uint2(resolution_out)))
        return;

    float2 resolution_in;
    tex.GetDimensions(resolution_in.x, resolution_in.y);

    const float2 uv    = (float2(thread_id.xy) + 0.5f) / resolution_out;
    const float2 texel = 1.0f / resolution_in;
    const float  scale = resolution_in.x / resolution_out.x;

    float3 corners = tex.SampleLevel(samplers[sampler_bilinear_clamp], uv + float2(-texel.x, -texel.y), 0).rgb
                   + tex.SampleLevel(samplers[sampler_bilinear_clamp], uv + float2( texel.x, -texel.y), 0).rgb
                   + tex.SampleLevel(samplers[sampler_bilinear_clamp], uv + float2(-texel.x,  texel.y), 0).rgb
                   + tex.SampleLevel(samplers[sampler_bilinear_clamp], uv + float2( texel.x,  texel.y), 0).rgb;

    float3 color;
    [branch]
    if (scale > 2.5f)
    {
        color = corners * 0.25f;
    }
    else
    {
        float3 center = tex.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0).rgb;
        color = center * 0.5f + corners * 0.125f;
    }

    tex_uav[thread_id.xy] = float4(color, 1.0f);
}

// copies a blurred low resolution backdrop into a rectangle of the target, the frosted glass behind overlay panels
void composite_backdrop(uint3 thread_id)
{
    const float2 rect_min = float2(pass_float(pass_blur::rect_x0), pass_float(pass_blur::rect_y0));
    const float2 rect_max = float2(pass_float(pass_blur::rect_x1), pass_float(pass_blur::rect_y1));

    float2 resolution_out;
    tex_uav.GetDimensions(resolution_out.x, resolution_out.y);

    const uint2 pos = uint2(rect_min) + thread_id.xy;
    if (any(float2(pos) >= rect_max) || any(float2(pos) >= resolution_out))
        return;

    const float2 uv       = (pos + 0.5f) / resolution_out;
    const float3 backdrop = tex.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0).rgb;
    tex_uav[pos]          = float4(backdrop, tex_uav[pos].a);
}

// Dispatch dimensions are rounded up to whole thread groups.
[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const uint phase = pass_uint(pass_blur::phase);
    if (phase == pass_blur::downsample)
    {
        downsample_backdrop(thread_id);
        return;
    }
    if (phase == pass_blur::composite)
    {
        composite_backdrop(thread_id);
        return;
    }

    const bool vertical = pass_bool(pass_blur::vertical);
    const float2 direction = vertical ? float2(0.0f, 1.0f) : float2(1.0f, 0.0f);

    float2 resolution_in;
    tex.GetDimensions(resolution_in.x, resolution_in.y);
    float2 resolution_out;
    tex_uav.GetDimensions(resolution_out.x, resolution_out.y);

    if (vertical)
    {
        float2 temp    = resolution_in;
        resolution_in  = resolution_out;
        resolution_out = temp;
    }
    const float radius = pass_float(pass_blur::radius);
    const float sigma  = radius / 3.0f;
    const int  extent = max(1, int(ceil(radius)));
    const uint pairs  = uint(extent) + 1u;
    if (radius > 0.0f && pairs <= max_pairs)
    {
        if (lane < pairs)
        {
            int offset = -extent + int(lane) * 2;
            float w0   = exp(-float(offset * offset) / (2.0f * sigma * sigma));
            float w1   = (offset + 1 <= extent) ? exp(-float((offset + 1) * (offset + 1)) / (2.0f * sigma * sigma)) : 0.0f;
            gs_pairs[lane] = float2(float(offset) + w1 / (w0 + w1), w0 + w1);
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (any(thread_id.xy >= resolution_in))
        return;

    const float2 uv = (thread_id.xy + 0.5f) / resolution_in;
    // Only the vertical pass writes back to the original image. Scratch alpha is never sampled.
    float alpha = 1.0f;
    [branch]
    if (vertical)
        alpha = tex_uav[thread_id.xy].a;
    float3 color = gaussian_blur(thread_id.xy, resolution_in, resolution_out, uv, radius, sigma * sigma, direction);
    tex_uav[thread_id.xy] = float4(color, alpha);
}
#else
// Keep the large lens halo out of the threadgroup allocation for ordinary blur.
// Preserve the exact point-sampled Gaussian on the premultiplied lens layer.
// A row (or column) of eight outputs shares its halo and all Gaussian weights.
static const int lens_max_reach = 48;
groupshared float4 lens_texels[8 * (8 + 2 * lens_max_reach)];
groupshared float lens_weights[lens_max_reach + 1];

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    const uint2 pixel = thread_id.xy;
    const bool vertical = pass_bool(pass_blur::vertical);
    int2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    float sigma = max(buffer_frame.lens_rain.y * resolution.y * 0.25f, 0.5f);
    int reach = min(int(ceil(sigma * 2.5f)), lens_max_reach);
    if (lane <= uint(reach))
        lens_weights[lane] = exp(-0.5f * float(lane * lane) / (sigma * sigma));

    int2 local = int2(pixel & 7u);
    int2 origin = int2(pixel) - local;
    for (int i = int(lane); i < 8 * (8 + 2 * reach); i += 64)
    {
        int2 offset = int2(i % 8, i / 8 - reach);
        int2 at = clamp(origin + (vertical ? offset : offset.yx), 0, resolution - 1);
        lens_texels[i] = tex.Load(int3(at, 0));
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(int2(pixel) >= resolution))
        return;

    int center = (vertical ? local.y * 8 + local.x : local.x * 8 + local.y) + reach * 8;
    float4 sum = 0.0f;
    float weights = 0.0f;
    [loop]
    for (int tap = -reach; tap <= reach; ++tap)
    {
        float weight = lens_weights[abs(tap)];
        sum += lens_texels[center + tap * 8] * weight;
        weights += weight;
    }
    tex_uav[pixel] = sum / weights;
}
#endif
