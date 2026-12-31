/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_RESTIR
#include "common.hlsl"
#include "restir_reservoir.hlsl"

// Section 6.2.2: compact pixel-neighbor replay work before tracing it. The
// local queue bounds storage and avoids a global counter/indirect-dispatch sync.
// Every queued pair has one lane; reconnectable pairs never enter this loop.
groupshared uint replay_count;
groupshared uint3 replay_pairs[THREAD_GROUP_COUNT * RESTIR_PAIRING_COUNT];

void store_pair_shift(uint2 pixel, uint table, float4 value)
{
    if (table == 0u) tex_uav[pixel] = value;
    else if (table == 1u) tex_uav2[pixel] = value;
    else tex_uav3[pixel] = value;
}

Reservoir load_pair_reservoir(uint2 pixel)
{
    uint width, height;
    tex_reservoir_prev0.GetDimensions(width, height);
    float2 uv = restir_primary_uv(pixel, uint2(width, height));
    return unpack_reservoir(tex_reservoir_prev0[pixel], tex_reservoir_prev1[pixel],
        tex_reservoir_prev2[pixel], tex_reservoir_prev3[pixel],
        restir_primary_surface(uv), restir_primary_material(uv));
}

float4 evaluate_pair_shift(uint2 pixel, uint table, Reservoir center, float2 resolution)
{
    int2 partner = restir_pairing_partner(pixel, table);
    float2 uv = restir_primary_uv(pixel, uint2(resolution));
    float3 position = restir_primary_position(uv);
    float2 partner_uv = restir_primary_uv(uint2(partner), uint2(resolution));
    float3 partner_position = restir_primary_position(partner_uv);
    restir_load_primary_material(partner_uv);
    float4 material = get_material(partner_uv);
    float3 normal = get_normal(partner_uv);
    float3 geometric_normal = get_geometric_normal(partner_uv);
    ShiftResult shift = try_reconnection_shift(center.sample, position, partner_position, normal,
        normalize(get_camera_position() - partner_position),
        saturate(tex_albedo.SampleLevel(GET_SAMPLER(sampler_point_clamp), partner_uv, 0).rgb),
        max(material.r, 0.04f), material.g, normalize(get_camera_position() - position), geometric_normal);
    if (!shift.ok || shift.jacobian <= 0.0f)
        return 0.0f;
    shift.f_dst *= trace_shift_transmittance(shift.sample, partner_position, geometric_normal);
    if (!any(shift.f_dst > 0.0f))
        return 0.0f;
    return float4(shift.f_dst, shift.jacobian);
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 dispatch_id : SV_DispatchThreadID, uint group_index : SV_GroupIndex)
{
    if (group_index == 0u)
        replay_count = 0u;
    GroupMemoryBarrierWithGroupSync();

    uint2 pixel = dispatch_id.xy;
    uint2 size;
    tex_uav.GetDimensions(size.x, size.y);
    float2 resolution = float2(size);
    uint direct_mask = 0u;
    if (all(pixel < size))
    {
        tex_uav[pixel] = 0.0f;
        tex_uav2[pixel] = 0.0f;
        tex_uav3[pixel] = 0.0f;
        float2 uv = restir_primary_uv(pixel, uint2(resolution));
        float depth = all(pixel < uint2(resolution * get_render_uv_scale()))
            ? tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r : 0.0f;
        // Classify from just the packed path and weights. Reconstructing
        // the endpoint here would duplicate the work of each replay lane.
        if (depth > 0.0f)
        {
            float4 info = tex_reservoir_prev3[pixel];
            if (info.w > 0.0f && tex_reservoir_prev2[pixel].w > 0.0f)
            {
                PathSample path = (PathSample)0;
                unpack_path_info(asuint(info.y), path);
                bool needs_replay = path.rc_length > 2u ||
                    (!has_reconnection(path) && (!is_sky_sample(path) || !is_nee_sample(path)));
                for (uint t = 0u; t < RESTIR_PAIRING_COUNT; ++t)
                {
                    int2 partner = restir_pairing_partner(pixel, t);
                    if (!is_neighbor_gbuffer_compatible(pixel, partner, resolution))
                        continue;
                    if (needs_replay)
                    {
                        uint slot;
                        InterlockedAdd(replay_count, 1u, slot);
                        replay_pairs[slot] = uint3(pixel, t);
                    }
                    else
                        direct_mask |= 1u << t;
                }
            }
        }
    }
    // Order the UAV clears before another lane writes a queued pair's result.
    AllMemoryBarrierWithGroupSync();

    // First service all direct neighbors of this pixel with a single unpack.
    // Subsequent iterations service one compacted pair per lane, sharing the
    // same compiled shift code without keeping a reservoir across the barrier.
    [loop]
    for (uint i = group_index; i < THREAD_GROUP_COUNT + replay_count; i += THREAD_GROUP_COUNT)
    {
        uint2 source = pixel;
        uint mask = direct_mask;
        if (i >= THREAD_GROUP_COUNT)
        {
            uint3 pair = replay_pairs[i - THREAD_GROUP_COUNT];
            source = pair.xy;
            mask = 1u << pair.z;
        }
        if (mask == 0u)
            continue;

        Reservoir center = load_pair_reservoir(source);
        if (!is_reservoir_valid(center))
            continue;

        [loop]
        while (mask != 0u)
        {
            uint table = firstbitlow(mask);
            store_pair_shift(source, table, evaluate_pair_shift(source, table, center, resolution));
            mask &= mask - 1u;
        }
    }
}
