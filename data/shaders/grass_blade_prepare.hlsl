/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/


// the per blade state of a grass mesh shader draw list, one thread per blade and frame, see grass_blade_state.hlsl
// draw_index is the draw list, the args build wrote its blade count and where its blades start in the state buffer

//= INCLUDES ===================
#define GRASS_BEND_PRECOMPUTED
#include "g_buffer.hlsl"
#include "grass_mesh_layout.hlsl"
#include "grass_blade_state.hlsl"
//==============================

[numthreads(64, 1, 1)]
void main_cs(uint3 dispatch_thread_id : SV_DispatchThreadID)
{
    uint section     = buffer_pass.draw_index;
    uint state_first = grass_prepare_args[section].w;
    uint blade_count = min(grass_mesh_args[section].w, GRASS_BLADE_STATE_CAPACITY - min(state_first, GRASS_BLADE_STATE_CAPACITY));
    uint task_index  = dispatch_thread_id.x;
    if (task_index >= blade_count * 2u)
    {
        return;
    }

    // the first half of the threads computes this frame, the second the previous one, for the motion vectors
    uint          frame_index = task_index >= blade_count ? 1u : 0u;
    uint          instance_id = task_index - frame_index * blade_count;
    float         time_offset = frame_index == 0u ? 0.0f : (buffer_frame.delta_time > 1e-6f ? -buffer_frame.delta_time : 0.0f);
    GrassInstance gi          = grass_instances[pass_uint(pass_grass_draw::lod_base) + instance_id];
    float4x4      transform   = compose_instance_transform(gi.pos_x, gi.pos_y, gi.pos_z,
        (gi.normal_yaw_scale >> 16) & 0xFFFFu, (gi.normal_yaw_scale >> 8) & 0xFFu, gi.normal_yaw_scale & 0xFFu);

    grass_blade_state_store(state_first + instance_id, frame_index, grass_blade_frame_compute(transform, time_offset, instance_id));
}
