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

// post-temporal geometry-guided a-trous wavelet spatial denoiser for screen-probe rt gi
// reads the temporally accumulated irradiance without modifying the temporal history buffer itself,
// so history never smears over frames while probe-scale variance is eliminated cleanly without oily edge-locking
// tex     = input irradiance (rgb = irradiance, a = temporal history age)
// tex_uav = denoised output (rgb = irradiance, a = temporal history age)

// Each 8x8 group shares irradiance and reconstructed guides for steps 1, 2 and 4.
// Preserve the unflipped normal: each center orients its taps with its own view vector.
struct RtGiDenoiseGuide
{
    float3 position;
    float3 normal;
    float4 irradiance;
    // Zero for sky. A tap must match both the surface class and the center.
    uint   surface;
};

// The largest filter is a cross. Its bottom four rows only use columns 4..11,
// which fit in the unused corners of the top four rows by toggling bit 3 of x.
// The two square filters fit in the first twelve rows without wrapping.
groupshared RtGiDenoiseGuide gs_guides[12][16];

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint3 local_id : SV_GroupThreadID)
{
    float2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    uint2 active_res = max(uint2(floor(resolution * buffer_frame.resolution_scale)), uint2(1u, 1u));
    int step_size = clamp(int(pass_uint(pass_rt_gi::phase)), 1, 4);
    int2 center   = int2(local_id.xy) + step_size;
    int2 origin   = int2(thread_id.xy) - center;

    // Distribute the 10x10 square, 12x12 square or 16x16 cross over 64 lanes.
    uint count = step_size == 1 ? 100u : (step_size == 2 ? 144u : 192u);
    [loop]
    for (uint i = local_id.y * 8u + local_id.x; i < count; i += 64u)
    {
        uint x = step_size == 1 ? i % 10u : (step_size == 2 ? i % 12u : i % 16u);
        uint y = step_size == 1 ? i / 10u : (step_size == 2 ? i / 12u : i / 16u);
        bool bottom = step_size == 4 && y < 4u && (x < 4u || x >= 12u);
        int2 offset = bottom ? int2(x ^ 8u, y + 12u) : int2(x, y);
        int2 p = clamp(origin + offset, int2(0, 0), int2(active_res) - 1);
        float depth = tex_depth.Load(int3(p, 0)).r;
        if (depth > 0.0f)
        {
            float2 uv  = (float2(p) + 0.5f) / resolution;
            uint2 bits = tex_normal[uint2(p)];
            gs_guides[y][x].irradiance = tex[uint2(p)];
            gs_guides[y][x].surface    = rt_gi_leaf(bits) ? 2u : 1u;
            gs_guides[y][x].position   = get_position(depth, render_uv_to_screen_uv(uv));
            gs_guides[y][x].normal     = rt_gi_guide(bits);
        }
        else
            gs_guides[y][x].surface = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    if (any(thread_id.xy >= active_res))
        return;

    uint surface = gs_guides[center.y][center.x].surface;
    if (surface == 0u)
    {
        tex_uav[thread_id.xy] = 0.0f;
        return;
    }

    // multi-scale steps (1, 2, 4) cancel 1-px stochastic penumbra noise on pass 0 without smearing contact shadows
    float4 center_sample = gs_guides[center.y][center.x].irradiance;
    float3 center_rgb    = center_sample.rgb;
    float  center_age    = center_sample.a;

    float3 pos      = gs_guides[center.y][center.x].position;
    bool   leaf     = surface == 2u;
    float  cam_dist = length(pos - get_camera_position());
    float3 guide_n  = gs_guides[center.y][center.x].normal;
    float3 view_dir = get_camera_position() - pos; // only the sign of the dot product matters
    if (dot(guide_n, view_dir) < 0.0f)
    {
        guide_n = -guide_n;
    }

    // geometry-guided color stopping: generous on fresh/moving pixels (cancels stochastic noise without boiling)
    // and symmetric in luminance so dark occluded pixels never edge-lock into black salt-and-pepper speckles
    float center_luma = luminance(center_rgb);
    float plane_tol   = max(0.018f, cam_dist * (leaf ? 0.023f : 0.009f));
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
        int2 tap = center + k_offsets_8[i] * step_size;
        if (tap.y >= 12)
            tap = int2(tap.x ^ 8, tap.y - 12);
        if (surface != gs_guides[tap.y][tap.x].surface)
            continue;

        float3 nn = gs_guides[tap.y][tap.x].normal;
        if (dot(nn, view_dir) < 0.0f)
        {
            nn = -nn;
        }
        float ndot = dot(guide_n, nn);
        if (ndot <= (leaf ? 0.50f : 0.82f))
            continue;

        float3 npos       = gs_guides[tap.y][tap.x].position;
        float3 diff       = npos - pos;
        float  plane_err  = max(abs(dot(diff, guide_n)), abs(dot(diff, nn)));
        float  plane_cost = plane_err * inv_plane_tol;
        if (plane_cost > -log2(0.02f))
            continue;

        float3 nrgb      = gs_guides[tap.y][tap.x].irradiance.rgb;
        float  ref_luma  = max(center_luma, luminance(nrgb));
        float  phi_color = max(ref_luma * color_scale + color_floor, color_floor);
        float  n2        = ndot * ndot;
        float  n4        = n2 * n2;
        float  w_norm    = leaf ? n2 : n4 * n4 * n4 * n2;
        float  bilateral = exp2(-plane_cost - length(nrgb - center_rgb) * rcp(phi_color));
        float  w_diag    = (i >= 4u) ? 0.70f : 1.0f;
        float  w         = step_weight * w_diag * w_norm * bilateral;

        sum   += nrgb * w;
        w_sum += w;
    }

    tex_uav[thread_id.xy] = validate_output(float4(max(sum / w_sum, 0.0f), center_age));
}
