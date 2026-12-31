/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_RT_GI
//= INCLUDES ==================
#include "common.hlsl"
#include "rt_gi_common.hlsl"
//=============================

// tex                 = rt_gi_raw (current frame integrated indirect irradiance)
// tex2                = rt_gi_history_prev (previous frame temporally accumulated irradiance, a = sample count)
// tex3                = gbuffer_depth_previous
// tex_normal_previous = gbuffer_normal_previous (t87)
// tex_uav             = rt_gi_history_curr

static const float k_max_history_frames = 64.0f;

float2 rt_gi_velocity_uv(uint2 pixel)
{
    float2 velocity_ndc = get_velocity_uv(pixel);
    return (buffer_frame.taa_jitter_previous - buffer_frame.taa_jitter_current - velocity_ndc) * float2(0.5f, -0.5f);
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
    float  cam_dist      = length(pos - get_camera_position());
    uint2  normal_packed = tex_normal[thread_id.xy];
    bool   leaf          = rt_gi_leaf(normal_packed);
    float3 guide_n       = rt_gi_guide(normal_packed);
    float3 view_dir      = normalize(get_camera_position() - pos);
    if (dot(guide_n, view_dir) < 0.0f)
    {
        guide_n = -guide_n;
    }
    float n_dot_v = saturate(dot(guide_n, view_dir));

    // deterministic 8-tap geometry-guided 3x3 spatial gather (no odd/even frame oscillation):
    // yields ~36 effective stratified visibility rays per pixel on frame 1 so moving shadows can clear fast without boiling
    float3 smooth_sum = current_raw.rgb;
    float  smooth_w   = 1.0f;
    float3 m1         = current_raw.rgb;
    float3 m2         = current_raw.rgb * current_raw.rgb;
    float  stat_count = 1.0f;

    float plane_tol     = max(0.02f, cam_dist * (leaf ? 0.023f : 0.012f));
    float inv_plane_tol = rcp(plane_tol);

    static const int2 k_gather_8[8] =
    {
        int2( 0, -1), int2(-1,  0), int2( 1,  0), int2( 0,  1),
        int2(-2, -2), int2( 2, -2), int2(-2,  2), int2( 2,  2)
    };

    [unroll]
    for (uint ti = 0u; ti < 8u; ti++)
    {
        int2  np = clamp(int2(thread_id.xy) + k_gather_8[ti], int2(0, 0), int2(active_res) - 1);
        float nd = tex_depth.Load(int3(np, 0)).r;
        if (nd <= 0.0f)
            continue;

        uint2  npack = tex_normal[uint2(np)];
        if (leaf != rt_gi_leaf(npack))
            continue;
        float3 nn = rt_gi_guide(npack);
        if (dot(nn, view_dir) < 0.0f)
        {
            nn = -nn;
        }
        float ndot = dot(guide_n, nn);
        if (ndot <= (leaf ? 0.50f : 0.78f))
            continue;

        float2 nuv       = (float2(np) + 0.5f) / resolution;
        float3 npos      = get_position(nd, render_uv_to_screen_uv(nuv));
        float  plane_err = max(abs(dot(npos - pos, guide_n)), abs(dot(npos - pos, nn)));
        float  w_plane   = exp2(-plane_err * inv_plane_tol);
        float  n2        = ndot * ndot;
        float  n4        = n2 * n2;
        float  w_normal  = leaf ? n2 : n4 * n4 * n2;
        float  w_spatial = (ti < 4u) ? 0.90f : 0.65f;
        float  w         = w_plane * w_normal * w_spatial;

        if (w > 0.04f)
        {
            float3 c = tex[uint2(np)].rgb;
            smooth_sum += c * w;
            smooth_w   += w;
            m1         += c;
            m2         += c * c;
            stat_count += 1.0f;
        }
    }

    float3 cur_smoothed = smooth_sum / smooth_w;
    float3 mean         = m1 / stat_count;
    float3 variance     = max(m2 / stat_count - mean * mean, 0.0f);
    float3 sigma        = sqrt(variance);

    // hybrid static-matrix + dynamic-velocity reprojection (exact for world-static geometry, tracks moving objects)
    float3 prev_cam        = rt_gi_camera_previous(screen_uv, depth);
    float2 vel_matrix      = prev_cam.xy - screen_uv;
    float2 vel_buffer      = rt_gi_velocity_uv(thread_id.xy);
    float  vel_disagree_px = length((vel_buffer - vel_matrix) * float2(active_res));
    float  dyn_blend       = smoothstep(0.6f, 1.8f, vel_disagree_px);
    // The velocity buffer includes wind deformation. Follow even subpixel
    // motion on leaf cards without treating it as a lighting transition.
    float object_prev_z = abs(tex_velocity[thread_id.xy].w);
    bool valid_motion = object_prev_z > 0.0f && object_prev_z < FLT_MAX_16U;
    float2 velocity = leaf && valid_motion ? vel_buffer : lerp(vel_matrix, vel_buffer, dyn_blend);
    float2 prev_screen_uv  = screen_uv + velocity;
    float2 jitter_delta_uv = (buffer_frame.taa_jitter_previous - buffer_frame.taa_jitter_current) * float2(0.5f, -0.5f);
    float  vel_px          = length((velocity - jitter_delta_uv) * float2(active_res));

    // 2x2 bilinear bilateral history fetch
    float3 hist_color = 0.0f;
    float  hist_age   = 0.0f;
    float  hist_wsum  = 0.0f;

    float  uv_margin       = vel_px < 0.25f ? 0.005f : 0.0f;
    bool   in_prev_bounds  = all(prev_screen_uv >= -uv_margin) && all(prev_screen_uv <= 1.0f + uv_margin);
    float2 clamped_prev_uv = saturate(prev_screen_uv);

    // stationary exact-pixel lock prevents sub-pixel TAA jitter bilinear swimming across frames
    bool stationary_lock = history_valid && !leaf && vel_px < 0.15f && dyn_blend < 0.05f &&
        buffer_frame.resolution_scale == buffer_frame.resolution_scale_previous;
    if (stationary_lock)
    {
        float pd = tex3.Load(int3(thread_id.xy, 0)).r;
        float4 hs = tex2.Load(int3(thread_id.xy, 0));
        if (pd > 0.0f && !any(isnan(hs)) && !any(isinf(hs)) && hs.a > 0.0f)
        {
            float pz         = linearize_depth(pd);
            float expected_z = linearize_depth(saturate(prev_cam.z));
            float rel_err    = abs(expected_z - pz) / max(expected_z, 0.1f);
            uint2  prev_npack = tex_normal_previous[thread_id.xy];
            float3 prev_n     = rt_gi_guide(prev_npack);
            if (dot(prev_n, view_dir) < 0.0f)
            {
                prev_n = -prev_n;
            }
            if (!rt_gi_leaf(prev_npack) && rel_err <= 0.08f && dot(guide_n, prev_n) >= 0.80f)
            {
                hist_color = hs.rgb;
                hist_age   = hs.a;
                hist_wsum  = 1.0f;
            }
        }
    }

    if (hist_wsum <= 1e-4f && history_valid && in_prev_bounds)
    {
        float2 prev_active_res = max(floor(resolution * buffer_frame.resolution_scale_previous), float2(1.0f, 1.0f));
        float2 prev_fpx        = clamped_prev_uv * prev_active_res - 0.5f;
        int2   prev_base       = int2(floor(prev_fpx));
        float2 frac_px         = saturate(prev_fpx - float2(prev_base));

        float expected_z    = ((leaf || dyn_blend > 0.5f) && valid_motion)
            ? object_prev_z
            : linearize_depth(saturate(prev_cam.z));

        // generous grazing tolerance so flat floors at oblique angles never drop history during camera motion
        float grazing_tol = leaf ? 0.038f : 0.06f + (1.0f - n_dot_v) * 0.14f + saturate(vel_px / 48.0f) * 0.04f;

        [unroll]
        for (int by = 0; by <= 1; by++)
        {
            [unroll]
            for (int bx = 0; bx <= 1; bx++)
            {
                int2 tap_px = clamp(prev_base + int2(bx, by), int2(0, 0), int2(prev_active_res) - 1);

                float pd = tex3.Load(int3(tap_px, 0)).r;
                if (pd <= 0.0f)
                    continue;

                float pz      = linearize_depth(pd);
                float rel_err = abs(expected_z - pz) / max(expected_z, 0.1f);
                if (rel_err > grazing_tol)
                    continue;

                uint2  prev_npack = tex_normal_previous[uint2(tap_px)];
                if (leaf != rt_gi_leaf(prev_npack))
                    continue;
                float3 prev_n = rt_gi_guide(prev_npack);
                if (dot(prev_n, view_dir) < 0.0f)
                {
                    prev_n = -prev_n;
                }
                float ndot_prev = dot(guide_n, prev_n);
                if (ndot_prev < (leaf ? 0.5f : 0.65f))
                    continue;

                float4 hs = tex2.Load(int3(tap_px, 0));
                if (any(isnan(hs)) || any(isinf(hs)) || hs.a <= 0.0f)
                    continue;

                float w_bi  = (bx == 0 ? (1.0f - frac_px.x) : frac_px.x) * (by == 0 ? (1.0f - frac_px.y) : frac_px.y);
                float w_z   = 1.0f - smoothstep(grazing_tol * 0.35f, grazing_tol, rel_err);
                float w_n   = smoothstep(leaf ? 0.50f : 0.65f, 0.92f, ndot_prev);
                float w_tap = w_bi * max(w_z * w_n, 1e-3f);

                hist_color += hs.rgb * w_tap;
                hist_age   += hs.a * w_tap;
                hist_wsum  += w_tap;
            }
        }

        // A jittered leaf can miss all four taps. Search around the predicted
        // previous position, retaining the depth, class and orientation tests.
        if (hist_wsum <= 1e-4f && (leaf || (vel_px < 0.35f && dyn_blend < 0.10f)))
        {
            [loop]
            for (int sy = -1; sy <= 1; sy++)
            {
                [loop]
                for (int sx = -1; sx <= 1; sx++)
                {
                    if (sx == 0 && sy == 0)
                        continue;
                    int2  tap_px = clamp(int2(round(prev_fpx)) + int2(sx, sy), int2(0, 0), int2(prev_active_res) - 1);
                    float pd     = tex3.Load(int3(tap_px, 0)).r;
                    if (pd <= 0.0f)
                        continue;
                    float pz      = linearize_depth(pd);
                    float rel_err = abs(expected_z - pz) / max(expected_z, 0.1f);
                    if (rel_err > grazing_tol)
                        continue;
                    uint2  prev_npack = tex_normal_previous[uint2(tap_px)];
                    if (leaf != rt_gi_leaf(prev_npack))
                        continue;
                    float3 prev_n = rt_gi_guide(prev_npack);
                    if (dot(prev_n, view_dir) < 0.0f)
                    {
                        prev_n = -prev_n;
                    }
                    float ndot_prev = dot(guide_n, prev_n);
                    if (ndot_prev < 0.72f)
                        continue;
                    float4 hs = tex2.Load(int3(tap_px, 0));
                    if (any(isnan(hs)) || any(isinf(hs)) || hs.a <= 0.0f)
                        continue;
                    float w_tap = (1.0f - smoothstep(grazing_tol * 0.35f, grazing_tol, rel_err)) * smoothstep(0.72f, 0.95f, ndot_prev);
                    if (w_tap > 1e-3f)
                    {
                        hist_color += hs.rgb * w_tap;
                        hist_age   += hs.a * w_tap;
                        hist_wsum  += w_tap;
                    }
                }
            }
        }
    }

    float3 result;
    float  history_len;
    if (hist_wsum > 1e-4f)
    {
        float3 prev_rgb = hist_color / hist_wsum;
        float  prev_age = hist_age / hist_wsum;

        // detect genuine lighting transitions (e.g. moving car shadow sweeping across static asphalt) without
        // letting indoor contact-AO or single-probe emitter variance constantly flush history on stationary surfaces
        float paper_white  = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
        float prev_luma    = luminance(prev_rgb);
        float cur_luma     = luminance(cur_smoothed);
        float rel_change   = abs(prev_luma - cur_luma) / max(max(prev_luma, cur_luma), paper_white * 0.08f);
        float motion_t     = saturate((vel_px - 2.0f) / 12.0f);
        // A camera pan also moves trunks and branches across the screen. A
        // good camera reprojection is stronger evidence than pixel speed.
        float support = saturate(hist_wsum);

        // Matrix disagreement selects the object's motion vector. Once that
        // vector finds matching geometry it need not force a lighting reset.
        float stability        = leaf ? 0.0f : rt_gi_surface_stability(vel_px, depth, object_prev_z) * support;
        // Hands and wheels exceed the stable range, but matching depth and normal
        // at the end of their own motion vector still identifies the same surface.
        float tracked          = !leaf && valid_motion ? 0.92f * smoothstep(0.35f, 0.85f, support) : 0.0f;
        float dynamic_response = dyn_blend * (1.0f - max(0.99f * stability, tracked));
        float is_static_px = (1.0f - motion_t * (1.0f - 0.8f * support)) * (1.0f - dynamic_response);
        float react_lo     = lerp(0.14f, 0.55f, is_static_px);
        float react_hi     = lerp(0.40f, 1.05f, is_static_px);
        // The probes behind a surface that rides with the camera are already averaged, so a smaller step in
        // them is a real change, a car entering a tunnel for example.
        float rides        = leaf ? 0.0f : dyn_blend * stability;
        react_lo           = lerp(react_lo, 0.08f, rides);
        react_hi           = lerp(react_hi, 0.35f, rides);
        float shadow_react = smoothstep(react_lo, react_hi, rel_change) * saturate((stat_count - 3.0f) * 0.35f);
        if (leaf)
        {
            // Thin surfaces frequently change probe support in a pan. Trust a
            // large exposure change only when nearby current samples agree.
            float agreement = 1.0f - smoothstep(0.18f, 0.65f, luminance(sigma) / max(cur_luma, paper_white * 0.05f));
            shadow_react *= smoothstep(0.36f, 0.85f, rel_change) * agreement * saturate(current_raw.a);
        }

        // prefilter fresh disocclusions, moving objects, fast-scrolling surfaces, and active shadow transitions
        float  prefilter_w  = max(saturate(1.0f - (prev_age - 1.0f) / 6.0f), max(max(dyn_blend * 0.80f, shadow_react * 0.85f), motion_t * 0.65f));
        float3 cur_sample   = leaf ? cur_smoothed : lerp(current_raw.rgb, cur_smoothed, prefilter_w);
        float3 tight_bound  = max(sigma * 1.6f, mean * 0.18f + paper_white * 0.025f);
        float3 loose_bound  = max(sigma * 2.5f, mean * 0.35f + paper_white * 0.045f);
        float3 dyn_bound    = lerp(loose_bound, tight_bound, shadow_react);
        float3 dyn_clamped  = clamp(prev_rgb, max(mean - dyn_bound, 0.0f), mean + dyn_bound);
        float3 clamped_prev = lerp(prev_rgb, dyn_clamped, leaf ? shadow_react : max(dynamic_response, shadow_react * (1.0f - 0.80f * is_static_px)));

        // Light on a surface does not change because the camera moves. When reprojection finds the same
        // surface its history is as good as a parked one, so only poor matches shorten it.
        float matched        = smoothstep(0.15f, 0.65f, support);
        float static_max_age = lerp(k_max_history_frames, lerp(6.0f, 48.0f, matched), motion_t);
        float static_alpha   = lerp(0.018f, lerp(0.28f, 0.026f, matched), motion_t);
        float responsive     = max(dynamic_response, shadow_react * lerp(1.0f, lerp(0.15f, 0.7f, rides), is_static_px));
        if (leaf)
        {
            // Only reached for geometrically validated history. Keep wind and
            // camera motion separate from disocclusions and real light changes.
            static_max_age = lerp(44.0f, 18.0f, motion_t);
            static_alpha   = lerp(0.024f, 0.075f, motion_t) * lerp(0.7f, 1.0f, saturate(current_raw.a));
            responsive     = shadow_react;
        }
        float max_age        = lerp(static_max_age, 2.5f, responsive);
        history_len          = min(prev_age + 1.0f, max_age);
        float alpha          = max(rcp(history_len), lerp(static_alpha, 0.65f, responsive));

        result = lerp(clamped_prev, cur_sample, alpha);
    }
    else
    {
        // freshly disoccluded pixel: wide bilateral clean so frame 1 is immediately smooth without bleeding across geometry
        float3 disocc_sum  = smooth_sum;
        float  disocc_wsum = smooth_w;
        static const int2 k_disocc_taps[8] =
        {
            int2(-8, -8), int2( 0, -8), int2( 8, -8),
            int2(-8,  0),               int2( 8,  0),
            int2(-8,  8), int2( 0,  8), int2( 8,  8)
        };
        [loop]
        for (uint di = 0u; di < 8u; di++)
        {
            int2  np = clamp(int2(thread_id.xy) + k_disocc_taps[di], int2(0, 0), int2(active_res) - 1);
            float nd = tex_depth.Load(int3(np, 0)).r;
            if (nd <= 0.0f)
                continue;
            uint2  npack = tex_normal[uint2(np)];
            if (leaf != rt_gi_leaf(npack))
                continue;
            float3 nn = rt_gi_guide(npack);
            if (dot(nn, view_dir) < 0.0f)
            {
                nn = -nn;
            }
            float ndot = dot(guide_n, nn);
            if (ndot <= 0.78f)
                continue;
            float2 nuv       = (float2(np) + 0.5f) / resolution;
            float3 npos      = get_position(nd, render_uv_to_screen_uv(nuv));
            float  plane_err = max(abs(dot(npos - pos, guide_n)), abs(dot(npos - pos, nn)));
            float  w         = exp2(-plane_err * rcp(plane_tol)) * pow(saturate(ndot), 10.0f) * 0.45f;
            if (w > 0.04f)
            {
                disocc_sum  += tex[uint2(np)].rgb * w;
                disocc_wsum += w;
            }
        }
        result      = disocc_sum / max(disocc_wsum, 1e-4f);
        history_len = 1.0f;
    }

    tex_uav[thread_id.xy] = validate_output(float4(max(result, 0.0f), history_len));
}
