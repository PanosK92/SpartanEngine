/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common_resources.hlsl"

// Single-mip fallback for large images, the odd-sized tail of a depth pyramid and the closest depth
// pyramid the reflections march. At half resolution, footprint i always starts at 2*i. A conservative
// bound must also cover the third texel on each odd axis, including overlapping edges.
float4 downsample_bound(float4 a, float4 b)
{
    return pass_bool(pass_downsample::maximum) ? max(a, b) : min(a, b);
}

float4 downsample_conservative(uint2 first, uint2 last, uint2 size, float4 result)
{
    bool extra_x = size.x > 1 && (size.x & 1u) != 0;
    bool extra_y = size.y > 1 && (size.y & 1u) != 0;
    if (extra_x)
    {
        result = downsample_bound(result, tex.Load(int3(first.x + 2, first.y, 0)));
        result = downsample_bound(result, tex.Load(int3(first.x + 2, last.y, 0)));
    }
    if (extra_y)
    {
        result = downsample_bound(result, tex.Load(int3(first.x, first.y + 2, 0)));
        result = downsample_bound(result, tex.Load(int3(last.x, first.y + 2, 0)));
    }
    if (extra_x && extra_y)
        result = downsample_bound(result, tex.Load(int3(first + 2, 0)));
    return result;
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 size;
    tex.GetDimensions(size.x, size.y);
    uint2 pixel = thread_id.xy;
    if (any(pixel >= max(size / 2u, 1u)))
        return;

    uint2 first = pixel * 2;
    uint2 last = min(first + 1, size - 1);
    float4 a = tex.Load(int3(first, 0));
    float4 b = tex.Load(int3(last.x, first.y, 0));
    float4 c = tex.Load(int3(first.x, last.y, 0));
    float4 d = tex.Load(int3(last, 0));
    [branch]
    if (pass_bool(pass_downsample::minimum) || pass_bool(pass_downsample::maximum))
        tex_uav[pixel] = downsample_conservative(first, last, size, downsample_bound(downsample_bound(a, b), downsample_bound(c, d)));
    else
        tex_uav[pixel] = (a + b + c + d) * 0.25f;
}
