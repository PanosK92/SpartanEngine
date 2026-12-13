/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= includes =========
#include "common.hlsl"
//====================


/*------------------------------------------------------------------------------
    constants
------------------------------------------------------------------------------*/
// full frame 35mm sensor, focal length is derived from horizontal fov each frame
static const float SENSOR_WIDTH_MM  = 36.0f;
static const float SENSOR_HEIGHT_MM = 24.0f;

// blur parameters
static const float MAX_COC_RADIUS     = 24.0f; // maximum blur in pixels
static const float COC_CLAMP_FACTOR   = 0.85f; // prevent excessive blur
static const float IN_FOCUS_THRESHOLD = 0.4f;  // coc below this = sharp
static const int   SAMPLE_COUNT       = 32;    // bokeh quality
static const float GOLDEN_ANGLE       = 2.39996323f;
static const int   APERTURE_BLADES    = 6;     // hexagonal cinematic bokeh

// auto focus parameters
static const int   FOCUS_SAMPLES      = 32;    // depth samples for focus calculation
static const float FOCUS_REGION       = 0.06f; // screen fraction for focus area
static const float CENTER_WEIGHT_BIAS = 3.0f;  // prefer centre of screen for focus
static const float SUBJECT_TOLERANCE  = 1.08f; // lock onto the front feature of the subject so eyes/nose stay sharp at wide apertures
static const float FOCUS_ADAPT_SPEED  = 3.5f;  // cinematic focus pull, higher is snappier

// depth handling
static const float NEAR_SCALE         = 1.25f; // foreground blur emphasis
static const float FAR_SCALE          = 1.0f;  // background blur scale
static const float BG_LEAK_PREVENTION = 0.45f; // reduce background bleeding into foreground

// highlight preserving bokeh, keeps specular orbs alive in the blur
static const float HIGHLIGHT_THRESHOLD = 1.0f;
static const float HIGHLIGHT_GAIN      = 2.5f;

// derived constants
static const float COC_CLAMP_PIXELS = MAX_COC_RADIUS * COC_CLAMP_FACTOR;
static const float INV_SCATTER_NORM = 1.0f / (MAX_COC_RADIUS * 0.3f);
static const float BLADE_ANGLE      = PI2 / (float)APERTURE_BLADES;

/*------------------------------------------------------------------------------
    lens constants computed once per group then read by every thread
------------------------------------------------------------------------------*/
struct lens_t
{
    float focus_distance; // s, focus distance in meters
    float coc_factor;     // aperture_diameter * f * pixels_per_meter / abs(s - f)
    float aperture_fstop; // used to blend circular vs polygonal bokeh
};

groupshared lens_t gs_lens;
static const uint group_size = THREAD_GROUP_COUNT_X * THREAD_GROUP_COUNT_Y;
groupshared float2 gs_depth_coc[group_size];
groupshared float4 gs_bokeh[group_size];

/*------------------------------------------------------------------------------
    fast signed coc using precomputed lens factor
    sign is negative for foreground (d < s) and positive for background (d > s)
------------------------------------------------------------------------------*/
float compute_coc_signed(float depth, lens_t lens)
{
    // In reverse Z, reciprocal view depth is affine in hardware depth.
    // Keep depth comparisons and gathers in that space throughout the kernel.
    float inv_depth = lerp(rcp(buffer_frame.camera_far), rcp(buffer_frame.camera_near), depth);
    float coc = (1.0f - lens.focus_distance * min(inv_depth, 100.0f)) * lens.coc_factor;
    return clamp(coc * (coc < 0.0f ? NEAR_SCALE : FAR_SCALE), -COC_CLAMP_PIXELS, COC_CLAMP_PIXELS);
}

/*------------------------------------------------------------------------------
    auto focus, locks onto the nearest subject near the screen centre

    a weighted average of the sampled depths is a poor estimator, a thin subject
    like a bottle or a pole only covers a few of the samples so the far background
    dominates the average and the subject itself ends up out of focus, which is
    also why zooming in used to fix it

    instead the sky is discarded, the nearest remaining hit is taken as the
    subject, and everything within SUBJECT_TOLERANCE of it is averaged, a lone
    sample is not trusted on its own so it falls back to the next nearest
    cluster, this is what a camera does when it focuses on what is in front of it
------------------------------------------------------------------------------*/
float focus_sample_weight(int i)
{
    float t = (float)i / (float)(FOCUS_SAMPLES - 1);
    return exp(-t * CENTER_WEIGHT_BIAS);
}

float compute_focus_distance()
{
    const float2 center = float2(0.5f, 0.5f);

    // anything at or past the far plane is sky or an empty background, it must never
    // pull focus, otherwise a subject against the sky is always defocused
    const float sky_depth = max(buffer_frame.camera_far * 0.99f, 1.0f);

    float depths[FOCUS_SAMPLES];
    float nearest  = sky_depth;
    float any_sum  = 0.0f;
    float any_wsum = 0.0f;

    [unroll]
    for (int i = 0; i < FOCUS_SAMPLES; i++)
    {
        float t      = (float)i / (float)(FOCUS_SAMPLES - 1);
        float angle  = i * GOLDEN_ANGLE;
        float radius = sqrt(t) * FOCUS_REGION;

        float sin_a, cos_a;
        sincos(angle, sin_a, cos_a);
        float2 uv = center + float2(cos_a, sin_a) * radius;

        float depth = get_linear_depth(uv * get_render_uv_scale());
        depths[i]   = depth;

        if (depth < sky_depth)
        {
            float w   = focus_sample_weight(i);
            nearest   = min(nearest, depth);
            any_sum  += depth * w;
            any_wsum += w;
        }
    }

    // the whole focus region is sky, focus far so nothing gets blurred
    if (any_wsum <= FLT_MIN)
        return sky_depth;

    // the nearest hit and everything close behind it are one subject, a single isolated
    // sample is treated as noise instead so a stray thin edge cannot grab focus
    float near_limit = nearest * SUBJECT_TOLERANCE;
    float near_sum   = 0.0f;
    float near_wsum  = 0.0f;
    int   near_count = 0;
    float next_near  = sky_depth;

    [unroll]
    for (int j = 0; j < FOCUS_SAMPLES; j++)
    {
        if (depths[j] >= sky_depth)
            continue;

        if (depths[j] <= near_limit)
        {
            float w     = focus_sample_weight(j);
            near_sum   += depths[j] * w;
            near_wsum  += w;
            near_count += 1;
        }
        else
        {
            next_near = min(next_near, depths[j]);
        }
    }

    if (near_count >= 2)
        return near_sum / near_wsum;

    // the nearest hit stood alone, fall back to the cluster behind it
    float second_limit = next_near * SUBJECT_TOLERANCE;
    float second_sum   = 0.0f;
    float second_wsum  = 0.0f;

    [unroll]
    for (int k = 0; k < FOCUS_SAMPLES; k++)
    {
        if (depths[k] >= sky_depth || depths[k] <= near_limit || depths[k] > second_limit)
            continue;

        float w      = focus_sample_weight(k);
        second_sum  += depths[k] * w;
        second_wsum += w;
    }

    if (second_wsum > FLT_MIN)
        return second_sum / second_wsum;

    // a single non sky sample in the whole region, trust it
    return any_sum / any_wsum;
}

/*------------------------------------------------------------------------------
    smooth the raw focus target toward a cinematic focus pull
------------------------------------------------------------------------------*/
float smooth_focus_distance(float target_distance)
{
    float prev = tex2.Load(int3(0, 0, 0)).r;
    if (isnan(prev) || prev <= 0.0f)
        return target_distance;

    // pull nearer a touch faster, matches how real lenses and eyes settle
    float speed = target_distance < prev ? FOCUS_ADAPT_SPEED * 1.6f : FOCUS_ADAPT_SPEED;
    float alpha = 1.0f - exp(-speed * buffer_frame.delta_time_real);
    return lerp(prev, target_distance, alpha);
}

/*------------------------------------------------------------------------------
    map a unit disk sample onto a polygonal aperture
    wide open stays round, stopping down reveals blade shape
------------------------------------------------------------------------------*/
float aperture_sample_radius(float t, float2 direction, float aperture_fstop)
{
    float r = sqrt(t);

    // Hexagon face normals are at 30, 90, 150 degrees and their opposites.
    float2 axis = abs(direction);
    float cos_half = cos(BLADE_ANGLE * 0.5f);
    float poly_r = cos_half / max(axis.y, cos_half * axis.x + 0.5f * axis.y);

    // f/1.4 ~ circular, f/8+ ~ clear hexagon
    float poly_amount = saturate((aperture_fstop - 1.4f) / 6.5f);
    r *= lerp(1.0f, poly_r, poly_amount * 0.9f);

    return r;
}

/*------------------------------------------------------------------------------
    nearest depth of the four texels around a point
    the color of a silhouette is antialiased into pixels whose depth already is the
    background, reading the nearest depth keeps those pixels with the subject, a
    blurred background then neither picks them up nor blurs the edge away
------------------------------------------------------------------------------*/
float get_nearest_depth(float2 uv)
{
    float4 depths = tex_depth.GatherRed(samplers[sampler_point_clamp], uv * get_render_uv_scale());
    return max(max(depths.x, depths.y), max(depths.z, depths.w)); // reverse z, the largest is the nearest
}

/*------------------------------------------------------------------------------
    main bokeh blur with gather sampling
------------------------------------------------------------------------------*/
float4 bokeh_gather(float2 uv, float center_coc, float center_depth, lens_t lens, float2 texel_size, float2 render_texel_size, float max_mip, uint2 pattern_pixel, uint stratum, uint stride, int tap_count)
{
    float blur_radius = abs(center_coc);

    // Keep the centre sample's share of the kernel constant as the tap budget changes.
    float  weight_sum = float(tap_count) / float(SAMPLE_COUNT * stride);
    float3 color_sum  = tex.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0).rgb * weight_sum;

    bool center_is_fg = center_coc < 0.0f;

    // dof runs after taa, so nothing resolves a rotation that changes per frame, it must stay fixed in screen space
    float angle      = noise_blue(float2(pattern_pixel), false) * PI2;

    float inv_taps = rcp(float(tap_count));
    [loop]
    for (int i = int(stratum); i < tap_count; i += int(stride))
    {
        float t = (float)(i + 1) * inv_taps;
        float2 dir;
        sincos(angle + (i + 1) * GOLDEN_ANGLE, dir.y, dir.x);
        float r = aperture_sample_radius(t, dir, lens.aperture_fstop) * blur_radius;

        float2 offset    = dir * r * texel_size;
        float2 sample_uv = uv + offset;

        if (!is_valid_uv(sample_uv))
            continue;

        // temporal upsampling reconstructs silhouettes up to ~1.5 render texels outside the depth buffer,
        // probe both the sample and a render-texel step further along the tap so antialiased rim pixels keep foreground depth
        float  depth_at_tap = get_nearest_depth(sample_uv);
        float  depth_pushed = get_nearest_depth(sample_uv + dir * render_texel_size * 1.5f);
        float  sample_depth = max(depth_at_tap, depth_pushed);
        float  sample_coc   = compute_coc_signed(sample_depth, lens);
        float  abs_sample_coc = abs(sample_coc);

        // a sample in front of this pixel only reaches it through its own blur, borrowing this pixel's radius
        // smears a sharp subject over the defocused background behind it as a halo around its silhouette
        float effective_coc = sample_depth > center_depth ? abs_sample_coc : max(abs_sample_coc, blur_radius);
        float coverage      = saturate(1.0f - r / max(effective_coc, FLT_MIN));
        float depth_weight  = (sample_depth < center_depth && center_is_fg) ? BG_LEAK_PREVENTION : 1.0f;
        float scatter       = lerp(0.35f, 1.0f, saturate(abs_sample_coc * INV_SCATTER_NORM));

        // select the prefiltered mip whose texel footprint matches the per-sample disc spacing so thin rim highlights blur smoothly,
        // clamping the mip whenever a sharper foreground silhouette sits inside that mip texel's footprint so sharp subjects never bleed into the background
        float  sample_mip = clamp(log2(max(effective_coc * 0.35f, 1.0f)), 0.0f, max_mip);
        if (sample_mip > 0.0f && (sample_coc > 0.0f || effective_coc > abs_sample_coc))
        {
            float2 mip_reach  = exp2(sample_mip) * texel_size;
            float  near_guard = max(
                max(get_nearest_depth(sample_uv + float2(mip_reach.x, 0.0f)), get_nearest_depth(sample_uv - float2(mip_reach.x, 0.0f))),
                max(get_nearest_depth(sample_uv + float2(0.0f, mip_reach.y)), get_nearest_depth(sample_uv - float2(0.0f, mip_reach.y)))
            );
            if (near_guard > sample_depth)
            {
                float guard_coc = abs(compute_coc_signed(near_guard, lens));
                sample_mip      = min(sample_mip, clamp(log2(max(guard_coc * 0.35f, 1.0f)), 0.0f, max_mip));
            }
        }
        float3 sample_color = tex.SampleLevel(samplers[sampler_trilinear_clamp], sample_uv, sample_mip).rgb;

        // keep bright specular energy so out of focus lights form soft orbs, damped at tiny coc to avoid edge fireflies
        float lum           = luminance(sample_color);
        float bokeh_boost   = saturate((abs_sample_coc - 1.5f) * 0.25f);
        float highlight     = 1.0f + HIGHLIGHT_GAIN * bokeh_boost * saturate((lum - HIGHLIGHT_THRESHOLD) * 0.25f);

        float w = coverage * depth_weight * scatter * highlight;

        color_sum  += sample_color * w;
        weight_sum += w;
    }

    return float4(color_sum, weight_sum);
}

/*------------------------------------------------------------------------------
    compute shader entry point
------------------------------------------------------------------------------*/
#ifdef DOF_FOCUS
// Every pixel group uses the same depth samples and previous focus. Resolve
// them once per view, retaining the existing focus pull and subject selection.
[numthreads(1, 1, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    float fov_h = max(buffer_frame.camera_fov, 0.01f);
    float f = (SENSOR_WIDTH_MM * 0.001f) * 0.5f / max(tan(fov_h * 0.5f), 1e-4f);
    float focus = pass_float(pass_depth_of_field::focus_distance);
    float s = max(focus > 0.0f ? focus : smooth_focus_distance(compute_focus_distance()), f + 0.01f);
    tex_uav2[uint2(0, 0)] = float4(s, s, s, 1.0f);
}
#else
[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint group_index : SV_GroupIndex)
{
    float2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);

    // one thread per group computes the lens constants and shares them with the rest
    if (group_index == 0)
    {
        float aperture_fstop = max(pass_float(pass_depth_of_field::aperture), 0.5f);

        // physical focal length from horizontal fov and full frame sensor width
        float fov_h    = max(buffer_frame.camera_fov, 0.01f);
        float f        = (SENSOR_WIDTH_MM * 0.001f) * 0.5f / max(tan(fov_h * 0.5f), 1e-4f);
        float aperture_diameter = f / aperture_fstop;
        float sensor_m          = SENSOR_HEIGHT_MM * 0.001f;
        float pixels_per_meter  = resolution.y / sensor_m;

        float s = tex2.Load(int3(0, 0, 0)).r;

        gs_lens.focus_distance = s;
        gs_lens.coc_factor     = (aperture_diameter * f * pixels_per_meter) / (abs(s - f) + FLT_MIN);
        gs_lens.aperture_fstop = aperture_fstop;

    }
    GroupMemoryBarrierWithGroupSync();

    uint2 pixel = min(thread_id.xy, uint2(resolution) - 1u);
    lens_t lens              = gs_lens;
    float2 uv                = (pixel + 0.5f) / resolution;
    float2 render_texel_size = 1.0f / max(get_render_resolution_active(), float2(1.0f, 1.0f));
    float2 depth_half        = 0.5f * render_texel_size;
    float  depth             = max(
        max(get_nearest_depth(uv - depth_half), get_nearest_depth(uv + depth_half)),
        max(get_nearest_depth(uv + float2(depth_half.x, -depth_half.y)), get_nearest_depth(uv + float2(-depth_half.x, depth_half.y)))
    );
    float  coc         = compute_coc_signed(depth, lens);
    float  blur_radius = abs(coc);

    // A broad defocus kernel varies slowly across a 2x2 footprint. Distribute its
    // strata across those pixels only when they agree on both depth and signed CoC.
    gs_depth_coc[group_index] = float2(linearize_depth(depth), coc);
    GroupMemoryBarrierWithGroupSync();
    uint quad_base = group_index & ~(THREAD_GROUP_COUNT_X | 1u);
    float2 lo = gs_depth_coc[quad_base];
    float2 hi = lo;
    [unroll]
    for (uint lane = 1u; lane < 4u; ++lane)
    {
        float2 guide = gs_depth_coc[quad_base + (lane & 1u) + (lane >> 1u) * THREAD_GROUP_COUNT_X];
        lo = min(lo, guide);
        hi = max(hi, guide);
    }
    bool share = (lo.y >= 5.0f || hi.y <= -5.0f) && hi.y - lo.y < 0.5f && hi.x <= lo.x * 1.02f;
    float pattern_radius = share ? max(abs(lo.y), abs(hi.y)) : blur_radius;
    int tap_count = clamp(int(ceil(pattern_radius * 1.5f)), 4, SAMPLE_COUNT);
    uint lane_id = (thread_id.x & 1u) + 2u * (thread_id.y & 1u);
    float4 gathered = 0.0f;
    if (blur_radius >= IN_FOCUS_THRESHOLD)
    {
        uint tex_w, tex_h, tex_mips;
        tex.GetDimensions(0, tex_w, tex_h, tex_mips);
        gathered = bokeh_gather(uv, coc, depth, lens, 1.0f / resolution, render_texel_size,
            float(tex_mips - 1u), share ? pixel >> 1u : pixel, share ? lane_id : 0u, share ? 4u : 1u, tap_count);
    }
    gs_bokeh[group_index] = gathered;
    GroupMemoryBarrierWithGroupSync();
    if (any(thread_id.xy >= uint2(resolution)))
        return;
    if (share)
    {
        gathered = gs_bokeh[quad_base] + gs_bokeh[quad_base + 1u]
                 + gs_bokeh[quad_base + THREAD_GROUP_COUNT_X] + gs_bokeh[quad_base + THREAD_GROUP_COUNT_X + 1u];
    }
    float4 original = tex[pixel];
    float3 blurred = gathered.rgb / max(gathered.a, FLT_MIN);
    // soft transition out of the sharp plane, then full cinematic blur
    float  blend  = smoothstep(IN_FOCUS_THRESHOLD, IN_FOCUS_THRESHOLD + 1.75f, blur_radius);
    float3 result = lerp(original.rgb, blurred, blend);

    tex_uav[thread_id.xy] = float4(result, original.a);
}
#endif
