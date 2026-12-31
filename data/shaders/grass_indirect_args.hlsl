/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_GRASS_MESH
//= INCLUDES =========
#include "common.hlsl"
#include "grass_mesh_layout.hlsl"
//====================

// gpu procedural grass indirect args builder
//
// reads the per-lod atomic counters bumped by grass_populate.hlsl and clamps them into the
// instance_count field of the per-lod IndirectDrawArgs entries. the other fields (index_count,
// first_index, vertex_offset, first_instance) were baked once on the cpu in EnableGpuScatter
// from the grass mesh's per-lod offsets in the global geometry buffer.
//
// the args buffer holds one entry per scatter slot per lod laid out slot major, the raster draw calls
// offset into it by (slot * lod_count + lod) * sizeof(IndirectDrawArgs) to fetch theirs. this runs once
// per slot, the cpu pushes the caps of that slot and the index of its first entry.
//
// push constant layout (PassBufferData.values):
//   values[0].xyz = per-lod max_instances cap, one float per lod (must match the populate shader's
//                   per-lod cap that the cpu pushed into values[0].w of grass_populate.hlsl)
//   values[0].w   = lod_count
//   draw_index    = the first args entry of this slot

// the mesh draw of a section, enough groups to cover its blades, on a 2d grid once they pass MESH_GRID_WIDTH
void write_mesh_args(uint section, uint blade_count)
{
    uint blades_per_group = grass_mesh_blades_per_group(grass_mesh_geometry[section]);
    uint group_count      = (blade_count + blades_per_group - 1u) / blades_per_group;
    grass_mesh_args[section] = uint4(
        min(group_count, MESH_GRID_WIDTH),
        (group_count + MESH_GRID_WIDTH - 1u) / MESH_GRID_WIDTH,
        1u,
        blade_count
    );
}

[numthreads(8, 1, 1)]
void main_cs(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    uint lod_count = pass_uint(pass_grass_indirect_args::lod_count);
    uint slot_base = buffer_pass.draw_index;

    uint lod = dispatch_thread_id.x;
    if (lod >= lod_count)
        return;

    // pull the matching per-lod cap, the populate dispatch may have raced past it
    uint max_instances_per_lod = pass_uint(pass_grass_indirect_args::lod_caps + lod);

    // clamp the atomic counter so the raster never tries to draw more instances than the range can hold
    uint entry          = slot_base + lod;
    uint count = min(grass_count[entry], max_instances_per_lod);
    if (pass_bool(pass_grass_indirect_args::cluster_pass))
    {
        uint first = pass_uint(pass_grass_indirect_args::cluster_offsets + lod);
        uint ranges = pass_uint(pass_grass_indirect_args::cluster_counts + lod);
        for (uint i = 0; i < ranges; ++i)
            grass_indirect_args[first + i].instance_count = count;
        return;
    }
    grass_indirect_args[entry].instance_count = count;
    write_mesh_args(entry, count);

    // the blade state dispatch, the draw lists of the grass slot follow each other in the state buffer by this frame's
    // counts, the other slots start past its end and have none, see grass_blade_state.hlsl
    uint state_first = GRASS_BLADE_STATE_CAPACITY;
    if (slot_base == 0u)
    {
        state_first = 0u;
        for (uint lod_before = 0; lod_before < lod; lod_before++)
        {
            state_first += min(grass_count[slot_base + lod_before], pass_uint(pass_grass_indirect_args::lod_caps + lod_before));
        }
    }
    uint state_blades = min(count, GRASS_BLADE_STATE_CAPACITY - min(state_first, GRASS_BLADE_STATE_CAPACITY));
    grass_prepare_args[entry] = uint4((state_blades * 2u + 63u) / 64u, 1u, 1u, state_first);
}
