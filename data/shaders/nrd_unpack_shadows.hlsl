/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ====================
#include "common.hlsl"
#include "ray_traced_shadows_sampling.hlsl"
#include "nrd/NRD.hlsli"
//===============================

// unpacks sigma shadow and translucency into ray_traced_shadows or a local array slice, shadow_mask_pack layout
// pass_f3_value.y = local array slice
// pass_f3_value.z = 0 sun, 1 local light
// tex     = out_shadow_translucency
// tex_uav = ray_traced_shadows
// tex2    = previous resolved sun mask, linear depth in g

float3 sigma_visibility(uint2 pixel)
{
    // x is opaque visibility, yzw carries transmission through glass.
    float4 shadow = saturate(SIGMA_BackEnd_UnpackShadow(tex[pixel]));
    return lerp(shadow.yzw, 1.0f, shadow.x);
}

// Depth a receiver plane covers across one mask pixel. A distant road seen at a grazing
// angle spans metres per pixel, a fixed relative depth limit rejects its own neighbours.
float receiver_depth_step(float2 uv, uint2 extent, float depth, float view_z)
{
    float3 normal   = get_geometric_normal(uv);
    float3 to_eye   = get_camera_position() - get_position(depth, render_uv_to_screen_uv(uv));
    float cos_view  = max(abs(dot(normal, normalize(to_eye))), 0.01f);
    float pixel_size = 2.0f * abs(get_projection_inverted()[1][1]) / float(extent.y);
    return min(view_z * pixel_size / cos_view, view_z * 0.12f);
}

// Smooth residual sampling noise only inside solar penumbras. Keep contacts
// and silhouettes sharp by rejecting other receivers and large visibility jumps.
float3 filter_sun_visibility(uint2 pixel, uint2 extent, float2 resolution, float depth, float3 center)
{
    float2 uv         = rt_shadow_receiver_uv(pixel, resolution);
    uint receiver     = get_material_index(uv);
    bool grass        = (material_parameters[receiver].flags & (1u << 11)) != 0u;
    float3 normal     = get_geometric_normal(uv);
    float view_z      = linearize_depth(depth);
    // reject a 2% depth jump, or two pixels along the receiver when that is larger
    float depth_scale = 1.0f / max(view_z * 0.02f, 2.0f * receiver_depth_step(uv, extent, depth, view_z));
    float3 sum        = center * 4.0f;
    float weight_sum  = 4.0f;
    [unroll]
    for (int y = -1; y <= 1; y++)
    {
        [unroll]
        for (int x = -1; x <= 1; x++)
        {
            if (x == 0 && y == 0)
            {
                continue;
            }

            uint2 tap     = uint2(clamp(int2(pixel) + int2(x, y), 0, int2(extent) - 1));
            float2 tap_uv = rt_shadow_receiver_uv(tap, resolution);
            float z       = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), tap_uv, 0).r;
            float3 value  = sigma_visibility(tap);
            float3 delta  = value - center;
            float weight  = (x == 0 || y == 0) ? 2.0f : 1.0f;
            // Adjacent blades face unrelated directions while receiving the same canopy
            // shadow. Share only among blades of the same material in this depth band.
            float depth_delta = abs(linearize_depth(z) - view_z);
            if (grass)
            {
                weight *= get_material_index(tap_uv) == receiver ? 1.0f : 0.0f;
                weight *= saturate(1.0f - depth_delta / (0.10f + view_z * 0.025f));
            }
            else
            {
                weight *= saturate(10.0f * dot(normal, get_geometric_normal(tap_uv)) - 9.0f);
                weight *= saturate(1.0f - depth_scale * depth_delta);
            }
            weight *= exp2((grass ? -0.75f : -2.0f) * dot(delta, delta));
            sum += value * weight;
            weight_sum += weight;
        }
    }
    return sum / weight_sum;
}

// Track the receiver across the unjittered pixel grid. The temporal average
// already integrates the subpixel jitter, including when the camera is still.
float3 stabilize_sun(uint2 pixel, float2 uv, uint2 extent, float depth, float3 current)
{
    if (buffer_frame.resolution_scale != buffer_frame.resolution_scale_previous)
        return current;

    float4 velocity = tex_velocity.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0);
    float2 motion = velocity.xy * float2(-0.5f, 0.5f) * float2(extent);
    float2 previous = float2(pixel) + motion;
    if (!all(isfinite(previous)) || any(previous < 0.0f) || any(previous > float2(extent - 1u)))
        return current;

    // Match the previous depth used by SIGMA, including motion along the view axis.
    float previous_z = abs(velocity.w);
    if (!isfinite(previous_z) || previous_z <= 0.0f || previous_z >= FLT_MAX_16U)
    {
        float3 position = get_position(depth, render_uv_to_screen_uv(uv));
        previous_z = abs(mul(float4(position, 1.0f), buffer_frame.view_previous).z);
    }

    // Reject disocclusions per tap before interpolation so a foreground edge
    // cannot contaminate the background through a bilinear sample.
    float view_z = linearize_depth(depth);
    float depth_limit = max(previous_z * 0.015f, 2.0f * receiver_depth_step(uv, extent, depth, view_z));
    uint2 base = uint2(previous);
    float2 f = frac(previous);
    float3 sum = 0.0f;
    float weight_sum = 0.0f;
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        uint2 offset = uint2(i & 1u, i >> 1u);
        float4 tap = tex2[min(base + offset, extent - 1u)];
        float2 w = lerp(1.0f - f, f, float2(offset));
        float weight = abs(tap.g - previous_z) < depth_limit ? w.x * w.y : 0.0f;
        sum += shadow_mask_unpack(tap) * weight;
        weight_sum += weight;
    }

    float3 history = sum / max(weight_sum, 1e-5f);
    // A moving caster can change visibility without moving the receiver.
    float3 delta = abs(current - history);
    float change = max(delta.r, max(delta.g, delta.b));
    float agreement = 1.0f - smoothstep(0.12f, 0.42f, change);

    // Far shadows are thinner than a pixel and flip with the subpixel jitter, which is not a
    // moving caster. Keep the history there, bounded by what the neighbourhood sees now so a
    // shadow that really moved still clears.
    float far_weight = smoothstep(15.0f, 45.0f, view_z);
    [branch]
    if (change > 0.12f && far_weight > 0.0f)
    {
        float3 low  = current;
        float3 high = current;
        [loop]
        for (int y = -2; y <= 2; y++)
        {
            [unroll]
            for (int x = -1; x <= 1; x++)
            {
                float3 value = sigma_visibility(uint2(clamp(int2(pixel) + int2(x, y), 0, int2(extent) - 1)));
                low          = min(low, value);
                high         = max(high, value);
            }
        }
        history   = lerp(history, clamp(history, low, high), far_weight);
        agreement = lerp(agreement, 1.0f, far_weight);
    }
    float trust = weight_sum * agreement;
    float retention = lerp(31.0f / 32.0f, 0.90f, smoothstep(0.01f, 0.5f, length(motion)));
    return lerp(current, history, trust * retention);
}

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    uint2 active_resolution = max(uint2(floor(float2(resolution) * buffer_frame.resolution_scale)), uint2(1u, 1u));
    if (any(thread_id.xy >= active_resolution))
    {
        return;
    }

    const float2 uv = rt_shadow_receiver_uv(thread_id.xy, float2(resolution));
    float depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
    const uint  local_slice = pass_uint(pass_nrd_shadows::local_slice);
    const bool  is_local    = pass_bool(pass_nrd_shadows::is_local);
    if (depth <= 0.0f)
    {
        if (is_local)
        {
            tex_uav_rt_shadows_local[uint3(thread_id.xy, local_slice)] = shadow_mask_pack(1.0f, 0.0f);
        }
        else
        {
            tex_uav[thread_id.xy] = shadow_mask_pack(1.0f, 0.0f);
        }
        return;
    }

    float3 visibility = sigma_visibility(thread_id.xy);
    if (is_local)
    {
        tex_uav_rt_shadows_local[uint3(thread_id.xy, local_slice)] = shadow_mask_pack(visibility, 0.0f);
    }
    else
    {
        float luminance = dot(visibility, srgb_color_space_coefficient);
        [branch]
        if (luminance > 0.001f && luminance < 0.999f)
        {
            visibility = filter_sun_visibility(thread_id.xy, active_resolution, float2(resolution), depth, visibility);
        }
        visibility = stabilize_sun(thread_id.xy, uv, active_resolution, depth, visibility);
        // Lighting consumes only visibility. Reuse the spent blocker channel
        // for next frame's receiver depth.
        tex_uav[thread_id.xy] = shadow_mask_pack(visibility, linearize_depth(depth));
    }
}
