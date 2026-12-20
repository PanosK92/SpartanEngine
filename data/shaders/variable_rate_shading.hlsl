/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========
#include "common.hlsl"
//====================

// vulkan fragment shading rate encoding:
// bits 0-1: log2(height) - 0=1x, 1=2x, 2=4x
// bits 2-3: log2(width)  - 0=1x, 1=2x, 2=4x
// common values: 0=1x1, 5=2x2, 10=4x4
static const uint VRS_1X1 = 0;  // full rate
static const uint VRS_2X2 = 5;  // quarter rate
static const uint VRS_4X4 = 10; // sixteenth rate

#ifdef VAPOR_RATE
// Vapor is smooth over two pixels, except where it intersects a silhouette.
// Test each 2x2 footprint against current depth before sharing its shading.
groupshared uint allowed_rate;

[numthreads(8, 8, 1)]
void main_cs(uint3 tile : SV_GroupID, uint3 lane : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    uint2 size = uint2(pass_uint(pass_vapor_rate::tile_width), pass_uint(pass_vapor_rate::tile_height));
    uint2 extent;
    tex_depth.GetDimensions(extent.x, extent.y);
    if (index == 0u)
        allowed_rate = VRS_2X2;
    GroupMemoryBarrierWithGroupSync();

    uint axes = VRS_2X2;
    for (uint y = 2u * lane.y; y < size.y; y += 16u)
    for (uint x = 2u * lane.x; x < size.x; x += 16u)
    {
        uint2 p = tile.xy * size + uint2(x, y);
        if (any(p + 1u >= extent))
        {
            axes = VRS_1X1;
            continue;
        }
        float d0 = tex_depth[p].x;
        float d1 = tex_depth[p + uint2(1, 0)].x;
        float d2 = tex_depth[p + uint2(0, 1)].x;
        float d3 = tex_depth[p + 1u].x;
        float far_z  = linearize_depth(min(min(d0, d1), min(d2, d3)));
        float near_z = linearize_depth(max(max(d0, d1), max(d2, d3)));
        // With the soft depth scale capped at 5, even an intersecting
        // particle can vary by at most 0.025 in its depth fade.
        if (far_z - near_z > 0.005f)
        {
            // On sloping roads the depth often changes in just one direction.
            // Keep full resolution across that slope and along silhouettes.
            float4 z = float4(linearize_depth(d0), linearize_depth(d1), linearize_depth(d2), linearize_depth(d3));
            float dx = max(abs(z.x - z.y), abs(z.z - z.w));
            float dy = max(abs(z.x - z.z), abs(z.y - z.w));
            axes &= min(dx, dy) > 0.005f ? VRS_1X1 : (dx <= dy ? 4u : 1u);
        }
    }
    if (axes != VRS_2X2)
        InterlockedAnd(allowed_rate, axes);
    GroupMemoryBarrierWithGroupSync();
    if (index == 0u)
        tex_uav_uint[tile.xy] = allowed_rate;
}
#else
[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 resolution_out;
    tex_uav_uint.GetDimensions(resolution_out.x, resolution_out.y);
    if (any(thread_id.xy >= resolution_out))
        return;

    // sample from previous frame output to determine shading rate
    float2 uv        = (thread_id.xy + 0.5f) / float2(resolution_out);
    float3 color     = tex.SampleLevel(GET_SAMPLER(sampler_point_clamp_border), uv, 0.0f).rgb;
    float luminance_ = luminance(color);

    // determine shading rate based on luminance
    // bright areas get full rate, dark areas can use reduced rate
    uint shading_rate = VRS_1X1;
    if (luminance_ < 0.01f)
    {
        shading_rate = VRS_4X4; // very dark: use lowest rate
    }
    else if (luminance_ < 0.1f)
    {
        shading_rate = VRS_2X2; // dark: use quarter rate
    }

    tex_uav_uint[thread_id.xy] = shading_rate;
}
#endif
