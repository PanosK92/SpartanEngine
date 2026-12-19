/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common_resources.hlsl"

// One thread prepares the indirect arguments between culls. The second cull appends
// to the first list, so the previous total becomes the start of the late draw.
uint appended(uint total, uint base)
{
    return max(total, base) - base;
}

void write_grid(uint slot, uint groups)
{
    triangle_dispatch_args[slot].group_count_x = min(groups, MESH_GRID_WIDTH);
    triangle_dispatch_args[slot].group_count_y = (groups + MESH_GRID_WIDTH - 1u) / MESH_GRID_WIDTH;
    triangle_dispatch_args[slot].group_count_z = 1u;
}

void write_draw_grid(uint slot, uint groups, bool split)
{
    if (split)
    {
        // DispatchMesh limits the product of all dimensions. The first grid
        // ends on a row boundary, so padding can only affect the final grid.
        uint first = min(groups, MESH_GRID_MAX_GROUPS);
        write_grid(MESH_SECOND_GRID_ARGS_SLOT + (slot - MESH_GRID_ARGS_SLOT), groups - first);
        groups = first;
    }
    write_grid(slot, groups);
}

// Both meshlet categories and batched impostors follow the same append protocol.
// The full grid is also used for G-buffer and debug draws after both culls.
void prepare_draw(bool late, uint args, uint late_args, uint grid, uint late_grid, uint batch_size,
                  uint base_slot, uint total_slot, uint count_slot)
{
    uint total = triangle_dispatch_args[args].group_count_x;
    uint base  = late ? cull_phase[total_slot] : 0u;
    uint count = appended(total, base);
    cull_phase[base_slot]  = base;
    cull_phase[total_slot] = total;
    cull_phase[count_slot] = count;

    bool split = batch_size == 1u && pass_bool(pass_cull_phase::split_grids);
    write_draw_grid(grid, (total + batch_size - 1u) / batch_size, split);
    triangle_dispatch_args[late_args].group_count_x = late ? count : 0u;
    if (late)
    {
        write_draw_grid(late_grid, (count + batch_size - 1u) / batch_size, split);
    }
}

[numthreads(1, 1, 1)]
void main_cs()
{
    uint mode = pass_uint(pass_cull_phase::mode);

    // The vertex fallback needs its first grid before the triangle counts
    // can be snapshotted. The late grid is already written by prepare_draw.
    if (mode == CULL_PHASE_MODE_EARLY_MESHLETS)
    {
        uint count = triangle_dispatch_args[0].group_count_x;
        cull_phase[CULL_PHASE_MESHLET_DRAW_COUNT] = count;
        write_grid(MESH_GRID_ARGS_SLOT, count);
        return;
    }

    // Slots 0 and 1 already include the late additions. Only the vertex path
    // fills the indirect draw counts, only the mesh path emits batched quads.
    if (pass_bool(pass_cull_phase::finish_stats))
    {
        triangle_dispatch_args[GEOMETRY_STATS_SLOT].group_count_y =
            triangle_dispatch_args[0].group_count_x + triangle_dispatch_args[1].group_count_x;
        triangle_dispatch_args[GEOMETRY_STATS_SLOT].group_count_z +=
            (indirect_draw_args[0].index_count + indirect_draw_args[1].index_count) / 3u +
            2u * triangle_dispatch_args[IMPOSTOR_ARGS_SLOT].group_count_x;
    }

    // Vertex-pulling fallback. The triangle cull runs after the meshlet cull.
    if (mode == CULL_PHASE_MODE_LATE_TRIANGLES)
    {
        indirect_draw_args[2].index_count = appended(indirect_draw_args[0].index_count / 3u, cull_phase[CULL_PHASE_TRIANGLE_BASE_OPAQUE]) * 3u;
        indirect_draw_args[3].index_count = appended(indirect_draw_args[1].index_count / 3u, cull_phase[CULL_PHASE_TRIANGLE_BASE_ALPHA]) * 3u;
        return;
    }

    bool late = mode == CULL_PHASE_MODE_LATE_MESHLETS;
    if (!late)
    {
        cull_phase[CULL_PHASE_TRIANGLE_BASE_OPAQUE] = indirect_draw_args[0].index_count / 3u;
        cull_phase[CULL_PHASE_TRIANGLE_BASE_ALPHA]  = indirect_draw_args[1].index_count / 3u;
    }

    [unroll]
    for (uint category = 0u; category < 2u; ++category)
    {
        uint grid = MESH_GRID_ARGS_SLOT + category;
        prepare_draw(late, category, category + 2u, grid, grid + 2u, 1u,
                     CULL_PHASE_MESHLET_BASE_OPAQUE + category, CULL_PHASE_MESHLET_COUNT + category, CULL_PHASE_MESHLET_DRAW_COUNT + category);
    }
    prepare_draw(late, IMPOSTOR_ARGS_SLOT, IMPOSTOR_ARGS_SLOT + 1u, IMPOSTOR_GRID_ARGS_SLOT, IMPOSTOR_GRID_ARGS_SLOT + 1u, IMPOSTOR_BATCH_SIZE,
                 CULL_PHASE_IMPOSTOR_BASE, CULL_PHASE_IMPOSTOR_COUNT, CULL_PHASE_IMPOSTOR_DRAW_COUNT);
}
