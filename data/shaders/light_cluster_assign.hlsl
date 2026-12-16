/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// dispatched as one thread group per cluster, sv_groupid is the 3d cluster id
// A pair of visibility masks produces sorted, compact indices for 64 consecutive lights.

#define LIGHT_CLUSTER_WRITE
#include "common.hlsl"
#include "light_cluster.hlsl"

groupshared uint   gs_visible[CLUSTER_LIGHT_CAPACITY / 32u];
groupshared uint   gs_count;
groupshared float3 gs_aabb_min;
groupshared float3 gs_aabb_max;

// tests a light against a cluster aabb in view space
// point and area use a sphere overlap, spot uses a real cone overlap so the cone does not leak sideways
bool light_intersects_cluster(LightParameters light, float3 aabb_min, float3 aabb_max)
{
    bool is_spot = (light.flags & uint(1U << 2)) != 0;
    bool is_area = (light.flags & uint(1U << 6)) != 0;

    if (is_spot)
    {
        float angle    = max(light.angle, 1e-3f);
        // an ies tile is the square frustum around the cone, its corners reach sqrt(2) further in tangent space
        if (light_ies_slot(light.flags) != 0u)
        {
            angle = min(atan(1.41421356f * tan(angle)), 1.5697963f);
        }
        float cos_half = cos(angle);
        float sin_half = sin(angle);

        float3 apex_view = world_to_view(light.position, true);
        // normalize after the view transform in case it carries non uniform scale
        float3 dir_view  = normalize(world_to_view(light.direction, false));

        return cone_intersects_aabb(apex_view, dir_view, light.range, cos_half, sin_half, aabb_min, aabb_max);
    }

    float3 center_ws = light.position;
    float  radius    = light.range;

    if (is_area)
    {
        // The area light only emits in front of its plane. Reject a cluster
        // only if even its furthest corner in that direction is behind it.
        float3 normal = world_to_view(light.direction, false);
        float3 support = lerp(aabb_min, aabb_max, step(0.0f, normal));
        if (dot(normal, support - world_to_view(center_ws, true)) < -0.001f)
            return false;

        // wrap the rectangle with a sphere that also covers the range falloff
        float half_diag = 0.5f * sqrt(light.area_width * light.area_width + light.area_height * light.area_height);
        radius          = light.range + half_diag;
    }

    float3 center_view = world_to_view(center_ws, true);
    return sphere_intersects_aabb(center_view, radius, aabb_min, aabb_max);
}

[numthreads(64, 1, 1)]
void main_cs(uint3 cluster_id : SV_GroupID, uint thread_index : SV_GroupIndex)
{
    if (thread_index == 0u)
    {
        cluster_view_space_aabb(cluster_id, gs_aabb_min, gs_aabb_max);
        gs_count = 0u;
    }

    uint light_count = buffer_frame.cluster_light_count;
    // Slot zero is the sun. Clear only the pairs of words needed by this frame.
    uint batches = (max(light_count, 1u) - 1u + 63u) / 64u;
    for (uint w = thread_index; w < batches * 2u; w += 64u)
        gs_visible[w] = 0u;
    GroupMemoryBarrierWithGroupSync();

    uint word = thread_index >> 5u;
    uint bit = 1u << (thread_index & 31u);
    [loop] for (uint index = thread_index + 1u; index < light_count; index += 64u)
    {
        LightParameters light = light_parameters[index];
        // Ignore extra directional lights and distant flare-only emitters.
        if ((light.flags & ((1u << 0) | (1u << 7))) != 0u || light.intensity <= 0.0f)
            continue;
        if (!light_intersects_cluster(light, gs_aabb_min, gs_aabb_max))
            continue;

        // Preserve atomic admission order when overflow is possible. With fewer
        // candidates, all survivors fit and the masks already encode their count.
        if (light_count > CLUSTER_MAX_LIGHTS + 1u)
        {
            uint slot;
            InterlockedAdd(gs_count, 1u, slot);
            if (slot >= CLUSTER_MAX_LIGHTS)
                continue;
        }
        InterlockedOr(gs_visible[(index - 1u) >> 5u], bit);
    }
    GroupMemoryBarrierWithGroupSync();

    uint flat_id = cluster_flat(cluster_id);
    uint base_index = flat_id * CLUSTER_MAX_LIGHTS;
    uint count = 0u;
    [loop] for (uint batch = 0u; batch < batches; ++batch)
    {
        // A lane's rank is the number of surviving lower IDs. No sorting network.
        uint lo = gs_visible[2u * batch];
        uint hi = gs_visible[2u * batch + 1u];
        uint mask = word == 0u ? lo : hi;
        uint lo_count = countbits(lo);
        if (mask & bit)
        {
            uint slot = count + (word == 0u ? 0u : lo_count) + countbits(mask & (bit - 1u));
            cluster_light_indices[base_index + slot] = 1u + 64u * batch + thread_index;
        }
        count += lo_count + countbits(hi);
    }

    if (thread_index == 0u)
    {
        if (gs_count > CLUSTER_MAX_LIGHTS)
            InterlockedAdd(cluster_stats[0], 1u);
        cluster_light_grid[flat_id] = uint2(base_index, count);
    }
}
