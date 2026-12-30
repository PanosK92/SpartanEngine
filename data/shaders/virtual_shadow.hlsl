/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

static const float vsm_depth_scale = 1.0f / 16384.0f;

// Keep the grid stationary as the camera moves. Rebase depth in large steps to retain precision.
float3 vsm_project(float3 world, uint light_index)
{
    float3 forward = light_parameters[light_index].direction;
    float3 right   = light_parameters[light_index].direction_right;
    float3 down    = cross(right, forward);
    float3 origin  = floor(buffer_frame.camera_position / 4096.0f + 0.5f) * 4096.0f;
    return float3(dot(world, right), dot(world, down), 0.5f - dot(world - origin, forward) * vsm_depth_scale);
}

float vsm_page_size(uint level)
{
    return 0.5f * float(1u << level);
}

float vsm_level_end(uint level)
{
    return 12.0f * vsm_page_size(level);
}

uint vsm_level(float3 world)
{
    float distance = length(world - buffer_frame.camera_position);
    return uint(floor(log2(max(1.0f, distance * (2.0f / vsm_level_end(0u))))));
}

uint vsm_address(int2 page, uint level)
{
    uint2 cell = asuint(page) & (vsm_grid - 1u);
    return (level * vsm_grid + cell.y) * vsm_grid + cell.x;
}

float2 vsm_pool_origin(uint slot)
{
    return float2(slot % vsm_pool_width, slot / vsm_pool_width) * vsm_tile_size;
}
