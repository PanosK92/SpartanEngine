/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_SHADOW_CULL
#include "common_vertex_processing.hlsl"
#include "common_culling.hlsl"
#include "virtual_shadow.hlsl"

// Table: physical slot + 1, cached caster signature, current signature, request / dirty slot + 1.
// Slots: signed world page coordinates, level, redraw bit. Unreferenced pages can be reused immediately.
#if defined(VSM_MARK) || defined(VSM_CULL)
// WGSL atomics require individual scalar members. Keep the same 16-byte entry as the other passes.
struct VsmEntry
{
    uint slot;
    uint cached_signature;
    uint signature;
    uint request;
};
RWStructuredBuffer<VsmEntry> vsm_table : register(u86);
#else
RWStructuredBuffer<uint4> vsm_table   : register(u86);
#endif
RWStructuredBuffer<uint4> vsm_slots   : register(u87);
RWStructuredBuffer<uint4> vsm_visible : register(u89);
RWStructuredBuffer<uint>  vsm_offsets : register(u90);

#if defined(VSM_RESET)

[numthreads(64, 1, 1)]
void main_cs(uint index : SV_DispatchThreadID)
{
    if (index < vsm_table_count)
    {
        uint2 cached = pass_bool(pass_virtual_shadow::reset) ? 0u : vsm_table[index].xy;
        vsm_table[index] = uint4(cached, 0u, 0u);
    }
    if (index <= pass_uint(pass_virtual_shadow::caster_count))
        shadow_counts[index] = 0u;
    if (index < vsm_pool_count)
        vsm_slots[index].w = 0u;
}

#elif defined(VSM_MARK)

[numthreads(8, 8, 1)]
void main_cs(uint2 pixel : SV_DispatchThreadID)
{
    if (any(pixel >= uint2(get_render_resolution_active())))
        return;
    if (get_depth(pixel) == 0.0f)
        return;

    float3 world = get_position(pixel);
    uint level = vsm_level(world);
    if (level >= vsm_levels)
        return;

    float2 xy = vsm_project(world, pass_uint(pass_virtual_shadow::light_index)).xy;
    uint address = vsm_address(int2(floor(xy / vsm_page_size(level))), level);
#if !defined(API_WEBGPU)
    if (WaveActiveAllEqual(address) && !WaveIsFirstLane())
        return;
#endif
    InterlockedOr(vsm_table[address].request, 1u);
}

#elif defined(VSM_ALLOCATE)

// A single group owns the pool. Admit near levels first, reserve hits, then give the remaining
// slots to misses. A full pool leaves the other entries unmapped for the cascade fallback.
groupshared uint requests[vsm_pool_count];
groupshared uint occupied[vsm_pool_count];
groupshared uint free_slots[vsm_pool_count];
groupshared uint request_count;
groupshared uint free_count;
groupshared uint next_free;

[numthreads(256, 1, 1)]
void main_cs(uint lane : SV_GroupIndex)
{
    if (lane == 0u)
    {
        request_count = 0u;
        free_count = 0u;
        next_free = 0u;
    }
    for (uint i = lane; i < vsm_pool_count; i += 256u)
        occupied[i] = 0u;
    GroupMemoryBarrierWithGroupSync();

    // All lanes must execute the same number of barriers, including after translation to WGSL.
    for (uint base = 0u; base < vsm_table_count; base += 256u)
    {
        uint address = base + lane;
        uint4 entry = vsm_table[address];
        uint id = vsm_pool_count;
        if (entry.w != 0u)
            InterlockedAdd(request_count, 1u, id);
        if (id < vsm_pool_count)
        {
            requests[id] = address;
            if (entry.x != 0u)
                occupied[entry.x - 1u] = 1u;
        }
        else
        {
            vsm_table[address] = 0u;
        }
        GroupMemoryBarrierWithGroupSync();
    }

    for (uint slot = lane; slot < vsm_pool_count; slot += 256u)
    {
        if (occupied[slot] == 0u)
        {
            uint id;
            InterlockedAdd(free_count, 1u, id);
            free_slots[id] = slot;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    float2 camera = vsm_project(buffer_frame.camera_position, pass_uint(pass_virtual_shadow::light_index)).xy;
    for (uint i = lane; i < min(request_count, vsm_pool_count); i += 256u)
    {
        uint address = requests[i];
        uint4 entry = vsm_table[address];
        uint level = address / (vsm_grid * vsm_grid);
        int2 cell = int2(address % vsm_grid, (address / vsm_grid) % vsm_grid);
        int2 first = int2(floor(camera / vsm_page_size(level))) - int(vsm_grid / 2u);
        int2 page = first + ((cell - first) & int(vsm_grid - 1u));

        uint slot = entry.x - 1u;
        bool dirty = entry.y != entry.z;
        if (entry.x == 0u)
        {
            uint id;
            InterlockedAdd(next_free, 1u, id);
            slot = free_slots[id];
            dirty = true;
        }
        else
        {
            dirty = dirty || any(vsm_slots[slot].xy != asuint(page));
        }
        vsm_slots[slot] = uint4(asuint(page), level, dirty ? 1u : 0u);
        vsm_table[address] = uint4(slot + 1u, entry.z, 0u, dirty ? slot + 1u : 0u);
    }
}

#elif defined(VSM_ARGS)

[numthreads(64, 1, 1)]
void main_cs(uint index : SV_DispatchThreadID)
{
    uint count = pass_uint(pass_virtual_shadow::caster_count);
    if (index >= count)
        return;

    uint capacity = pass_uint(pass_virtual_shadow::capacity);
    uint instances = shadow_counts[index];
    uint base = 0u;
    if (instances != 0u)
        InterlockedAdd(shadow_counts[count], instances, base);

    ShadowCaster caster = shadow_casters[index];
    IndirectDrawArgs args;
    args.index_count = caster.index_count_directional;
    args.instance_count = min(instances, capacity - min(base, capacity));
    args.first_index = caster.first_index_directional;
    args.vertex_offset = caster.vertex_offset_directional;
#if defined(API_D3D12) || defined(API_WEBGPU)
    args.first_instance = 0u;
#else
    args.first_instance = base;
#endif
    shadow_args[index] = args;
    vsm_offsets[index] = base;
    shadow_counts[index] = base;
}

#elif defined(VSM_CULL)

// Recompute the unordered set of overlapping casters each frame. Removed casters change their
// old pages as well. Count and emit use the same bounds and the same immutable dirty-slot list.
[numthreads(shadow_cull_group_size, 1, 1)]
void main_cs(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint task_index = group.x + group.y * INSTANCE_CULL_DISPATCH_WIDTH;
    if (task_index >= pass_uint(pass_virtual_shadow::task_count))
        return;

    uint2 task = shadow_tasks[task_index];
    ShadowCaster caster = shadow_casters[task.x];
    // A floor can cover every page. Share its projected bounds across the group instead of
    // making one lane walk thousands of cells while the rest of the group sits idle.
    bool single = caster.instance_count == 1u;
    uint instance = task.y + (single ? 0u : lane);
    if (instance >= caster.instance_count)
        return;

    float3 center = (caster.bounds_min + caster.bounds_max) * 0.5f;
    float3 extent = (caster.bounds_max - caster.bounds_min) * 0.5f;
    float3 pivot = draw_data[caster.draw_data_index].transform[3].xyz;
    if ((caster.flags & shadow_caster_flag_world_bounds) == 0u)
    {
        float4x4 world = mul(pull_instance_transform(caster.instance_offset, instance), draw_data[caster.draw_data_index].transform);
        center = mul(float4(center, 1.0f), world).xyz;
        extent = mul(extent, abs((float3x3)world));
        pivot = world[3].xyz;
    }
    if ((caster.flags & shadow_caster_flag_wind) != 0u)
        extent += tree_wind_cull_padding(center, length(extent), pivot);
    float3 camera = buffer_frame.camera_position;
    if (caster.max_shadow_distance > 0.0f && length(center - camera) - length(extent) > caster.max_shadow_distance)
        return;

    uint light_index = pass_uint(pass_virtual_shadow::light_index);
    float3 right = light_parameters[light_index].direction_right;
    float3 down = cross(right, light_parameters[light_index].direction);
    float2 xy = vsm_project(center, light_index).xy;
    float2 half_size = float2(dot(abs(right), extent), dot(abs(down), extent));
    float2 eye = vsm_project(camera, light_index).xy;
    uint phase = pass_uint(pass_virtual_shadow::phase);
    uint signature = pcg_hash(caster.shadow_revision ^ pcg_hash(caster.instance_offset + instance));
    uint count = 0u;

    for (uint level = 0u; level < vsm_levels; ++level)
    {
        float size = vsm_page_size(level);
        float2 bounds = half_size + size * (float(vsm_border) / vsm_page_texels);
        int2 origin = int2(floor(eye / size));
        int2 first = max(origin - 12, int2(floor((xy - bounds) / size)));
        int2 last = min(origin + 12, int2(floor((xy + bounds) / size)));
        if (any(first > last))
            continue;

        uint2 span = uint2(last - first + 1);
        for (uint i = single ? lane : 0u; i < span.x * span.y; i += single ? shadow_cull_group_size : 1u)
        {
            uint address = vsm_address(first + int2(i % span.x, i / span.x), level);
            uint slot = vsm_table[address].request;
            if (slot == 0u)
                continue;
            if (phase == 0u)
            {
                InterlockedAdd(vsm_table[address].signature, signature);
            }
            else if (phase == 1u)
            {
                ++count;
            }
            else
            {
                uint index;
                InterlockedAdd(shadow_counts[task.x], 1u, index);
                if (index < pass_uint(pass_virtual_shadow::capacity))
                    vsm_visible[index] = uint4(caster.draw_data_index, caster.instance_offset + instance, slot - 1u, 0u);
                else
                    InterlockedAnd(vsm_table[address].slot, 0u);
            }
        }
    }
    if (phase == 1u && count != 0u)
        InterlockedAdd(shadow_counts[task.x], count);
}
#endif
