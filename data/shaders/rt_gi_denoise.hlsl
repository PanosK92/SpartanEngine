/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================
#include "common.hlsl"
//=============================

// post-temporal geometry-guided a-trous wavelet spatial denoiser for screen-probe rt gi
// reads the temporally accumulated irradiance without modifying the temporal history buffer itself,
// so history never smears over frames while probe-scale variance is eliminated cleanly without oily edge-locking
// tex     = input irradiance (rgb = irradiance, a = temporal history age)
// tex_uav = denoised output (rgb = irradiance, a = temporal history age)

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    float2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    uint2 active_res = max(uint2(floor(resolution * buffer_frame.resolution_scale)), uint2(1u, 1u));
    if (any(thread_id.xy >= active_res))
        return;

    float depth = tex_depth.Load(int3(thread_id.xy, 0)).r;
    if (depth <= 0.0f)
    {
        tex_uav[thread_id.xy] = 0.0f;
        return;
    }

    // multi-scale steps (1, 2, 4) cancel 1-px stochastic penumbra noise on pass 0 without smearing contact shadows
    int    step_size     = max(int(pass_uint(pass_rt_gi::phase)), 1);
    float4 center_sample = tex[thread_id.xy];
    float3 center_rgb    = center_sample.rgb;
    float  center_age    = center_sample.a;

    float2 uv            = (float2(thread_id.xy) + 0.5f) / resolution;
    float3 pos           = get_position(depth, render_uv_to_screen_uv(uv));
    float  cam_dist      = length(pos - get_camera_position());
    uint2  normal_packed = tex_normal[thread_id.xy];
    float3 geo_n         = gbuffer_unpack_geometric_normal(normal_packed);
    float3 guide_n       = dot(geo_n, geo_n) > 0.25f ? geo_n : gbuffer_unpack_normal(normal_packed);
    float3 view_dir      = normalize(get_camera_position() - pos);
    if (dot(guide_n, view_dir) < 0.0f)
    {
        guide_n = -guide_n;
    }

    // geometry-guided color stopping: generous on fresh/moving pixels (cancels stochastic noise without boiling)
    // and symmetric in luminance so dark occluded pixels never edge-lock into black salt-and-pepper speckles
    float center_luma = luminance(center_rgb);
    float plane_tol   = max(0.018f, cam_dist * 0.009f);
    float age_t       = saturate((center_age - 4.0f) / 28.0f);
    float pass_boost  = (step_size == 1) ? 1.55f : 1.0f;
    float color_scale = lerp(3.60f, 1.55f, age_t) * pass_boost;
    float color_floor = lerp(0.24f, 0.075f, age_t) * pass_boost;

    float3 sum   = center_rgb;
    float  w_sum = 1.0f;

    // steps 1 and 2 run full 8-tap 3x3 to cleanly remove both 1-px stochastic noise and low-age motion mottling;
    // step 4 runs an axial cross so wide smoothing stays sharp and inexpensive
    static const int2 k_offsets_8[8] =
    {
        int2( 0, -1), int2(-1,  0), int2( 1,  0), int2( 0,  1),
        int2(-1, -1), int2( 1, -1), int2(-1,  1), int2( 1,  1)
    };
    uint  tap_count     = (step_size <= 2) ? 8u : 4u;
    float step_weight   = (step_size == 1) ? 0.92f : ((step_size == 2) ? lerp(0.90f, 0.65f, age_t) : lerp(0.85f, 0.50f, age_t));
    float inv_plane_tol = rcp(plane_tol);

    [loop]
    for (uint i = 0u; i < tap_count; i++)
    {
        int2  offset = k_offsets_8[i];
        int2  np     = clamp(int2(thread_id.xy) + offset * step_size, int2(0, 0), int2(active_res) - 1);
        float nd     = tex_depth.Load(int3(np, 0)).r;
        if (nd <= 0.0f)
            continue;

        uint2  npack = tex_normal[uint2(np)];
        float3 ng    = gbuffer_unpack_geometric_normal(npack);
        float3 nn    = dot(ng, ng) > 0.25f ? ng : gbuffer_unpack_normal(npack);
        if (dot(nn, view_dir) < 0.0f)
        {
            nn = -nn;
        }
        float ndot = dot(guide_n, nn);
        if (ndot <= 0.82f)
            continue;

        float2 nuv       = (float2(np) + 0.5f) / resolution;
        float3 npos      = get_position(nd, render_uv_to_screen_uv(nuv));
        float3 diff      = npos - pos;
        float  plane_err = max(abs(dot(diff, guide_n)), abs(dot(diff, nn)));
        float  w_plane   = exp2(-plane_err * inv_plane_tol);
        if (w_plane < 0.02f)
            continue;

        float3 nrgb      = tex[uint2(np)].rgb;
        float  ref_luma  = max(center_luma, luminance(nrgb));
        float  phi_color = max(ref_luma * color_scale + color_floor, color_floor);
        float  n2        = ndot * ndot;
        float  n4        = n2 * n2;
        float  w_norm    = n4 * n4 * n4 * n2;
        float  w_color   = exp2(-length(nrgb - center_rgb) * rcp(phi_color));
        float  w_diag    = (i >= 4u) ? 0.70f : 1.0f;
        float  w         = step_weight * w_diag * w_plane * w_norm * w_color;

        sum   += nrgb * w;
        w_sum += w;
    }

    tex_uav[thread_id.xy] = validate_output(float4(max(sum / max(w_sum, 1e-4f), 0.0f), center_age));
}
