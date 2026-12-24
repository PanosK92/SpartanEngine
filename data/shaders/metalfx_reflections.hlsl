/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common.hlsl"

// The denoiser sees a composed frame, so fill only untraced checkerboard pixels
// before composition. The four axial neighbors were all traced this frame.
[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 pixel = thread_id.xy;
    uint2 size;
    tex.GetDimensions(size.x, size.y);
    int2 active = max(int2(floor(size * buffer_frame.resolution_scale)), 1);
    if (any(int2(pixel) >= active))
        return;

    uint2 packed = uint2(pixel.x / 2, pixel.y);
    if (reflections_checkerboard_pixel(packed).x == pixel.x)
    {
        tex_uav[pixel] = tex[packed];
        return;
    }

    float2 uv = (float2(pixel) + 0.5f) / size;
    float depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
    if (depth <= 0.0f)
    {
        tex_uav[pixel] = 0.0f;
        return;
    }

    float z = linearize_depth(depth);
    float3 n = get_normal(uv);
    float4 sum = 0.0f;
    float weights = 0.0f;
    const int2 offsets[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        int2 p = int2(pixel) + offsets[i];
        if (any(p < 0) || any(p >= active))
            continue;

        float2 tap = (float2(p) + 0.5f) / size;
        float d = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), tap, 0).r;
        float weight = saturate(1.0f - abs(linearize_depth(d) - z) / (0.03f * z + 0.01f));
        weight *= smoothstep(0.8f, 1.0f, dot(n, get_normal(tap)));
        float4 sample_value = tex[int2(p.x / 2, p.y)];
        sample_value.a = abs(sample_value.a);
        sum += weight * sample_value;
        weights += weight;
    }
    tex_uav[pixel] = sum / max(weights, 1e-6f);
}
