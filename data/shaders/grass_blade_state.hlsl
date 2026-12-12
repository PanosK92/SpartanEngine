/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/


// the per blade state a grass mesh shader group needs, the bend, root pressure and interaction of this frame and the
// previous one, grass_blade_prepare.hlsl computes it one thread per blade and frame so the heavy wind, track and
// interaction work runs on full simd groups, the mesh shader only unpacks it
//
// two uint4 per frame, four per blade, halves, the draw lists of the grass slot are packed one after the other by their
// blade counts of this frame, blades past GRASS_BLADE_STATE_CAPACITY have no state and the mesh shader computes theirs
// include after g_buffer.hlsl and grass_mesh_layout.hlsl, it uses the grass functions of common_vertex_processing.hlsl

#ifndef SPARTAN_GRASS_BLADE_STATE
#define SPARTAN_GRASS_BLADE_STATE

#if defined(SP_SHADER_STAGE_COMPUTE)
RWStructuredBuffer<uint4> grass_blade_state : register(u15);
#else
StructuredBuffer<uint4> grass_blade_state : register(t18);
#endif

struct grass_blade_frame
{
    grass_bend bend;
    float4     root;        // root pressure xyz, camera bias w
    float2     interaction;
};

grass_blade_frame grass_blade_frame_compute(float4x4 transform, float time_offset, uint instance_id)
{
    float3 root        = transform[3].xyz;
    float  blade_scale = length(transform[1].xyz);
    float3 up          = transform[1].xyz / max(blade_scale, 1e-6f);
    Surface surface;
    surface.flags      = 1u << 11; // grass blade
    float3 pressure    = grass_root_pressure(surface, root, time_offset);

    grass_blade_frame frame;
    frame.bend        = grass_bend_compute(true, root, up, transform[2].xyz, blade_scale, time_offset, instance_id);
    frame.root        = float4(pressure, grass_camera_bias(root, up, transform[2].xyz, pressure.z, time_offset));
    frame.interaction = sample_vegetation_interaction(root.xz, time_offset);
    return frame;
}

uint grass_blade_pack_half2(float a, float b)
{
    return f32tof16(a) | (f32tof16(b) << 16u);
}

float2 grass_blade_unpack_half2(uint packed)
{
    return float2(f16tof32(packed), f16tof32(packed >> 16u));
}

#if defined(SP_SHADER_STAGE_COMPUTE)
void grass_blade_state_store(uint state_index, uint frame_index, grass_blade_frame frame)
{
    uint index = state_index * 4u + frame_index * 2u;
    grass_blade_state[index] = uint4(
        grass_blade_pack_half2(frame.bend.wind_axis.x, frame.bend.wind_axis.y),
        grass_blade_pack_half2(frame.bend.wind_axis.z, frame.bend.wind_angle),
        grass_blade_pack_half2(frame.bend.max_allowed_angle, frame.bend.rest_axis.x),
        grass_blade_pack_half2(frame.bend.rest_axis.y, frame.bend.rest_axis.z)
    );
    grass_blade_state[index + 1u] = uint4(
        grass_blade_pack_half2(frame.bend.rest_angle, frame.bend.rest_scale),
        grass_blade_pack_half2(frame.root.x, frame.root.y),
        grass_blade_pack_half2(frame.root.z, frame.root.w),
        grass_blade_pack_half2(frame.interaction.x, frame.interaction.y)
    );
}
#else
grass_blade_frame grass_blade_state_load(uint state_index, uint frame_index)
{
    uint  index = state_index * 4u + frame_index * 2u;
    uint4 a     = grass_blade_state[index];
    uint4 b     = grass_blade_state[index + 1u];

    float2 wind_xy = grass_blade_unpack_half2(a.x);
    float2 wind_z  = grass_blade_unpack_half2(a.y);
    float2 limit   = grass_blade_unpack_half2(a.z);
    float2 rest_yz = grass_blade_unpack_half2(a.w);
    float2 rest    = grass_blade_unpack_half2(b.x);
    float2 root_xy = grass_blade_unpack_half2(b.y);
    float2 root_zw = grass_blade_unpack_half2(b.z);

    grass_blade_frame frame;
    frame.bend.wind_axis         = float3(wind_xy, wind_z.x);
    frame.bend.wind_angle        = wind_z.y;
    frame.bend.max_allowed_angle = limit.x;
    frame.bend.rest_axis         = float3(limit.y, rest_yz);
    frame.bend.rest_angle        = rest.x;
    frame.bend.rest_scale        = rest.y;
    frame.root                   = float4(root_xy, root_zw);
    frame.interaction            = grass_blade_unpack_half2(b.w);
    return frame;
}
#endif

#endif // SPARTAN_GRASS_BLADE_STATE
