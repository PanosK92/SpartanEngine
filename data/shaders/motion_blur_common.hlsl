/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_MOTION_BLUR_COMMON
#define SPARTAN_MOTION_BLUR_COMMON

// maps an unjittered post-upscale output uv to the jittered g-buffer uv
float2 gbuffer_uv(float2 uv)
{
    return uv + buffer_frame.taa_jitter_current * float2(0.5f, -0.5f);
}

float depth_raw(float2 uv)
{
    return tex_depth.SampleLevel(samplers[sampler_point_clamp], gbuffer_uv(uv) * get_render_uv_scale(), 0).r;
}

float3 view_point(float2 uv, float depth)
{
    // The inverse projection is captured before TAA jitter. Keep the ray relative
    // to the camera: subtracting kilometre-scale positions quantizes a near-plane
    // ray, and intersecting it with the wheel magnifies that error across the rim.
    float4 view = mul(float4(uv_to_ndc(uv), depth, 1.0f), get_projection_inverted());
    return mul(view.xyz / view.w, (float3x3)get_view_inverted());
}

float4 view_clip(float3 position)
{
    matrix view_projection = pass_is_right_eye() ? buffer_frame.view_projection_unjittered_right : buffer_frame.view_projection_unjittered;
    // Use only the linear part of the unjittered transform and the projection's
    // homogeneous offset. No round trip through absolute world coordinates.
    return mul(float4(position, 0.0f), view_projection) + get_projection()[3];
}

// unjittered output uv (matches post-upscale color texture); view_depth is not positive behind the camera
float2 screen_point(float3 position, out float view_depth)
{
    float4 clip = view_clip(position);
    view_depth  = clip.w;
    return clip.w > 1e-6f ? ndc_to_uv(clip.xy / clip.w) : 0.0f;
}

#endif
