/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common.hlsl"

// the scene buffers are radiometric, a night sky sits around 1e-4, vendor upscalers keep their colour in low precision
// buffers built for values around 1 and round such a frame into bands, so the frame is brought to display range, where
// 1 is paper white, before the upscaler and back after it, both passes read the same exposure so the round trip cancels

// they also hold only so much contrast within one frame, a lamp at night is tens of thousands of paper whites and the
// asphalt next to it a few thousandths, dlss returns what is that much dimmer as coloured rings and xess clips the lamp,
// so above paper white the frame goes in as a square root, hue kept, the lamp becomes a few hundred, and is squared back
float3 highlights_compress(float3 color)
{
    float peak = max(color.r, max(color.g, color.b));
    return peak > 1.0f ? color * ((2.0f * sqrt(peak) - 1.0f) / peak) : color;
}

float3 highlights_expand(float3 color)
{
    float peak     = max(color.r, max(color.g, color.b));
    float expanded = 0.5f * (peak + 1.0f);
    return peak > 1.0f ? color * (expanded * expanded / peak) : color;
}

// A moving lash can uncover the eye faster than the temporal upscaler
// accumulates coverage. Share the current samples before the in-place write.
// Exchange color only across fiber boundaries, leaving solid locks intact.
groupshared float4 fiber_tile[THREAD_GROUP_COUNT_Y][THREAD_GROUP_COUNT_X];
groupshared float3 fiber_motion[THREAD_GROUP_COUNT_Y][THREAD_GROUP_COUNT_X];

float3 resolve_fiber_coverage(uint2 px, uint2 local, float3 color)
{
    float2 size = get_render_resolution_active();
    bool valid = all(px < uint2(size));
    float4 motion = tex_velocity[min(px, uint2(size) - 1u)];
    float hair = valid ? 0.0f : -1.0f;
    if (valid && motion.w < 0.0f)
    {
        uint index = gbuffer_unpack_material_index(tex_normal[px], tex_material[px]);
        hair = material_parameters[index].is_hair() ? 1.0f : 0.0f;
    }
    float3 reprojection = float3(motion.xy * (0.5f * size), abs(motion.w));
    fiber_tile[local.y][local.x] = float4(color, hair);
    fiber_motion[local.y][local.x] = reprojection;
    GroupMemoryBarrierWithGroupSync();

    if (!valid)
        return color;

    float3 result = color;
    static const int2 offsets[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        int2 tap = clamp(int2(local) + offsets[i], 0, int2(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y) - 1);
        float4 neighbor = fiber_tile[tap.y][tap.x];
        if (neighbor.a >= 0.0f && neighbor.a != hair)
        {
            // A brow moving with skin retains history. A lash moving over
            // the iris or a silhouette crossing sky needs current coverage.
            float3 other = fiber_motion[tap.y][tap.x];
            float gap = abs(other.z - reprojection.z) / max(max(other.z, reprojection.z), 1e-4f);
            float slip = length(other.xy - reprojection.xy);
            float weight = max(0.13f * smoothstep(0.025f, 0.18f, gap),
                               0.18f * smoothstep(0.35f, 1.8f, slip));
            result += (neighbor.rgb - color) * weight;
        }
    }
    return result;
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID)
{
    float scale  = max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-6f);
    // Partial tiles still participate in the group barrier.
    uint2 dimensions;
    tex_uav.GetDimensions(dimensions.x, dimensions.y);
    bool inside = all(thread_id.xy < dimensions);
    float4 color = inside ? tex_uav[thread_id.xy] : 0.0f;

    if (pass_bool(pass_upscaler_exposure::inverse))
    {
        color.rgb = highlights_expand(color.rgb) / scale;
    }
    else
    {
        // the half float tops out at 65504, the compressed lamp stays well under it
        color.rgb = highlights_compress(min(color.rgb * scale, FLT_MAX_16U));
        color.rgb = resolve_fiber_coverage(thread_id.xy, local.xy, color.rgb);
    }

    if (inside)
        tex_uav[thread_id.xy] = color;
}
