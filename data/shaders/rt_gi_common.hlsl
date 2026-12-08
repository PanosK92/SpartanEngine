/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_RT_GI_COMMON
#define SPARTAN_RT_GI_COMMON

// screen probe layout: 16x16 uniform tiles + 8x8 adaptive subdivision pool
// each probe owns one 8x8 octahedral tile in both rt_gi_probe_radiance and rt_gi_probe_irradiance
static const uint  rt_gi_tile_size        = 16u;
static const uint  rt_gi_adaptive_size    = 8u;
static const uint  rt_gi_oct_res          = 8u;
static const uint  rt_gi_irrad_inner      = 6u;
static const uint  rt_gi_probe_invalid    = 0xFFFFFFFFu;
static const float rt_gi_max_trace_dist   = 80.0f;

// 32 bytes (8 uints/floats), matches EnsureBufferCapacity stride in Renderer_Resources.cpp
struct RtGiProbe
{
    float3 position;
    float  depth;
    float3 normal;
    uint   screen_packed; // low 16 bits = pixel x, high 16 bits = pixel y, rt_gi_probe_invalid if empty
};

RWStructuredBuffer<RtGiProbe> rt_gi_probes        : register(u71);
RWStructuredBuffer<uint>      rt_gi_adaptive_grid : register(u72);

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

// r2 quasi-random sequence in [0, 1)^2 for temporal sub-tile and ray jitter
float2 rt_gi_r2(uint index)
{
    uint2 q = index * uint2(3242174889u, 2447445414u);
    return float2(q >> 8u) * (1.0f / 16777216.0f);
}

float rt_gi_hash_float(inout uint seed)
{
    seed      = seed * 747796405u + 2891336453u;
    uint word = ((seed >> ((seed >> 28u) + 4u)) ^ seed) * 277803737u;
    return float((word >> 22u) ^ word) * 2.3283064365386963e-10f;
}

// full-sphere octahedral mapping: unit direction <-> [-1, 1]^2
float2 rt_gi_oct_sign_not_zero(float2 v)
{
    return float2(v.x >= 0.0f ? 1.0f : -1.0f, v.y >= 0.0f ? 1.0f : -1.0f);
}

float2 rt_gi_oct_encode(float3 n)
{
    float  inv_l1 = rcp(max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6f));
    float2 p      = n.xy * inv_l1;
    if (n.z < 0.0f)
    {
        p = (1.0f - abs(p.yx)) * rt_gi_oct_sign_not_zero(p);
    }
    return p;
}

float3 rt_gi_oct_decode(float2 e)
{
    float3 v = float3(e.xy, 1.0f - abs(e.x) - abs(e.y));
    if (v.z < 0.0f)
    {
        v.xy = (1.0f - abs(v.yx)) * rt_gi_oct_sign_not_zero(v.xy);
    }
    return normalize(v);
}

// solid angle weight of an octahedral texel (jacobian proportional to 1 / (|x|+|y|+|z|)^2)
float rt_gi_oct_solid_angle_weight(float2 e)
{
    float3 v  = float3(e.xy, 1.0f - abs(e.x) - abs(e.y));
    if (v.z < 0.0f)
    {
        v.xy = (1.0f - abs(v.yx)) * rt_gi_oct_sign_not_zero(v.xy);
    }
    float len2 = dot(v, v);
    return rcp(max(len2 * sqrt(len2), 1e-4f));
}

// bilateral weight between a receiver surface and a probe: rejects across walls, corners and depth jumps
float rt_gi_probe_bilateral_weight(float3 pos, float3 normal, float cam_dist, RtGiProbe probe)
{
    if (!rt_gi_probe_is_valid(probe))
        return 0.0f;

    float normal_dot = dot(normal, probe.normal);
    if (normal_dot <= 0.35f)
        return 0.0f;

    // symmetric plane distance test: prevents light bleeding across thin walls and corners
    float3 diff       = pos - probe.position;
    float  dist       = length(diff);
    float  plane_err  = max(abs(dot(diff, normal)), abs(dot(diff, probe.normal)));
    float  plane_tol  = max(0.03f, cam_dist * 0.015f);
    float  dist_tol   = max(0.35f, cam_dist * 0.11f);

    float w_plane  = exp2(-plane_err * rcp(plane_tol));
    float w_dist   = exp2(-dist * rcp(dist_tol));
    float w_normal = pow(saturate(normal_dot), 4.0f);
    return w_plane * w_dist * w_normal;
}

// bilinear fetch from a probe's 6x6 (+1 border = 8x8) octahedral irradiance tile
float4 rt_gi_sample_probe_irradiance(Texture2D atlas, uint probe_index, uint atlas_probes_x, float2 inv_atlas_res, float3 direction)
{
    uint2  origin   = rt_gi_probe_atlas_origin(probe_index, atlas_probes_x);
    float2 oct      = rt_gi_oct_encode(direction);
    float2 local_px = (oct * 0.5f + 0.5f) * float(rt_gi_irrad_inner) + 1.0f;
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
