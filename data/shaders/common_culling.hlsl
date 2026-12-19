/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_CULLING
#define SPARTAN_COMMON_CULLING
#include "common_vegetation.hlsl"

// Spread a large mesh across multiple workgroups when there are few instance batches.
static const uint meshlet_cull_group_size = 32u;
static const uint meshlet_cull_rows = 64u;
static const uint survivor_split_draw = 0x80000000u;

// shared gpu culling primitives, the hi-z helpers take the hi-z texture as a parameter so the meshlet cull
// can pass its occluder hi-z (tex) and grass populate can pass the same occluder hi-z on a different slot (tex2)

// Conservative envelope for tree rotations (under 9 degrees combined) and
// centimetre leaf detail. Includes distance from the root for canopy-only bounds.
float tree_wind_cull_padding(float3 center, float radius, float3 root)
{
    float sway = (length(center - root) + radius) * 0.16f + 0.05f;
    return sway + vegetation_blocker_padding(center, radius + sway);
}

// extracts the four side planes of the camera frustum from view_projection in world space
// only the side planes are used, near is unreliable on jittered projections and far is at infinity for reverse-z
// row-vector convention places the camera world-space planes on the columns of view_projection
void get_frustum_side_planes(out float4 plane_l, out float4 plane_r, out float4 plane_b, out float4 plane_t)
{
    matrix vp = buffer_frame.view_projection;
    plane_l = float4(vp._m00 + vp._m03, vp._m10 + vp._m13, vp._m20 + vp._m23, vp._m30 + vp._m33);
    plane_r = float4(vp._m03 - vp._m00, vp._m13 - vp._m10, vp._m23 - vp._m20, vp._m33 - vp._m30);
    plane_b = float4(vp._m01 + vp._m03, vp._m11 + vp._m13, vp._m21 + vp._m23, vp._m31 + vp._m33);
    plane_t = float4(vp._m03 - vp._m01, vp._m13 - vp._m11, vp._m23 - vp._m21, vp._m33 - vp._m31);

    // normalize so the radius compare lives in world units, the planes get reused for every task in the wave so doing it once is fine
    plane_l /= max(length(plane_l.xyz), 1e-8f);
    plane_r /= max(length(plane_r.xyz), 1e-8f);
    plane_b /= max(length(plane_b.xyz), 1e-8f);
    plane_t /= max(length(plane_t.xyz), 1e-8f);
}

bool sphere_in_side_planes(float3 center, float radius, float4 plane_l, float4 plane_r, float4 plane_b, float4 plane_t)
{
    float dl = dot(plane_l.xyz, center) + plane_l.w;
    float dr = dot(plane_r.xyz, center) + plane_r.w;
    float db = dot(plane_b.xyz, center) + plane_b.w;
    float dt = dot(plane_t.xyz, center) + plane_t.w;
    float min_dist = min(min(dl, dr), min(db, dt));
    return min_dist >= -radius;
}

// Expand in base-level pixels before selecting a mip. Two levels finer than
// a four-tap test keeps small depth gaps outside the box from exposing whole
// trees. A span of four texels can touch five cells, including both endpoints.
bool hiz_box_visible(Texture2D hiz_tex, float2 min_uv, float2 max_uv, float max_mip_level, float closest_z, float depth_bias)
{
    uint width, height;
    hiz_tex.GetDimensions(width, height);
    float2 size = float2(width, height);
    float2 uv_scale = get_render_uv_scale();
    min_uv = clamp(min_uv * uv_scale - 1.0f / size, 0.0f, uv_scale);
    max_uv = clamp(max_uv * uv_scale + 1.0f / size, 0.0f, uv_scale);
    float2 size_px = (max_uv - min_uv) * size;
    uint mip = (uint)clamp(ceil(log2(max(max(size_px.x, size_px.y), 1.0f))) - 2.0f, 0.0f, max_mip_level);
    uint2 mip_size = max(uint2(width, height) >> mip, 1u);
    uint2 lo = min((uint2)(min_uv * mip_size), mip_size - 1u);
    uint2 hi = min((uint2)(max_uv * mip_size), mip_size - 1u);
    // If precision or a truncated mip chain exceeds that bound, keep the object.
    if (any(hi - lo > 4u))
        return closest_z >= 0.0f - depth_bias;

    // Five adjacent texels touch at most two parents per axis two levels up.
    // Odd-size min reductions include the leftover edge in the last parent.
    // A fully occluded parent rectangle proves the finer test will also reject.
    if (mip + 2u <= (uint)max_mip_level)
    {
        uint parent_mip = mip + 2u;
        uint2 parent_max = max(mip_size >> 2u, 1u) - 1u;
        uint2 a = min(lo >> 2u, parent_max);
        uint2 b = min(hi >> 2u, parent_max);
        float d0 = hiz_tex.Load(int3(a, parent_mip)).r;
        float d1 = hiz_tex.Load(int3(b.x, a.y, parent_mip)).r;
        float d2 = hiz_tex.Load(int3(a.x, b.y, parent_mip)).r;
        float d3 = hiz_tex.Load(int3(b, parent_mip)).r;
        float parent_min = min(min(d0, d1), min(d2, d3));
        [branch]
        if (closest_z < parent_min - depth_bias)
            return false;
    }

    // A single visible fine texel proves visibility. Check the corners of
    // the same clamped 5x5 footprint first, then scan only the remaining taps.
    float c0 = hiz_tex.Load(int3(lo, mip)).r;
    float c1 = hiz_tex.Load(int3(hi.x, lo.y, mip)).r;
    float c2 = hiz_tex.Load(int3(lo.x, hi.y, mip)).r;
    float c3 = hiz_tex.Load(int3(hi, mip)).r;
    float result = min(1.0f, min(min(c0, c1), min(c2, c3)));
    [branch]
    if (closest_z >= result - depth_bias)
        return true;

    [unroll]
    for (uint y = 0; y < 5; y++)
    {
        [unroll]
        for (uint x = 0; x < 5; x++)
        {
            if ((x != 0u && x != 4u) || (y != 0u && y != 4u))
                result = min(result, hiz_tex.Load(int3(min(lo + uint2(x, y), hi), mip)).r);
        }
    }
    return closest_z >= result - depth_bias;
}

// projection status for a world space sphere against the current view projection
#define SPHERE_PROJECT_BEHIND   0u
#define SPHERE_PROJECT_STRADDLE 1u
#define SPHERE_PROJECT_VALID    2u

// conservative ndc bounds for a world-space sphere
// projects the center once and derives the rectangle from the row-axis sensitivities of view_projection
// this replaces the per-thread 8-corner cube projection in the meshlet path, the bound is also tighter than the cube
// projection that surrounds the sphere, so it culls more aggressively and chooses a smaller hi-z footprint
// shared by the hi-z and contribution tests so both agree on the projected footprint
uint sphere_project_ndc_vp(bool occlusion, matrix vp, float3 center_world, float radius_world, out float2 min_ndc, out float2 max_ndc, out float closest_z)
{
    min_ndc   = 0.0f;
    max_ndc   = 0.0f;
    closest_z = 0.0f;

    // partials of clip-space output w.r.t. world-space input, wave uniform so dxc keeps these in scalar registers
    float3 ax_x = float3(vp._m00, vp._m10, vp._m20);
    float3 ax_y = float3(vp._m01, vp._m11, vp._m21);
    float3 ax_z = float3(vp._m02, vp._m12, vp._m22);
    float3 ax_w = float3(vp._m03, vp._m13, vp._m23);

    float cx = dot(center_world, ax_x) + vp._m30;
    float cy = dot(center_world, ax_y) + vp._m31;
    float cz = dot(center_world, ax_z) + vp._m32;
    float cw = dot(center_world, ax_w) + vp._m33;

    float rx = radius_world * length(ax_x);
    float ry = radius_world * length(ax_y);
    float rz = radius_world * length(ax_z);
    float rw = radius_world * length(ax_w);

    // sphere entirely behind the camera
    if (cw + rw <= 0.0f)
        return SPHERE_PROJECT_BEHIND;

    // sphere straddles the near plane, the perspective divide is unstable there
    if (cw - rw <= 0.0f)
        return SPHERE_PROJECT_STRADDLE;

    // Both denominators are positive after the near-plane test.
    float inv_w_close = 1.0f / (cw - rw);
    float inv_w_far   = 1.0f / (cw + rw);

    if (occlusion)
    {
        // For a displacement d inside the sphere, projected x changes by
        // dot(ax_x - p.x * ax_w, d) / (cw + dot(ax_w, d)). Bound that
        // numerator as one vector to keep off-axis boxes tight. The same
        // denominator bound applies to both axes and to asymmetric views.
        float2 p = float2(cx, cy) / cw;
        float2 extent = (radius_world * inv_w_close) * float2(length(ax_x - p.x * ax_w), length(ax_y - p.y * ax_w));
        min_ndc = p - extent;
        max_ndc = p + extent;
        closest_z = (cz + rz) * inv_w_close;
        return SPHERE_PROJECT_VALID;
    }

    float xlc = (cx - rx) * inv_w_close;
    float xlf = (cx - rx) * inv_w_far;
    float xhc = (cx + rx) * inv_w_close;
    float xhf = (cx + rx) * inv_w_far;
    float ylc = (cy - ry) * inv_w_close;
    float ylf = (cy - ry) * inv_w_far;
    float yhc = (cy + ry) * inv_w_close;
    float yhf = (cy + ry) * inv_w_far;

    // Only the low numerator can give the minimum at either depth. The high
    // numerator likewise gives the maximum, including across the view axis.
    min_ndc = float2(min(xlc, xlf), min(ylc, ylf));
    max_ndc = float2(max(xhc, xhf), max(yhc, yhf));

    // closest sphere depth in reverse-z is max numerator over min positive denominator
    closest_z = (cz + rz) * inv_w_close;

    return SPHERE_PROJECT_VALID;
}

uint sphere_project_ndc(float3 center_world, float radius_world, out float2 min_ndc, out float2 max_ndc, out float closest_z)
{
    return sphere_project_ndc_vp(false, buffer_frame.view_projection, center_world, radius_world, min_ndc, max_ndc, closest_z);
}

// fast analytical hi-z for a world-space sphere, vp is the view projection the pyramid was rendered with
// a history pyramid knows nothing about what was behind or beside its camera, so those cases count as visible
bool sphere_hiz_visible_vp(Texture2D hiz_tex, matrix vp, float3 center_world, float radius_world, float max_mip_level, float bias_floor, bool is_history)
{
    float2 min_ndc, max_ndc;
    float  closest_box_z;
    uint   status = sphere_project_ndc_vp(true, vp, center_world, radius_world, min_ndc, max_ndc, closest_box_z);

    // for the current view the side-frustum has already rejected the behind case
    if (status == SPHERE_PROJECT_BEHIND)
        return is_history;

    // straddling the near plane skips occlusion conservatively
    if (status == SPHERE_PROJECT_STRADDLE)
        return true;

    if (max_ndc.x < -1.0f || min_ndc.x > 1.0f || max_ndc.y < -1.0f || min_ndc.y > 1.0f)
        return is_history;

    if (is_history && (min_ndc.x < -1.0f || max_ndc.x > 1.0f || min_ndc.y < -1.0f || max_ndc.y > 1.0f))
        return true;

    float2 uv_a   = saturate(ndc_to_uv(min_ndc));
    float2 uv_b   = saturate(ndc_to_uv(max_ndc));
    float2 min_uv = min(uv_a, uv_b);
    float2 max_uv = max(uv_a, uv_b);

    // Reverse-Z shrinks with distance: a fixed 0.01 bias made occluders beyond
    // about 10 m ineffective with the default 0.1 m near plane. Retain a small
    // relative/absolute precision margin and keep equal-depth surfaces.
    float depth_bias = max(bias_floor, abs(closest_box_z) * 1e-4f);
    return hiz_box_visible(hiz_tex, min_uv, max_uv, max_mip_level, closest_box_z, depth_bias);
}

// against a pyramid built this frame
bool sphere_hiz_visible(Texture2D hiz_tex, float3 center_world, float radius_world, float max_mip_level, float bias_floor = 2e-7f)
{
    return sphere_hiz_visible_vp(hiz_tex, buffer_frame.view_projection, center_world, radius_world, max_mip_level, bias_floor, false);
}

// against last frame's complete depth, projected through last frame's view
bool sphere_hiz_visible_history(Texture2D hiz_tex, float3 center_world, float radius_world, float max_mip_level, float bias_floor)
{
    return sphere_hiz_visible_vp(hiz_tex, buffer_frame.view_projection_previous, center_world, radius_world, max_mip_level, bias_floor, true);
}

// contribution thresholds in pixels
// meshes and meshlets are tuned apart because meshlet screen size is far more uniform than mesh screen size
// the meshlet threshold stays the lower of the two, over-culling meshlets punches sub-pixel holes in solid surfaces
// while over-culling an instance only removes a speck
#define CULL_CONTRIBUTION_MESH_PX    2.0f
#define CULL_CONTRIBUTION_MESHLET_PX 1.0f

// contribution cull, rejects a sphere whose projected footprint is thinner than min_extent_pixels on both axes
// min_extent_pixels <= 0 disables the test, spheres crossing the near plane always contribute
bool sphere_contributes(float3 center_world, float radius_world, float min_extent_pixels)
{
    if (min_extent_pixels <= 0.0f)
        return true;

    float2 min_ndc, max_ndc;
    float  closest_z;
    uint   status = sphere_project_ndc(center_world, radius_world, min_ndc, max_ndc, closest_z);

    if (status == SPHERE_PROJECT_BEHIND)
        return false;

    if (status == SPHERE_PROJECT_STRADDLE)
        return true;

    // ndc spans two units across the viewport, so half the resolution converts an ndc extent into pixels
    float2 extent_pixels = (max_ndc - min_ndc) * get_render_resolution_active() * 0.5f;
    return max(extent_pixels.x, extent_pixels.y) >= min_extent_pixels;
}

// largest world-axis scale of the upper 3x3, used to lift a local-space radius into world units
// computes squared lengths first and only sqrt the winner, shaves two of the three sqrts in the hot per-task loop
float max_world_scale(float4x4 m)
{
    float3 r0 = float3(m._m00, m._m01, m._m02);
    float3 r1 = float3(m._m10, m._m11, m._m12);
    float3 r2 = float3(m._m20, m._m21, m._m22);
    float sx_sq = dot(r0, r0);
    float sy_sq = dot(r1, r1);
    float sz_sq = dot(r2, r2);
    return sqrt(max(sx_sq, max(sy_sq, sz_sq)));
}

#endif // SPARTAN_COMMON_CULLING
