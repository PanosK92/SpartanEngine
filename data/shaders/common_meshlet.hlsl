/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_MESHLET
#define SPARTAN_COMMON_MESHLET

#include "common_vertex_processing.hlsl"

// The culler compacts opaque and cutout meshlets into separate halves of one buffer.
uint meshlet_list_base(bool alpha)
{
    uint capacity, stride;
    meshlet_instances.GetDimensions(capacity, stride);
    return alpha ? capacity / 2u : 0u;
}

// Skinned and two-sided draws cannot use the static winding test.
bool meshlet_skip_backface(DrawData draw)
{
    return (draw.flags & (1u | 8u)) != 0u;
}

gbuffer_vertex meshlet_vertex(uint instance_id, uint first_vertex, uint v_index, out float3 position_world)
{
    uint vertex_id = meshlet_vertex_load(first_vertex + v_index) + _draw.geometry_vertex_offset;
    return transform_draw_vertex(pull_vertex_cached(vertex_id), instance_id, 0u, position_world);
}

uint3 meshlet_triangle(uint first_micro, uint triangle_index)
{
    uint corner = first_micro + triangle_index * 3u;
    return uint3(meshlet_micro_index_load(corner), meshlet_micro_index_load(corner + 1u), meshlet_micro_index_load(corner + 2u));
}

// Only single-sided draws stage positions. Synchronize once after the vertex loop.
groupshared float3 gs_world[MESHLET_MAX_VERTICES];

bool meshlet_cull_triangle(uint3 indices, bool skip_backface)
{
    if (skip_backface)
        return false;

    float3 p0 = gs_world[indices.x];
    float3 p1 = gs_world[indices.y];
    float3 p2 = gs_world[indices.z];
    return dot(cross(p1 - p0, p2 - p0), p0 - buffer_frame.camera_position) > 0.0f;
}

#endif
