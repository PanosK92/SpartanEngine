/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_RT_GI_COMMON
#define SPARTAN_RT_GI_COMMON

// screen probe layout: uniform tiles with 2x2 adaptive subdivision
// each probe owns one 8x8 tangent-space cosine-weighted hemisphere tile in rt_gi_probe_radiance
// and one 8x8 irradiance tile in rt_gi_probe_irradiance
static const uint  rt_gi_tile_size      = max(pass_uint(pass_rt_gi::tile_size), 16u);
static const uint  rt_gi_adaptive_size  = rt_gi_tile_size / 2u;
static const uint  rt_gi_oct_res        = 8u;
static const uint  rt_gi_irrad_inner    = 6u;
static const uint  rt_gi_probe_invalid  = 0xFFFFFFFFu;
static const float rt_gi_max_trace_dist = 80.0f;
// Hit distances saturate here. Parallax is negligible beyond it, and averaging a
// longer miss with a nearby wall would describe neither.
static const float rt_gi_max_hit_dist   = 80.0f;
// Frames a probe without history leans on the world cache.
static const float rt_gi_seed_frames    = 6.0f;
// Samples a parked probe averages per direction, and how many it needs before it may skip frames.
static const float rt_gi_max_samples     = 48.0f;
static const float rt_gi_settled_samples = 10.0f;

// Crossed leaf cards describe coverage, not the orientation of the canopy.
// Use the crown shading normal consistently for placement, reprojection and filtering.
bool rt_gi_leaf(uint2 packed)
{
    return (packed.y & (1u << 24u)) != 0u;
}

float3 rt_gi_guide(uint2 packed)
{
    return rt_gi_leaf(packed) ? gbuffer_unpack_normal(packed) : gbuffer_filter_normal(packed);
}

// Reproject in the same camera-relative space as the G-buffer. Rounding a
// nearby surface to world coordinates can cost a pixel far from the origin.
float3 rt_gi_camera_previous(float2 screen_uv, float depth)
{
    // The inverse projection is unjittered. The previous relative matrix already includes its jitter.
    float2 ndc      = uv_to_ndc(screen_uv) - buffer_frame.taa_jitter_current;
    float4 view     = mul(float4(ndc, depth, 1.0f), get_projection_inverted());
    float3 relative = mul(view.xyz / view.w, (float3x3)get_view_inverted());
    precise float3 camera_delta = buffer_frame.camera_position - buffer_frame.camera_position_previous;
    float4 clip = mul(float4(relative + camera_delta, 1.0f), buffer_frame.view_projection_previous_relative);
    if (clip.w <= 1e-4f)
        return float3(-1.0f, -1.0f, 0.0f);

    float3 prev_ndc = clip.xyz / clip.w;
    return float3(prev_ndc.xy * float2(0.5f, -0.5f) + 0.5f, prev_ndc.z);
}

// A surface moving with the camera has little screen motion or change in
// view depth, even when its world position changes substantially.
float rt_gi_surface_stability(float motion_px, float depth, float previous_z)
{
    if (previous_z <= 0.0f || previous_z >= FLT_MAX_16U)
        return 0.0f;

    float z            = linearize_depth(depth);
    float depth_change = abs(z - previous_z) / max(z, 0.1f);
    return (1.0f - smoothstep(1.0f, 3.0f, motion_px)) * (1.0f - smoothstep(0.005f, 0.02f, depth_change));
}

uint rt_gi_pack_pixel(uint2 pixel)
{
    return (pixel.x & 0xFFFFu) | ((pixel.y & 0xFFFFu) << 16u);
}

uint2 rt_gi_unpack_pixel(uint packed)
{
    return uint2(packed & 0xFFFFu, packed >> 16u);
}

bool rt_gi_probe_is_valid(RtGiProbe probe)
{
    return probe.screen_packed != rt_gi_probe_invalid && probe.depth > 0.0f;
}

uint2 rt_gi_probe_atlas_origin(uint probe_index, uint atlas_probes_x)
{
    return uint2(probe_index % atlas_probes_x, probe_index / atlas_probes_x) * rt_gi_oct_res;
}

// r2 quasi-random sequence in [0, 1)^2 for temporal ray jitter
float2 rt_gi_r2(uint index)
{
    uint2 q = index * uint2(3242174889u, 2447445414u);
    return float2(q >> 8u) * (1.0f / 16777216.0f);
}

// Duff's basis changes orientation across z = 0. Even very close normals
// on opposite sides of that seam need a direction remap before atlas reuse.
bool rt_gi_same_basis(float3 a, float3 b)
{
    return (a.z >= 0.0f) == (b.z >= 0.0f);
}

void rt_gi_build_basis(float3 n, out float3 t, out float3 b)
{
    float s = n.z >= 0.0f ? 1.0f : -1.0f;
    float a = -1.0f / (s + n.z);
    float c = n.x * n.y * a;
    t       = float3(1.0f + s * n.x * n.x * a, s * c, -s * n.x);
    b       = float3(c, s + n.y * n.y * a, -n.y);
}

// shirley-chiu concentric mapping from [-1, 1]^2 to unit disk
float2 rt_gi_concentric_disk(float2 u)
{
    if (abs(u.x) < 1e-6f && abs(u.y) < 1e-6f)
        return float2(0.0f, 0.0f);

    float r;
    float theta;
    if (abs(u.x) > abs(u.y))
    {
        r     = u.x;
        theta = (PI * 0.25f) * (u.y / u.x);
    }
    else
    {
        r     = u.y;
        theta = (PI * 0.5f) - (PI * 0.25f) * (u.x / u.y);
    }
    return r * float2(cos(theta), sin(theta));
}

// malley's cosine-weighted hemisphere mapping: uv01 in [0, 1]^2 -> world direction with pdf = cos(theta) / pi
// every texel carries equal probability mass, so the simple average of all 64 cells equals exact unbiased E / PI
float3 rt_gi_hemi_decode(float2 uv01, float3 t, float3 b, float3 n)
{
    float2 disk = rt_gi_concentric_disk(uv01 * 2.0f - 1.0f);
    float  r2   = min(dot(disk, disk), 0.9995f);
    float  z    = sqrt(max(1.0f - r2, 1e-4f));
    return normalize(t * disk.x + b * disk.y + n * z);
}

// inverse shirley-chiu mapping: tangent-space upper-hemisphere direction -> [0, 1]^2
float2 rt_gi_hemi_encode_local(float3 local_dir)
{
    float2 p = local_dir.xy;
    float  r = length(p);
    if (r < 1e-5f)
        return float2(0.5f, 0.5f);

    // Fold to the nearest axis. The signed radius restores the quadrant.
    bool x_major = abs(p.x) >= abs(p.y);
    float2 q = x_major ? p : p.yx;
    float a = atan(q.y / q.x) * (4.0f / PI);
    float s = q.x < 0.0f ? -r : r;
    float2 u = s * (x_major ? float2(1.0f, a) : float2(a, 1.0f));
    return saturate(u * 0.5f + 0.5f);
}

// The sky fraction shares its channel with the seed countdown of a new probe.
float2 rt_gi_pack_coverage(float2 coverage, float seed)
{
    return float2(saturate(coverage.x) + 2.0f * seed, saturate(coverage.y));
}

float2 rt_gi_unpack_coverage(float2 packed, out float seed)
{
    seed = floor(packed.x * 0.5f);
    return float2(saturate(packed.x - 2.0f * seed), packed.y);
}

// Parallel surfaces a few centimetres apart, a slat and the wall behind it, receive different
// light. One when both points share a plane, falling to a floor that keeps rough ground filterable.
float rt_gi_coplanar(float plane_err, float tolerance, float floor_weight)
{
    float rel = plane_err * rcp(tolerance);
    return lerp(floor_weight, 1.0f, exp2(-rel * rel));
}

// bilateral weight between a receiver surface and a probe: rejects across walls, corners and depth jumps
float rt_gi_probe_bilateral_weight(float3 pos, float3 normal, float cam_dist, RtGiProbe probe)
{
    if (!rt_gi_probe_is_valid(probe))
        return 0.0f;

    float normal_dot = dot(normal, probe.normal);
    if (normal_dot <= 0.45f)
        return 0.0f;

    // symmetric plane distance test: prevents light bleeding across thin walls and corners
    float3 diff      = pos - probe.position;
    float  dist      = length(diff);
    float  plane_err = max(abs(dot(diff, normal)), abs(dot(diff, probe.normal)));
    float  plane_tol = max(0.025f, cam_dist * 0.012f);
    float  dist_tol  = max(0.40f, cam_dist * 0.14f);

    float w_plane  = exp2(-plane_err * rcp(plane_tol)) * rt_gi_coplanar(plane_err, max(0.015f, cam_dist * 0.005f), 0.01f);
    float w_dist   = exp2(-dist * rcp(dist_tol));
    float w_normal = pow(saturate(normal_dot), 4.0f);
    return w_plane * w_dist * w_normal;
}

// fetch smooth, seam-free sh3-convolved directional irradiance from interior [1..6] x [1..6] upper hemisphere tile
float4 rt_gi_sample_probe_irradiance(Texture2D atlas, uint probe_index, uint atlas_probes_x, float2 inv_atlas_res, float3 probe_normal, float3 direction)
{
    uint2  origin = rt_gi_probe_atlas_origin(probe_index, atlas_probes_x);
    float3 t, b;
    rt_gi_build_basis(probe_normal, t, b);
    float3 local_d = float3(dot(direction, t), dot(direction, b), max(dot(direction, probe_normal), 0.0f));
    float  len_l   = length(local_d);
    local_d        = len_l > 1e-4f ? (local_d / len_l) : float3(0.0f, 0.0f, 1.0f);

    float2 hemi_uv  = rt_gi_hemi_encode_local(local_d);
    float2 local_px = clamp(hemi_uv * float(rt_gi_irrad_inner) + 1.0f, 1.5f, float(rt_gi_irrad_inner) + 0.5f);
    float2 uv       = (float2(origin) + local_px) * inv_atlas_res;
    return atlas.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0.0f);
}

// soft luminance compression so tiny bright sun glints or emitters do not blow out a diffuse probe
float3 rt_gi_compress_radiance(float3 color, float knee, float shoulder)
{
    float luma = luminance(color);
    if (luma <= knee)
        return color;

    float excess = luma - knee;
    float comp   = knee + excess / (1.0f + excess / max(shoulder, 1e-3f));
    return color * (comp / max(luma, FLT_MIN));
}

#endif
