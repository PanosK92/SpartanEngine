/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_GRASS_INSTANCE
#define SPARTAN_GRASS_INSTANCE

#define GRASS_INSTANCED
#include "common_vertex_processing.hlsl"

// Instances supply the entire world transform, including the previous frame.
void setup_grass_draw()
{
    _draw                    = (DrawData)0;
    _draw.transform          = identity_transform;
    _draw.transform_previous = identity_transform;
    _draw.material_index     = buffer_pass.material_index;
    _draw.uv_tiling          = 1.0f;
}

// The packed field stores an octahedral normal (16 bits), yaw (8) and log scale (8).
float4x4 grass_instance_transform(GrassInstance instance)
{
    float3 instance_position = float3(instance.pos_x, instance.pos_y, instance.pos_z);
    uint instance_scale      = instance.normal_yaw_scale & 255u;
    uint instance_yaw        = (instance.normal_yaw_scale >> 8u) & 255u;
    uint instance_normal_oct = instance.normal_yaw_scale >> 16u;

    float pos_sq = dot(instance_position, instance_position);
    if (pos_sq < 1e-10 && instance_normal_oct == 0 && instance_yaw == 0 && instance_scale == 0)
        return identity_transform;

    // Decode the ground normal.
    static const float rcp_255 = 1.0 / 255.0;
    float x            = (float(instance_normal_oct >> 8) * rcp_255) * 2.0 - 1.0;
    float y            = (float(instance_normal_oct & 0xFF) * rcp_255) * 2.0 - 1.0;
    float3 n           = float3(x, y, 1.0 - abs(x) - abs(y));
    float mask         = step(0.0, n.z);
    float2 adjusted_xy = (float2(1.0, 1.0) - abs(n.yx)) * sign(n.xy);
    n.xy               = mask * n.xy + (1.0 - mask) * adjusted_xy;
    float3 normal      = normalize(n);

    // Decode yaw and scale.
    static const float scale_min_log2 = -6.643856; // log2(0.01)
    static const float scale_max_log2 = 6.643856;  // log2(100)
    float yaw   = float(instance_yaw) * rcp_255 * PI2;
    float scale = exp2(lerp(scale_min_log2, scale_max_log2, float(instance_scale) * rcp_255));

    // compose quaternion
    static const float3 up = float3(0, 1, 0);
    float up_dot_normal = dot(up, normal);
    float4 quat;
    if (abs(up_dot_normal) >= 0.999999)
    {
        quat = up_dot_normal > 0 ? float4(0, 0, 0, 1) : float4(1, 0, 0, 0);
    }
    else
    {
        float s = fast_sqrt(2.0 + 2.0 * up_dot_normal);
        quat    = float4(cross(up, normal) / s, s * 0.5);
    }
    float yaw_half = -yaw * 0.5;
    float cy        = cos(yaw_half);
    float sy        = sin(yaw_half);
    float4 quat_yaw = float4(0, sy, 0, cy);

    // quaternion multiplication
    float qx = quat.w * quat_yaw.x + quat.x * quat_yaw.w + quat.y * quat_yaw.z - quat.z * quat_yaw.y;
    float qy = quat.w * quat_yaw.y - quat.x * quat_yaw.z + quat.y * quat_yaw.w + quat.z * quat_yaw.x;
    float qz = quat.w * quat_yaw.z + quat.x * quat_yaw.y - quat.y * quat_yaw.x + quat.z * quat_yaw.w;
    float qw = quat.w * quat_yaw.w - quat.x * quat_yaw.x - quat.y * quat_yaw.y - quat.z * quat_yaw.z;

    return instance_matrix(instance_position, float4(qx, qy, qz, qw), scale.xxx);
}

#endif
