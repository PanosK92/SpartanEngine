/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================
#include "common.hlsl"
//=============================

// tex                 = rt_gi_raw (current frame integrated indirect irradiance)
// tex2                = rt_gi_history_prev (previous frame temporally accumulated irradiance, a = sample count)
// tex3                = gbuffer_depth_previous
// tex_normal_previous = gbuffer_normal_previous (t87)
// tex_uav             = rt_gi_history_curr

Texture2D<uint2> tex_normal_previous : register(t87);

static const float k_max_history_frames = 128.0f;

float2 rt_gi_velocity_uv(uint2 pixel)
{
    float2 velocity_ndc = get_velocity_uv(pixel);
    return (buffer_frame.taa_jitter_previous - buffer_frame.taa_jitter_current - velocity_ndc) * float2(0.5f, -0.5f);
}

// previous frame uv and ndc depth for world-static geometry (camera motion only, exact without jitter bias)
float3 rt_gi_camera_previous(float3 pos)
{
    float4 clip = mul(float4(pos, 1.0f), get_view_projection_previous());
    if (clip.w <= 1e-4f)
        return float3(-1.0f, -1.0f, 0.0f);
    float3 ndc = clip.xyz / clip.w;
    return float3(ndc.xy * float2(0.5f, -0.5f) + 0.5f, ndc.z);
}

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

    uint debug_mode    = pass_uint(pass_rt_gi::debug_mode);
    bool history_valid = pass_bool(pass_rt_gi::history_valid);

    float4 current_raw = tex[thread_id.xy];
    if (debug_mode >= 2u)
    {
        tex_uav[thread_id.xy] = current_raw;
        return;
    }

    float2 uv            = (float2(thread_id.xy) + 0.5f) / resolution;
    float2 screen_uv     = render_uv_to_screen_uv(uv);
    float3 pos           = get_position(depth, screen_uv);
    float  linear_z      = linearize_depth(depth);
    float  cam_dist      = length(pos - get_camera_position());
    uint2  normal_packed = tex_normal[thread_id.xy];
    float3 geo_n         = gbuffer_unpack_geometric_normal(normal_packed);
    float3 guide_n       = dot(geo_n, geo_n) > 0.25f ? geo_n : gbuffer_unpack_normal(normal_packed);
    float3 view_dir      = normalize(get_camera_position() - pos);
    if (dot(guide_n, view_dir) < 0.0f)
    {
        guide_n = -guide_n;
    }
    float  n_dot_v       = saturate(dot(guide_n, view_dir));

    // multi-scale bilateral edge-stopping spatial pre-filter:
    // spans fine normal detail (+/-3px) out to full 16px probe scale (+/-9px, +/-16px) so frame-1
    // disocclusions and probe-level variance are smoothed without crossing walls or furniture edges
    float3 spatial_sum  = current_raw.rgb * 1.25f;
    float  spatial_wsum = 1.25f;
    float3 m1           = current_raw.rgb;
    float3 m2           = current_raw.rgb * current_raw.rgb;
    float  stat_count   = 1.0f;

    float plane_tol = max(0.05f, cam_dist * 0.025f);

    static const int2 k_spatial_taps[20] =
    {
        // fine ring (stride 3px)
        int2(-3, -3), int2( 0, -3), int2( 3, -3),
        int2(-3,  0),               int2( 3,  0),
        int2(-3,  3), int2( 0,  3), int2( 3,  3),
        // probe-scale ring (stride 9px)
        int2(-9, -9), int2( 0, -9), int2( 9, -9),
        int2(-9,  0),               int2( 9,  0),
        int2(-9,  9), int2( 0,  9), int2( 9,  9),
        // wide probe-tile bridge (stride 16px)
        int2( 0, -16), int2(-16,  0), int2(16,  0), int2( 0, 16)
    };

    [unroll]
    for (uint ti = 0u; ti < 20u; ti++)
    {
        int2  np = clamp(int2(thread_id.xy) + k_spatial_taps[ti], int2(0, 0), int2(active_res) - 1);
        float nd = tex_depth.Load(int3(np, 0)).r;
        if (nd <= 0.0f)
            continue;

        uint2  npack = tex_normal[uint2(np)];
        float3 ng    = gbuffer_unpack_geometric_normal(npack);
        float3 nn    = dot(ng, ng) > 0.25f ? ng : gbuffer_unpack_normal(npack);
        if (dot(nn, view_dir) < 0.0f)
        {
            nn = -nn;
        }
        float  ndot  = dot(guide_n, nn);
        if (ndot <= 0.50f)
            continue;

        float2 nuv       = (float2(np) + 0.5f) / resolution;
        float3 npos      = get_position(nd, render_uv_to_screen_uv(nuv));
        float  plane_err = abs(dot(npos - pos, guide_n));
        float  w_plane   = exp2(-plane_err * rcp(plane_tol));
        float  w_normal  = pow(saturate(ndot), 6.0f);
        float  w_ring    = ti < 8u ? 0.90f : (ti < 16u ? 0.65f : 0.45f);
        float  w         = w_plane * w_normal * w_ring;

        if (w > 0.04f)
        {
            float3 c = tex[uint2(np)].rgb;
            spatial_sum  += c * w;
            spatial_wsum += w;

            if (w > 0.12f)
            {
                m1         += c;
                m2         += c * c;
                stat_count += 1.0f;
            }
        }
    }

    float3 smoothed = spatial_sum / max(spatial_wsum, 1e-4f);
    float3 mean     = m1 / max(stat_count, 1.0f);
    float3 variance = max(m2 / max(stat_count, 1.0f) - mean * mean, 0.0f);
    float3 sigma    = sqrt(variance);

    // hybrid static-matrix + dynamic-velocity reprojection (exact for world-static geometry, tracks moving objects)
    float3 prev_cam        = rt_gi_camera_previous(pos);
    float2 vel_matrix      = prev_cam.xy - screen_uv;
    float2 vel_buffer      = rt_gi_velocity_uv(thread_id.xy);
    float  vel_disagree_px = length((vel_buffer - vel_matrix) * float2(active_res));
    float  dyn_blend       = smoothstep(0.5f, 1.2f, vel_disagree_px);
    float2 velocity        = lerp(vel_matrix, vel_buffer, dyn_blend);
    float2 prev_screen_uv  = screen_uv + velocity;
    float  vel_px          = length(velocity * float2(active_res));

    // 2x2 bilinear bilateral history fetch: never drops history on taa jitter or grazing surfaces
    float3 hist_color = 0.0f;
    float  hist_age   = 0.0f;
    float  hist_wsum  = 0.0f;

    if (history_valid && all(prev_screen_uv > 0.001f) && all(prev_screen_uv < 0.999f))
    {
        float2 prev_active_res = max(floor(resolution * buffer_frame.resolution_scale_previous), float2(1.0f, 1.0f));
        float2 prev_fpx        = prev_screen_uv * prev_active_res - 0.5f;
        int2   prev_base       = int2(floor(prev_fpx));
        float2 frac_px         = saturate(prev_fpx - float2(prev_base));

        // expected previous linear depth (use per-object previous depth from velocity.w when available)
        float object_prev_z = abs(tex_velocity[thread_id.xy].w);
        float expected_z    = (dyn_blend > 0.5f && object_prev_z > 0.0f && object_prev_z < FLT_MAX_16U)
            ? object_prev_z
            : linearize_depth(saturate(prev_cam.z));

        float grazing_tol = 0.05f + (1.0f - n_dot_v) * 0.10f + saturate(vel_px / 32.0f) * 0.04f;

        [unroll]
        for (int by = 0; by <= 1; by++)
        {
            [unroll]
            for (int bx = 0; bx <= 1; bx++)
            {
                int2 tap_px = prev_base + int2(bx, by);
                if (tap_px.x < 0 || tap_px.y < 0 || tap_px.x >= int(prev_active_res.x) || tap_px.y >= int(prev_active_res.y))
                    continue;

                float pd = tex3.Load(int3(tap_px, 0)).r;
                if (pd <= 0.0f)
                    continue;

                float pz      = linearize_depth(pd);
                float rel_err = abs(expected_z - pz) / max(expected_z, 0.1f);
                if (rel_err > grazing_tol)
                    continue;

                uint2  prev_npack = tex_normal_previous[uint2(tap_px)];
                float3 prev_geo   = gbuffer_unpack_geometric_normal(prev_npack);
                float3 prev_n     = dot(prev_geo, prev_geo) > 0.25f ? prev_geo : gbuffer_unpack_normal(prev_npack);
                if (dot(prev_n, view_dir) < 0.0f)
                {
                    prev_n = -prev_n;
                }
                float  ndot_prev  = dot(guide_n, prev_n);
                if (ndot_prev < 0.65f)
                    continue;

                float4 hs = tex2.Load(int3(tap_px, 0));
                if (any(isnan(hs)) || any(isinf(hs)) || hs.a <= 0.0f)
                    continue;

                float w_bi   = (bx == 0 ? (1.0f - frac_px.x) : frac_px.x) * (by == 0 ? (1.0f - frac_px.y) : frac_px.y);
                float w_z    = 1.0f - smoothstep(grazing_tol * 0.35f, grazing_tol, rel_err);
                float w_n    = smoothstep(0.65f, 0.92f, ndot_prev);
                float w_tap  = w_bi * max(w_z * w_n, 1e-3f);

                hist_color += hs.rgb * w_tap;
                hist_age   += hs.a * w_tap;
                hist_wsum  += w_tap;
            }
        }
    }

    float3 result;
    float  history_len;
    if (hist_wsum > 1e-4f)
    {
        float3 prev_rgb = hist_color / hist_wsum;
        float  prev_age = hist_age / hist_wsum;

        // motion-adaptive temporal clamping:
        // - at rest: wide soft bounds so single-frame probe noise never pumps or resets converged history
        // - in motion: tighter bounds prevent ghosting while the dual-scale spatial filter keeps frame 1 smooth
        float motion_t = saturate((vel_px - 0.5f) / 12.0f);

        // suppress isolated single-frame spikes in the current sample against converged history at rest
        float3 cur_sample = smoothed;
        if (prev_age >= 6.0f && motion_t < 0.25f)
        {
            float3 cur_lo = prev_rgb * 0.45f - 0.03f;
            float3 cur_hi = prev_rgb * 1.85f + 0.08f;
            cur_sample    = lerp(cur_sample, clamp(cur_sample, max(cur_lo, 0.0f), cur_hi), 0.75f);
        }

        float3 wide_margin  = max(sigma * 6.0f, max(mean, prev_rgb) * 1.25f + 0.20f);
        float3 tight_margin = max(sigma * 2.5f, mean * 0.45f + 0.05f);
        float3 clamp_margin = lerp(wide_margin, tight_margin, motion_t);
        float3 clamped_prev = clamp(prev_rgb, max(mean - clamp_margin, 0.0f), mean + clamp_margin);

        float max_age = lerp(k_max_history_frames, 24.0f, motion_t);
        history_len   = min(prev_age + 1.0f, max_age);
        float alpha   = max(rcp(history_len), lerp(0.012f, 0.08f, motion_t));

        result = lerp(clamped_prev, cur_sample, alpha);
    }
    else
    {
        // freshly disoccluded pixel: dual-scale bilateral filter keeps it smooth on frame 1
        result      = smoothed;
        history_len = 1.0f;
    }

    tex_uav[thread_id.xy] = validate_output(float4(max(result, 0.0f), history_len));
}
