/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =========
#include "common.hlsl"
//====================

// cortao (circular occluder ray traced ambient occlusion), see cortao/LICENSE
// cortao view space is right handed (camera looks down -z), spartan view space looks down +z, so z flips at the callbacks
// main pass -> plane-aware spatiotemporal accumulation & variance -> 3-pass variance-guided a-trous denoise (3x3 LDS + axial +/-2 + diagonal +/-3)
// raw and history targets hold (world-space bent normal offset * visibility, visibility)
#define CORTAO_HLSL                    1
#define CORTAO_PERSPECTIVE_PROJECTION  1
#define CORTAO_PACKED_NORMAL_BITS      10

// the shader preprocessor inlines each file once, so the shared base has to sit outside the variant branches
#include "cortao/CORTAOBase.h"

// constants
static const float g_ao_radius                  = 1.5f;  // world space, metres
static const float g_ao_screen_radius_ratio     = 2.0f;  // max sampling radius as a fraction of the screen height
static const float g_ao_mip_bias                = -4.0f;
static const float g_ao_max_slope_compensation  = 4.0f;
static const float g_ao_backface_threshold      = 0.50f;
static const float g_ao_backface_boost          = 0.0f;
static const float g_ao_power                   = 1.40f; // compensates discrete disc-packing gaps and single-layer cavity truncation vs path-traced AO
static const float g_history_max_frames         = 32.0f;
static const float g_ssao_max_geo_depth         = 64000.0f; // fp16-exact cap for geometry view depth (ssao_history_meta is R16G16B16A16_Float)
static const float g_ssao_sky_threshold         = 64512.0f; // fp16-exact midpoint between max geometry depth and sky sentinel
static const float g_ssao_sky_depth             = 65504.0f; // fp16-exact sky sentinel (65000 rounds down to 64992 in fp16)

// the packed buffer is r32 float, depth sits in the float bits with the normal in the low mantissa bits
float4 cortao_projection_terms()
{
    matrix projection = get_projection();
    return float4(projection[0][0], projection[1][1], projection[2][0], projection[2][1]);
}

// fast view-space unprojection terms for spartan left-handed view space (+z forward)
float4 ssao_unproject_terms()
{
    float4 p     = cortao_projection_terms();
    float  inv_x = 1.0f / p.x;
    float  inv_y = 1.0f / p.y;
    return float4(2.0f * inv_x, -2.0f * inv_y, (-1.0f - p.z) * inv_x, (1.0f - p.w) * inv_y);
}

uint2 ssao_texture_size()
{
    uint2 size;
#if defined(SSAO_PREPASS)
    tex_uav_mips[0].GetDimensions(size.x, size.y);
#else
    tex_uav.GetDimensions(size.x, size.y);
#endif
    return size;
}

uint2 ssao_active_resolution()
{
    uint2 tex_size = ssao_texture_size();
    return max(uint2(floor(float2(tex_size) * buffer_frame.resolution_scale)), uint2(1u, 1u));
}

struct ssao_gb_map
{
    float2 scale;
    uint2  max_px;
    bool   same_size;
};

ssao_gb_map ssao_make_gb_map()
{
    uint2 ssao_size = ssao_texture_size();
    uint2 gb_size;
    tex_depth.GetDimensions(gb_size.x, gb_size.y);
    ssao_gb_map m;
    m.scale     = float2(gb_size) / float2(ssao_size);
    m.max_px    = gb_size - 1u;
    m.same_size = all(ssao_size == gb_size);
    return m;
}

uint2 ssao_to_gbuffer_fast(uint2 ssao_pixel, ssao_gb_map m)
{
    if (m.same_size)
    {
        return ssao_pixel;
    }
    return min(uint2((float2(ssao_pixel) + 0.5f) * m.scale), m.max_px);
}

uint2 ssao_to_gbuffer_pixel(uint2 ssao_pixel)
{
    return ssao_to_gbuffer_fast(ssao_pixel, ssao_make_gb_map());
}

uint cortao_packed_resolution()
{
    uint2 resolution = ssao_active_resolution();
    return resolution.x | (resolution.y << 16u);
}

float3 cortao_load_view_normal(int2 pixel)
{
    float3 normal = get_normal_view_space(ssao_to_gbuffer_pixel(uint2(pixel)));
    return float3(normal.x, normal.y, -normal.z);
}

// geometric triangle normal for bilateral edge-stopping: immune to normal-map bump noise while staying crisp at real 3d creases
float3 ssao_unpack_guide_normal(uint2 packed)
{
    // A zero octahedral payload is the only missing normal. Select the word
    // before decoding so each tap needs just one unpack and normalization.
    return gbuffer_filter_normal(packed);
}

float3 ssao_guide_normal(uint2 gb_pixel)
{
    return ssao_unpack_guide_normal(tex_normal[gb_pixel]);
}

// Each lane loads its own pixel. The first 36 lanes also cover the perimeter
// of the 10x10 tile, including corners on the top and bottom rows.
uint2 ssao_halo_coord(uint lane)
{
    return lane < 20u ? uint2(lane % 10u, (lane / 10u) * 9u)
                      : uint2((lane & 1u) * 9u, 1u + ((lane - 20u) >> 1u));
}

// reverse z, d = p22 + p32 / z; sky returns an fp16-exact sentinel independent of camera_far
float ssao_view_depth(float depth_raw)
{
    if (depth_raw <= 0.0f)
    {
        return g_ssao_sky_depth;
    }
    matrix projection = get_projection();
    return min(abs(projection[3][2] / (depth_raw - projection[2][2])), g_ssao_max_geo_depth);
}

#if defined(SSAO_PREPASS)

#include "cortao/CORTAOPrepass.h"

cortao_float cortao_loadDepth(cortao_int2 pixelCoords)
{
    return get_depth(ssao_to_gbuffer_pixel(uint2(pixelCoords)));
}

cortao_float3 cortao_loadNormal(cortao_int2 pixelCoords)
{
    return cortao_load_view_normal(pixelCoords);
}

void cortao_writePackedData(cortao_int2 pixelCoords, cortao_int mipLevel, cortao_uint data)
{
#if defined(API_WEBGPU)
    // webgpu splits the mip array into separate bindings, so it takes constant indices only and the early return in the prepass loop keeps it from unrolling
    switch (mipLevel)
    {
        case 0: tex_uav_mips[0][pixelCoords] = asfloat(data); break;
        case 1: tex_uav_mips[1][pixelCoords] = asfloat(data); break;
        case 2: tex_uav_mips[2][pixelCoords] = asfloat(data); break;
        case 3: tex_uav_mips[3][pixelCoords] = asfloat(data); break;
        case 4: tex_uav_mips[4][pixelCoords] = asfloat(data); break;
        case 5: tex_uav_mips[5][pixelCoords] = asfloat(data); break;
        case 6: tex_uav_mips[6][pixelCoords] = asfloat(data); break;
        case 7: tex_uav_mips[7][pixelCoords] = asfloat(data); break;
    }
#else
    tex_uav_mips[mipLevel][pixelCoords] = asfloat(data);
#endif
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    // reverse z, d = p22 + p32 / z, so 1 / z = d / p32 - p22 / p32
    matrix projection = get_projection();

    CORTAOPrepassParameters params;
    params.packedResolution = cortao_packed_resolution();
    params.depthScale       = 1.0f / projection[3][2];
    params.depthOffset      = -projection[2][2] / projection[3][2];
    params.randomSeed       = pcg_hash(buffer_frame.frame);
    params.mipCount         = pass_uint(pass_ssao::mip_count);
    params._padding0        = 0;
    params._padding1        = 0;
    params._padding2        = 0;

    cortao_prepass(thread_id.xy, params);
}

#elif defined(SSAO_TEMPORAL)

Texture2D<uint2> tex_normal_previous : register(t87);

float3 ssao_previous_guide_normal(int2 ssao_prev_pixel, ssao_gb_map gb_map)
{
    uint2  gb_prev = ssao_to_gbuffer_fast(uint2(ssao_prev_pixel), gb_map);
    return ssao_unpack_guide_normal(tex_normal_previous[gb_prev]);
}

// previous frame uv and ndc depth of a world static surface, camera motion only, jittered like the history
float3 camera_previous(float2 uv, float depth_raw)
{
    float3 position_world = get_position(depth_raw, uv);
    float4 clip           = mul(float4(position_world, 1.0f), get_view_projection_previous());
    float3 ndc            = clip.xyz / clip.w;
    return float3(ndc.xy * float2(0.5f, -0.5f) + 0.5f, ndc.z);
}

// velocity buffer as a uv offset from this frame's jittered sample to the previous frame's jittered sample
float2 velocity_buffer_uv(uint2 gb_pixel)
{
    float2 velocity_ndc = get_velocity_uv(gb_pixel);
    return (buffer_frame.taa_jitter_previous - buffer_frame.taa_jitter_current - velocity_ndc) * float2(0.5f, -0.5f);
}

// 16 taps (2 rings of 8) spread around the tile centre to detect moving occluders (cars, wheels)
// within reach of the ao kernel so departing occluders do not drag dark trails across static roads
float4 moving_occluder_tap(int2 center, uint index, int2 out_size, float view_depth, ssao_gb_map gb_map)
{
    const float radius_px = min(g_ao_radius * get_projection()[0][0] * float(out_size.x) / max(view_depth, 1e-4f), 0.25f * float(out_size.y));
    const uint  ring      = index >> 3u;
    const float angle     = float(index & 7u) * (PI / 4.0f) + float(ring) * (PI / 8.0f);
    const float dist      = radius_px * (ring == 0u ? 0.70f : 1.55f) + 4.0f;
    const int2  tap       = clamp(center + int2(round(float2(cos(angle), sin(angle)) * dist)), int2(0, 0), out_size - 1);
    const uint2 gb_tap    = ssao_to_gbuffer_fast(uint2(tap), gb_map);
    const float tap_depth = get_depth(gb_tap);
    if (tap_depth == 0.0f)
    {
        return float4(0.0f, 0.0f, 0.0f, 4.0f);
    }
    const float2 tap_uv      = (float2(tap) + 0.5f) / float2(out_size);
    const float2 tap_cam_vel = camera_previous(tap_uv, tap_depth).xy - tap_uv;
    const float2 tap_vel     = velocity_buffer_uv(gb_tap);
    const float  mover       = smoothstep(0.4f, 0.8f, length((tap_vel - tap_cam_vel) * float2(out_size)));
    return float4(tap_vel * mover, mover, mover > 0.5f ? float(ring) : 4.0f);
}

struct history_tap
{
    float  vis;
    float  m2;
    float  age;
    float  accept;
    int2   base;
    float4 weights;
};

// tex2 = history (bent offset * visibility, visibility)
// tex3 = history meta (view depth, age / max frames, second moment, variance)
// plane-aware bilateral history fetch: predicts each bilinear corner's depth along the current tangent plane
// and verifies previous geometric normal agreement, so sloped walls/vaults/floors keep full temporal history
// while silhouettes and 90-degree corners reject cleanly without ghosting
history_tap fetch_history(
    float2      prev_uv,
    float2      prev_size,
    float2      texture_size,
    ssao_gb_map gb_map,
    float       expected_z,
    float       gx,
    float       gy,
    float3      normal_geo,
    float       gate_lo,
    float       gate_hi)
{
    history_tap h = (history_tap)0;
    if (any(prev_uv < 0.0f) || any(prev_uv > 1.0f))
    {
        return h;
    }

    const float2 prev_px   = clamp(prev_uv * prev_size - 0.5f, 0.0f, prev_size - 1.0f);
    const int2   prev_base = int2(floor(prev_px));
    const float2 prev_frac = prev_px - float2(prev_base);
    const float4 spatial4  = float4(
        (1.0f - prev_frac.x) * (1.0f - prev_frac.y),
        prev_frac.x          * (1.0f - prev_frac.y),
        (1.0f - prev_frac.x) * prev_frac.y,
        prev_frac.x          * prev_frac.y);

    // gather the 2x2 footprint, reorder gathered (.w, .z, .x, .y) into tl, tr, bl, br
    const float2 gather_uv = (float2(prev_base) + 1.0f) / texture_size;
    const float4 pv_g      = tex3.GatherRed(samplers[sampler_point_clamp], gather_uv);
    const float4 pa_g      = tex3.GatherGreen(samplers[sampler_point_clamp], gather_uv);
    const float4 pm2_g     = tex3.GatherBlue(samplers[sampler_point_clamp], gather_uv);
    const float4 ph_g      = tex2.GatherAlpha(samplers[sampler_point_clamp], gather_uv);
    const float4 pv4       = float4(pv_g.w,  pv_g.z,  pv_g.x,  pv_g.y);
    const float4 pa4       = float4(pa_g.w,  pa_g.z,  pa_g.x,  pa_g.y);
    const float4 pm2_4     = float4(pm2_g.w, pm2_g.z, pm2_g.x, pm2_g.y);
    const float4 ph4       = float4(ph_g.w,  ph_g.z,  ph_g.x,  ph_g.y);

    // predict each corner's depth on the local tangent plane so grazing slopes never fail the depth gate
    const float4 dx4      = float4(-prev_frac.x, 1.0f - prev_frac.x, -prev_frac.x, 1.0f - prev_frac.x);
    const float4 dy4      = float4(-prev_frac.y, -prev_frac.y, 1.0f - prev_frac.y, 1.0f - prev_frac.y);
    const float4 ez4      = expected_z + gx * dx4 + gy * dy4;
    const float4 r4       = abs(pv4 - ez4) / max(expected_z, 1e-3f);
    const float4 depth_w4 = (1.0f - smoothstep(gate_lo.xxxx, gate_hi.xxxx, r4)) * float4(pv4 < g_ssao_sky_threshold);

    if (dot(depth_w4, 1.0f.xxxx) <= 0.0f)
    {
        return h;
    }

    // fast-path: check previous geometric normal at the nearest corner first (1 load on ~95% of pixels);
    // only check all 4 corners near 90-degree creases or depth discontinuities
    const int2   max_prev    = int2(prev_size) - 1;
    const int2   nearest_px  = clamp(int2(round(prev_px)), int2(0, 0), max_prev);
    const float  nearest_dot = dot(ssao_previous_guide_normal(nearest_px, gb_map), normal_geo);
    float4       normal_w4   = 1.0f.xxxx;
    if (nearest_dot < 0.90f)
    {
        normal_w4 = 0.0f;
        [unroll]
        for (uint tap = 0u; tap < 4u; ++tap)
        {
            if (depth_w4[tap] > 0.0f)
            {
                int2   p      = clamp(prev_base + int2(tap & 1u, tap >> 1u), int2(0, 0), max_prev);
                float3 prev_n = ssao_previous_guide_normal(p, gb_map);
                normal_w4[tap] = smoothstep(0.60f, 0.88f, dot(prev_n, normal_geo));
            }
        }
    }

    const float4 w4         = spatial4 * depth_w4 * normal_w4;
    const float  weight_sum = dot(w4, 1.0f.xxxx);

    h.accept = smoothstep(0.15f, 0.65f, weight_sum);
    if (h.accept > 0.0f)
    {
        h.weights = w4 / weight_sum;
        h.vis     = dot(ph4,   h.weights);
        h.m2      = dot(pm2_4, h.weights);
        h.age     = dot(pa4,   h.weights) * g_history_max_frames;
        h.base    = prev_base;
    }
    return h;
}

// 8x8 output group plus a 1-pixel halo (10x10 = 100 entries) for fast plane-aware 3x3 moments & variance
#define TILE_DIM 10
#define TILE_N   (TILE_DIM * TILE_DIM)
groupshared float  g_tile_visibility[TILE_N];
groupshared float  g_tile_depth[TILE_N];
groupshared float3 g_tile_normal[TILE_N];
groupshared float3 g_tile_bent[TILE_N];
groupshared float4 g_tile_mover[16];
groupshared uint   gs_tile_has_geo;

// tex = this frame's raw cortao, tex2/tex3 = history read, tex_uav/tex_uav2 = history write
[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint3 group_thread_id : SV_GroupThreadID)
{
    const int2        out_size    = int2(ssao_active_resolution());
    const uint2       group_base  = thread_id.xy - group_thread_id.xy;
    const int2        tile_origin = int2(group_base) - 1;
    const uint        tile_index  = group_thread_id.y * THREAD_GROUP_COUNT_X + group_thread_id.x;
    const ssao_gb_map gb_map      = ssao_make_gb_map();

#if !defined(API_WEBGPU)
    // pure-sky tiles skip the LDS gather and moving-occluder taps
    if (tile_index == 0u)
    {
        gs_tile_has_geo = 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    const uint2 pixel_clamped = uint2(min(int2(thread_id.xy), out_size - 1));
    const uint2 gb_self       = ssao_to_gbuffer_fast(pixel_clamped, gb_map);
    const float depth_self    = get_depth(gb_self);
    if (WaveActiveAnyTrue(depth_self > 0.0f) && WaveIsFirstLane())
    {
        InterlockedOr(gs_tile_has_geo, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gs_tile_has_geo == 0u)
    {
        if (all(int2(thread_id.xy) < out_size))
        {
            tex_uav[thread_id.xy]  = float4(0.0f, 0.0f, 0.0f, 1.0f);
            tex_uav2[thread_id.xy] = float4(ssao_view_depth(0.0f), 1.0f, 1.0f, 0.0f);
        }
        return;
    }
#else
    const uint2 pixel_clamped = uint2(min(int2(thread_id.xy), out_size - 1));
    const uint2 gb_self       = ssao_to_gbuffer_fast(pixel_clamped, gb_map);
    const float depth_self    = get_depth(gb_self);
#endif

    const int2 center     = int2(group_thread_id.xy) + 1;
    const int  center_idx = center.y * TILE_DIM + center.x;
    const float4 raw = tex.Load(int3(pixel_clamped, 0));
    const float view_z = ssao_view_depth(depth_self);
    const float3 normal_geo = ssao_guide_normal(gb_self);
    g_tile_visibility[center_idx] = raw.w;
    g_tile_bent[center_idx]       = raw.xyz;
    g_tile_depth[center_idx]      = view_z;
    g_tile_normal[center_idx]     = normal_geo;
    if (tile_index < 36u)
    {
        const uint2  halo       = ssao_halo_coord(tile_index);
        const uint   i          = halo.y * TILE_DIM + halo.x;
        const int2   tile_pixel = clamp(tile_origin + int2(halo), int2(0, 0), out_size - 1);
        const uint2  gb_pixel   = ssao_to_gbuffer_fast(uint2(tile_pixel), gb_map);
        const float4 tile_ao    = tex.Load(int3(tile_pixel, 0));
        g_tile_visibility[i]    = tile_ao.w;
        g_tile_bent[i]          = tile_ao.xyz;
        g_tile_depth[i]         = ssao_view_depth(get_depth(gb_pixel));
        g_tile_normal[i]        = ssao_guide_normal(gb_pixel);
    }
    if (tile_index < 16u)
    {
        const int2  mover_center = min(int2(group_base) + 4, out_size - 1);
        const float center_depth = get_depth(ssao_to_gbuffer_fast(uint2(mover_center), gb_map));
        const float mover_depth  = center_depth > 0.0f ? center_depth : depth_self;
        g_tile_mover[tile_index] = moving_occluder_tap(mover_center, tile_index, out_size, ssao_view_depth(mover_depth), gb_map);
    }
    GroupMemoryBarrierWithGroupSync();

    // single-barrier reduction of the 16 moving-occluder taps
    if (tile_index == 0u)
    {
        float4 acc = g_tile_mover[0];
        [unroll]
        for (uint k = 1u; k < 16u; ++k)
        {
            float4 tap = g_tile_mover[k];
            acc = float4(acc.xyz + tap.xyz, min(acc.w, tap.w));
        }
        g_tile_mover[0] = acc;
    }
    GroupMemoryBarrierWithGroupSync();

    const float4 mover = g_tile_mover[0];
    if (any(int2(thread_id.xy) >= out_size))
    {
        return;
    }

    const uint2  pixel      = thread_id.xy;
    const float2 uv         = (float2(pixel) + 0.5f) / float2(out_size);
    const float  depth_raw  = depth_self;

    // sky does not receive ao or carry useful temporal history
    if (depth_raw == 0.0f)
    {
        tex_uav[pixel]  = float4(0.0f, 0.0f, 0.0f, 1.0f);
        tex_uav2[pixel] = float4(view_z, 1.0f, 1.0f, 0.0f);
        return;
    }

    const float depth_scale = 1.0f / max(view_z, 1e-3f);

    // min-slope screen-space depth gradient so the 3x3 neighborhood and history fetch stay locked onto sloped surfaces
    const float zxp = g_tile_depth[center_idx + 1];
    const float zxn = g_tile_depth[center_idx - 1];
    const float zyp = g_tile_depth[center_idx + TILE_DIM];
    const float zyn = g_tile_depth[center_idx - TILE_DIM];
    const float gx  = abs(zxp - view_z) < abs(view_z - zxn) ? (zxp - view_z) : (view_z - zxn);
    const float gy  = abs(zyp - view_z) < abs(view_z - zyn) ? (zyp - view_z) : (view_z - zyn);

    const float  raw_vis  = raw.w;
    const float3 raw_bent = raw.xyz;

    // plane-aware 3x3 spatial moments for variance estimation, history bounds and frame-1 disocclusion seed
    float  cur_sum   = 0.0f;
    float  cur_sum2  = 0.0f;
    float  cur_wsum  = 0.0f;
    float  v_min     = raw_vis;
    float  v_max     = raw_vis;
    float3 bent_sum  = 0.0f;
    float3 bent_min  = raw_bent;
    float3 bent_max  = raw_bent;

    [unroll]
    for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx)
        {
            const uint   cache_index = (center.y + dy) * TILE_DIM + center.x + dx;
            const float  ao_n        = g_tile_visibility[cache_index];
            const float  z_pred      = view_z + gx * float(dx) + gy * float(dy);
            const float  r_n         = abs(g_tile_depth[cache_index] - z_pred) * depth_scale;
            const float  n_dot       = saturate(dot(normal_geo, g_tile_normal[cache_index]));
            const float  surface_w   = (1.0f - smoothstep(0.015f, 0.08f, r_n)) * exp2(-14.0f * (1.0f - n_dot));
            const float  kernel_w    = float((2 - abs(dx)) * (2 - abs(dy)));
            const float  w_n         = surface_w * kernel_w;
            const float3 bent        = g_tile_bent[cache_index];
            if (surface_w > 0.1f)
            {
                v_min    = min(v_min, ao_n);
                v_max    = max(v_max, ao_n);
                bent_min = min(bent_min, bent);
                bent_max = max(bent_max, bent);
            }
            bent_sum += bent * w_n;
            cur_sum  += ao_n * w_n;
            cur_sum2 += ao_n * ao_n * w_n;
            cur_wsum += w_n;
        }
    }

    const float  inv_wsum      = cur_wsum > 1e-4f ? rcp(cur_wsum) : 0.0f;
    const float  spatial_vis   = cur_wsum > 1e-4f ? cur_sum  * inv_wsum : raw_vis;
    const float  spatial_m2    = cur_wsum > 1e-4f ? cur_sum2 * inv_wsum : raw_vis * raw_vis;
    const float  spatial_var   = max(spatial_m2 - spatial_vis * spatial_vis, 0.0f);
    const float  spatial_sigma = sqrt(spatial_var);
    const float3 spatial_bent  = cur_wsum > 1e-4f ? bent_sum * inv_wsum : raw_bent;

    const float3 prev_camera      = camera_previous(uv, depth_raw);
    const float  object_prev_z    = abs(tex_velocity[gb_self].w);
    const bool   has_object_depth = object_prev_z > 0.0f && object_prev_z < FLT_MAX_16U;
    const float  prev_expected_z  = has_object_depth ? min(object_prev_z, g_ssao_max_geo_depth) : ssao_view_depth(prev_camera.z);
    const float2 velocity_matrix  = prev_camera.xy - uv;

    // matrix reprojection is exact for world-static surfaces; velocity buffer carries true per-object motion where they disagree
    const float2 velocity_raw    = velocity_buffer_uv(gb_self);
    const float  vel_disagree_px = length((velocity_raw - velocity_matrix) * float2(out_size));
    const float  dyn_blend       = smoothstep(0.4f, 0.8f, vel_disagree_px);
    const float2 surface_vel     = lerp(velocity_matrix, velocity_raw, dyn_blend);

    // near a moving occluder, track its motion so departing cars/wheels do not leave dark trails
    const float2 mover_vel   = mover.z > 0.0f ? mover.xy / mover.z : 0.0f.xx;
    const float  mover_apart = smoothstep(0.4f, 0.8f, length((mover_vel - velocity_raw) * float2(out_size)));
    const float  mover_near  = saturate(mover.z) * (1.0f - dyn_blend) * mover_apart;
    const float2 velocity    = lerp(surface_vel, mover_vel, mover_near);
    const float  mover_close = mover.w < 0.5f ? mover_near : 0.0f;
    const float2 prev_uv     = uv + velocity;

    const float vel_px       = length(velocity * float2(out_size));
    const bool  too_fast     = vel_px > 96.0f;
    const bool  skip_history = pass_bool(pass_ssao::reset_history);

    float2 texture_size;
    tex2.GetDimensions(texture_size.x, texture_size.y);
    const float2 prev_size = max(floor(texture_size * buffer_frame.resolution_scale_previous), float2(1.0f, 1.0f));

    // grazing factor adds tiny curvature slack to the plane-predicted depth gate
    const float3 view_dir      = normalize(get_camera_position() - get_position(depth_raw, uv));
    const float  n_dot_v       = saturate(abs(dot(normal_geo, view_dir)));
    const float  grazing_slack = (1.0f - n_dot_v) * 0.012f;

    float  blend_current = 1.0f;
    float  hist_vis      = spatial_vis;
    float  hist_m2       = spatial_m2;
    float3 hist_bent     = spatial_bent;
    float  new_age       = 1.0f;

    if (!skip_history && !too_fast)
    {
        const float vel_slack = has_object_depth ? 0.0f : saturate(vel_px / 32.0f) * 0.015f;
        const float gate_lo   = 0.008f + grazing_slack + vel_slack;
        const float gate_hi   = 0.032f + grazing_slack * 3.0f + vel_slack * 4.0f;

        history_tap history = fetch_history(prev_uv, prev_size, texture_size, gb_map, prev_expected_z, gx, gy, normal_geo, gate_lo, gate_hi);
        if (mover_near > 0.0f)
        {
            const history_tap surface_history = fetch_history(uv + surface_vel, prev_size, texture_size, gb_map, prev_expected_z, gx, gy, normal_geo, gate_lo, gate_hi);
            const float       trail_margin    = surface_history.vis < history.vis ? (spatial_sigma + 0.02f) * mover_close : 0.0f;
            if (surface_history.accept > 0.0f && (history.accept <= 0.0f || abs(surface_history.vis - spatial_vis) + trail_margin < abs(history.vis - spatial_vis)))
            {
                history = surface_history;
            }
        }

        const float depth_accept = history.accept;
        if (depth_accept > 0.0f)
        {
            const float prev_age = history.age;
            const float raw_hist = history.vis;

            const float motion_trust      = smoothstep(2.0f, 8.0f, vel_px);
            const float fast_trust        = smoothstep(10.0f, 44.0f, vel_px);
            const float release_gate      = max(motion_trust, mover_near);
            const float aabb_strength_vel = max(smoothstep(6.0f, 28.0f, vel_px), mover_near);
            const float age_conf          = saturate(prev_age / 8.0f) * (1.0f - max(fast_trust, mover_near));
            const float aabb_strength     = aabb_strength_vel * (1.0f - age_conf);

            // variance-guided soft clamp window: wide at rest so history converges without flicker, tight under motion/movers
            const float var_half        = max(spatial_sigma * 2.0f, (v_max - v_min) * 0.5f);
            const float clamp_lo_base   = min(v_min, spatial_vis - var_half);
            const float clamp_hi_base   = max(v_max, spatial_vis + var_half);
            const float clamp_margin    = 0.03f + (1.0f - aabb_strength) * (var_half + 0.06f);
            const float clamp_margin_lo = lerp(clamp_margin, 0.0f, release_gate);
            const float clamped         = clamp(raw_hist, clamp_lo_base - clamp_margin_lo, clamp_hi_base + clamp_margin);

            const float clip_lo     = lerp(0.06f, 0.22f, saturate(var_half * 2.0f));
            const float clip_hi     = clip_lo + 0.16f;
            const float clip_amount = abs(raw_hist - clamped);
            const float trust       = 1.0f - smoothstep(clip_lo, clip_hi, clip_amount);

            const float fast_max_age     = lerp(6.0f, 18.0f, has_object_depth ? depth_accept * trust : 0.0f);
            const float max_age          = min(lerp(g_history_max_frames, fast_max_age, fast_trust), lerp(lerp(g_history_max_frames, 8.0f, mover_near), 2.0f, mover_close));
            const float eff_trust        = lerp(1.0f, trust, aabb_strength);
            const float occluder_release = release_gate * max(smoothstep(0.03f, 0.10f, spatial_vis - raw_hist - var_half), smoothstep(0.01f, 0.04f, v_min - raw_hist));
            const float eff_accept       = depth_accept * eff_trust * (1.0f - occluder_release);

            new_age  = 1.0f + min(prev_age, max_age - 1.0f) * eff_accept;
            hist_vis = clamped;
            hist_m2  = history.m2;

            float3 previous_bent = 0.0f;
            const int2 max_prev  = int2(prev_size) - 1;
            [unroll]
            for (uint tap = 0u; tap < 4u; ++tap)
            {
                int2 p = clamp(history.base + int2(tap & 1u, tap >> 1u), int2(0, 0), max_prev);
                previous_bent += tex2.Load(int3(p, 0)).xyz * history.weights[tap];
            }
            const float bent_margin = lerp(0.18f, 0.05f, aabb_strength);
            hist_bent = clamp(previous_bent, bent_min - bent_margin, bent_max + bent_margin);

            blend_current = rcp(new_age);
        }
    }

    // fresh disocclusions seed from the plane-aware 3x3 mean; settled pixels accumulate raw sharp samples so detail never blurs over time
    const float  prefilter_w = saturate(1.0f - (new_age - 1.0f) / 3.0f);
    const float  cur_vis     = lerp(raw_vis,  spatial_vis,  prefilter_w);
    const float  cur_m2      = lerp(raw_vis * raw_vis, spatial_m2, prefilter_w);
    const float3 cur_bent    = lerp(raw_bent, spatial_bent, prefilter_w);

    const float  resolved_ao   = saturate(lerp(hist_vis,  cur_vis,  blend_current));
    const float  resolved_m2   = saturate(lerp(hist_m2,   cur_m2,   blend_current));
    const float3 resolved_bent = lerp(hist_bent, cur_bent, blend_current);

    // SVGF variance: blend spatial 3x3 variance into temporal variance while history length < 5 frames
    const float temporal_var = max(resolved_m2 - resolved_ao * resolved_ao, 0.0f);
    const float var_blend    = saturate((new_age - 1.0f) / 4.0f);
    const float out_var      = lerp(max(spatial_var, temporal_var), temporal_var, var_blend);

    tex_uav[pixel]  = float4(resolved_bent, resolved_ao);
    tex_uav2[pixel] = float4(view_z, saturate(new_age / g_history_max_frames), resolved_m2, out_var);
}

#elif defined(SSAO_DENOISE)

float2 ssao_view_ray(int2 pixel, float2 inv_size, float4 unproj)
{
    const float2 uv = (float2(pixel) + 0.5f) * inv_size;
    return uv * unproj.xy + unproj.zw;
}

// Each filter footprint uses only three coordinates per axis. Pick the
// components of the clamped rays before applying the tap's own depth.
float2 ssao_tap_ray(int2 offset, float2 lo, float2 center, float2 hi)
{
    return float2(offset.x < 0 ? lo.x : (offset.x > 0 ? hi.x : center.x),
                  offset.y < 0 ? lo.y : (offset.y > 0 ? hi.y : center.y));
}

// The bilateral filter rejects stems and stones as depth discontinuities.
// Their height above the soil still matters for the receiver's visibility.
// Reuse the filter taps, rejecting silhouettes beyond a few centimetres.
float soil_contact(float3 delta, float height, float bias)
{
    float d2 = dot(delta, delta);
    float elevation = saturate((height - bias) * rsqrt(max(d2, 1e-8f)));
    return elevation * saturate(1.0f - d2 / (0.045f * 0.045f));
}

// variance-guided, tangent-plane edge-stopping a-trous wavelet denoiser:
//   pass 0 (step = 1): full 3x3 cached in 10x10 LDS (1.56 loads/thread) -> cancels 1px blue noise
//   pass 1 (step = 2): 5-tap axial cross (+/-2, 0), (0, +/-2)           -> 7x7 coverage in 4 taps
//   pass 2 (step = 4): 5-tap diagonal (+/-3, +/-3) + bent normal resolve -> seamless 13x13 disk in 4 taps
// tex     = input (bent offset * visibility, visibility)
// tex2    = meta  (view depth, age / max frames, second moment, variance)
// tex_uav = intermediate (bent offset * vis, vis) or final (bent normal, visibility)
#define DENOISE_LDS_W (THREAD_GROUP_COUNT_X + 6)
#define DENOISE_LDS_H (THREAD_GROUP_COUNT_Y + 6)
#define DENOISE_LDS_N (DENOISE_LDS_W * DENOISE_LDS_H)
groupshared float4 g_lds_ao[DENOISE_LDS_N];
groupshared float4 g_lds_normal_depth[DENOISE_LDS_N];
groupshared uint   gs_denoise_has_geo;

// Four strips of eight per ring, then the four corner blocks. The axial pass
// needs no corners. Coordinates are relative to the first output in the tile.
int2 denoise_halo_coord(uint i, uint reach)
{
    if (i < 32u * reach)
    {
        int ring = int(i >> 5u);
        int edge = (i & 8u) ? 8 + ring : -1 - ring;
        int along = int(i & 7u);
        return (i & 16u) ? int2(along, edge) : int2(edge, along);
    }

    uint corner = (i - 32u * reach) >> 2u;
    int x = int(corner % 3u);
    int y = int(corner / 3u);
    return int2((i & 1u) ? 8 + x : -1 - x, (i & 2u) ? 8 + y : -1 - y);
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint3 group_thread_id : SV_GroupThreadID, uint3 group_id : SV_GroupID)
{
    const int2        out_size   = int2(ssao_active_resolution());
    const int2        max_coord  = out_size - 1;
    const uint        thread_idx = group_thread_id.y * THREAD_GROUP_COUNT_X + group_thread_id.x;
    const int         step       = max(int(pass_uint(pass_ssao::step_size)), 1);
    const bool        is_final   = pass_bool(pass_ssao::final_pass);
    const ssao_gb_map gb_map     = ssao_make_gb_map();

    const int2   c_clamped   = min(int2(thread_id.xy), max_coord);
    const float4 meta_self   = tex2.Load(int3(c_clamped, 0));
    const bool   is_geo_self = meta_self.r < g_ssao_sky_threshold;
#if !defined(API_WEBGPU)
    // Only the final resolve distinguishes a sky tile from a sky pixel on
    // a silhouette. Intermediate passes write the same open value for both.
    if (is_final)
    {
        if (thread_idx == 0u)
        {
            gs_denoise_has_geo = 0u;
        }
        GroupMemoryBarrierWithGroupSync();
        if (WaveActiveAnyTrue(is_geo_self) && WaveIsFirstLane())
        {
            InterlockedOr(gs_denoise_has_geo, 1u);
        }
        GroupMemoryBarrierWithGroupSync();
        if (gs_denoise_has_geo == 0u)
        {
            if (all(int2(thread_id.xy) <= max_coord))
                tex_uav[thread_id.xy] = float4(0.0f, 0.0f, 1.0f, 1.0f);
            return;
        }
    }
#endif

    const uint2 gb_c = ssao_to_gbuffer_fast(uint2(c_clamped), gb_map);
    const float4 ao_c = tex.Load(int3(c_clamped, 0));
    const uint2 packed_c = tex_normal[gb_c];
    const float3 n_geo_c = ssao_unpack_guide_normal(packed_c);
    // Share both the loads and the decoded guide normals across all taps.
    // Each 8x8 group reads 100, 128 or 196 unique positions respectively.
    const int2 tile_origin = int2(group_id.xy) * int2(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y);
    const int2 lds_c       = int2(group_thread_id.xy) + 3;
    const int center       = lds_c.y * DENOISE_LDS_W + lds_c.x;
    g_lds_ao[center] = ao_c;
    g_lds_normal_depth[center] = float4(n_geo_c, meta_self.r);
    const uint reach      = min(uint(step), 3u);
    const uint halo_count = step == 1 ? 36u : (step == 2 ? 64u : 132u);
    [loop]
    for (uint i = thread_idx; i < halo_count; i += 64u)
    {
        const int2 halo = denoise_halo_coord(i, reach);
        const int idx   = (halo.y + 3) * DENOISE_LDS_W + halo.x + 3;
        const int2 q    = clamp(tile_origin + halo, int2(0, 0), max_coord);
        g_lds_ao[idx] = tex.Load(int3(q, 0));
        g_lds_normal_depth[idx] = float4(ssao_guide_normal(ssao_to_gbuffer_fast(uint2(q), gb_map)), tex2.Load(int3(q, 0)).r);
    }
    GroupMemoryBarrierWithGroupSync();

    const int2 c = int2(thread_id.xy);
    if (any(c > max_coord))
    {
        return;
    }

    if (!is_geo_self)
    {
        tex_uav[c] = is_final ? float4(gbuffer_unpack_normal(packed_c), 1.0f) : float4(0.0f, 0.0f, 0.0f, 1.0f);
        return;
    }

    const float  z_c            = meta_self.r;
    const float  age_norm       = meta_self.g;
    const float  var_c          = meta_self.a;
    const float3 nv_raw         = mul(float4(n_geo_c, 0.0f), get_view()).xyz;
    const float  nv_len2        = dot(nv_raw, nv_raw);
    const float3 nv_c           = nv_len2 > 1e-8f ? (nv_raw * rsqrt(nv_len2)) : float3(0.0f, 0.0f, -1.0f);

    const float2 inv_size   = 1.0f / float2(out_size);
    const float4 unproj     = ssao_unproject_terms();
    const float2 ray_lo     = ssao_view_ray(max(c - int(reach), int2(0, 0)), inv_size, unproj);
    const float2 ray_c      = ssao_view_ray(c, inv_size, unproj);
    const float2 ray_hi     = ssao_view_ray(min(c + int(reach), max_coord), inv_size, unproj);
    const float3 pos_v_c    = float3(ray_c * z_c, z_c);

    // adaptive plane-distance tolerance scales with world pixel footprint * wavelet step, immune to grazing slopes
    const float noisy           = saturate(1.0f - age_norm);
    const float pixel_world     = z_c * abs(unproj.y) * inv_size.y;
    const float effective_step  = step == 4 ? 3.5f : float(step);
    const float sigma_plane     = max(pixel_world * effective_step * 2.5f, 0.012f * z_c);
    const float inv_sigma_plane = rcp(max(sigma_plane, 1e-4f));

    // geometric normal stopping stays razor-sharp across 90-degree corners while passing smoothly over curved vaults/columns
    const float sigma_n         = lerp(16.0f, 9.0f, noisy);

    // variance-guided visibility stopping: averages aggressively in noisy/disoccluded regions, preserves crisp settled crevices
    const float step_decay      = step == 1 ? 1.0f : (step == 2 ? 0.80f : 0.60f);
    const float sigma_v         = sqrt(max(var_c, 1e-6f));
    const float phi_v           = lerp(2.6f, 5.0f, noisy) * step_decay;
    const float vis_floor       = lerp(0.045f, 0.14f, noisy) * step_decay;
    const float inv_phi_v       = rcp(max(phi_v * sigma_v + vis_floor, 1e-4f));

    const float center_w        = step == 1
        ? lerp(3.5f, 1.5f, saturate(noisy + sigma_v * 2.0f))
        : lerp(2.5f, 1.2f, saturate(noisy + sigma_v * 2.0f));
    float4      sum             = ao_c * center_w;
    float       wsum            = center_w;
    const bool soil = (packed_c.y & (gbuffer_terrain << 24u)) != 0u && z_c < 7.0f;
    const float contact_bias = max(0.001f, pixel_world * 0.65f);
    float contact = 0.0f;

    if (step == 1)
    {
        static const int2 offsets8[8] =
        {
            int2(-1, -1), int2(0, -1), int2(1, -1),
            int2(-1,  0),              int2(1,  0),
            int2(-1,  1), int2(0,  1), int2(1,  1)
        };
        static const float weights8[8] =
        {
            1.0f, 2.0f, 1.0f,
            2.0f,       2.0f,
            1.0f, 2.0f, 1.0f
        };

        [unroll]
        for (int j = 0; j < 8; ++j)
        {
            const int2   off     = offsets8[j];
            const int    p_idx   = (lds_c.y + off.y) * DENOISE_LDS_W + (lds_c.x + off.x);
            const float4 n_z     = g_lds_normal_depth[p_idx];
            if (n_z.w >= g_ssao_sky_threshold)
            {
                continue;
            }

            const float4 ao_q    = g_lds_ao[p_idx];
            const float2 ray_q   = ssao_tap_ray(off, ray_lo, ray_c, ray_hi);
            const float3 pos_v_q = float3(ray_q * n_z.w, n_z.w);
            const float  height  = dot(pos_v_q - pos_v_c, nv_c);
            const float  plane_d = abs(height);
            if (soil)
                contact += soil_contact(pos_v_q - pos_v_c, height, contact_bias) * (1.0f / 8.0f);

            const float  e_z     = plane_d * inv_sigma_plane;
            const float  e_n     = sigma_n * (1.0f - saturate(dot(n_z.xyz, n_geo_c)));
            const float  e_v     = abs(ao_q.w - ao_c.w) * inv_phi_v;
            const float  w       = weights8[j] * exp2(-(e_z * e_z * 1.442695f + e_n + e_v));
            sum  += ao_q * w;
            wsum += w;
        }
    }
    else
    {
        // pass 1 (step == 2): 4 axial taps (+/-2, 0), (0, +/-2)
        // pass 2 (step == 4): 4 diagonal taps (+/-3, +/-3) -> combined with pass 0+1 covers a full 13x13 disk seamlessly
        static const int2 offsets_axial[4]    = { int2(-2,  0), int2(2,  0), int2( 0, -2), int2(0, 2) };
        static const int2 offsets_diagonal[4] = { int2(-3, -3), int2(3, -3), int2(-3,  3), int2(3, 3) };
        const float tap_weight                = step == 2 ? 2.0f : 1.5f;

        [unroll]
        for (int j = 0; j < 4; ++j)
        {
            const int2  off = step == 2 ? offsets_axial[j] : offsets_diagonal[j];
            const int p_idx = center + off.y * DENOISE_LDS_W + off.x;
            const float4 n_z = g_lds_normal_depth[p_idx];
            if (n_z.w >= g_ssao_sky_threshold)
            {
                continue;
            }

            const float4 ao_q    = g_lds_ao[p_idx];
            const float2 ray_q   = ssao_tap_ray(off, ray_lo, ray_c, ray_hi);
            const float3 pos_v_q = float3(ray_q * n_z.w, n_z.w);
            const float  height  = dot(pos_v_q - pos_v_c, nv_c);
            const float  plane_d = abs(height);
            if (soil)
                contact += soil_contact(pos_v_q - pos_v_c, height, contact_bias) * (1.0f / 4.0f);

            const float  e_z     = plane_d * inv_sigma_plane;
            const float  e_n     = sigma_n * (1.0f - saturate(dot(n_z.xyz, n_geo_c)));
            const float  e_v     = abs(ao_q.w - ao_c.w) * inv_phi_v;
            const float  w       = tap_weight * exp2(-(e_z * e_z * 1.442695f + e_n + e_v));
            sum  += ao_q * w;
            wsum += w;
        }
    }

    // The finest taps get smoothed by the two wider passes. Keep the last
    // diagonal contribution small to avoid a cross around a single stem.
    float contact_weight = step == 1 ? 0.70f : (step == 2 ? 0.44f : 0.20f);
    float contact_visibility = 1.0f - contact_weight * contact * (1.0f - smoothstep(3.0f, 7.0f, z_c));
    const float4 filtered = sum * (contact_visibility / max(wsum, 1e-4f));
    if (is_final)
    {
        // reconstruct bent normal against the shading normal (matching cortao_writeResult's offset basis)
        const float3 n_shade     = gbuffer_unpack_normal(packed_c);
        const float3 direction   = n_shade * filtered.w + filtered.xyz;
        const float3 bent_normal = dot(direction, n_shade) > 1e-5f ? normalize(direction) : n_shade;
        const float  visibility  = pow(saturate(filtered.w), g_ao_power);
        tex_uav[c] = float4(bent_normal, visibility);
    }
    else
    {
        tex_uav[c] = filtered;
    }
}

#else

#define CORTAO_SAMPLE_COUNT             16
#define CORTAO_RAY_COUNT                16
#define CORTAO_OCCLUDER_LOOKUP_TABLE    1
#define CORTAO_BENT_NORMAL_LOOKUP_TABLE 1
#define CORTAO_CUSTOM_NOISE             1

#include "cortao/CORTAOMainPass.h"

// spatio-temporal 128x128 blue noise (4 independent channels via two offset RG taps + R2 progression)
// so adjacent pixels cancel cleanly in the first a-trous pass without directional wave gratings
cortao_float4 cortao_customNoise(cortao_int2 pixelCoords)
{
    float2 bn0 = tex_blue_noise.Load(int3(uint2(pixelCoords) & 127u, 0)).rg;
    float2 bn1 = tex_blue_noise.Load(int3(uint2(pixelCoords + int2(43, 11)) & 127u, 0)).rg;
    float  f   = float(buffer_frame.frame & 1023u);
    return frac(float4(bn0, bn1) + f * float4(0.75487766625f, 0.56984029100f, 0.61803398875f, 0.43015970900f));
}

// tex3 = packed depth and normal mips, tex4 = bent normal table, tex3d = occluder table
cortao_uint cortao_samplePackedData(cortao_float2 texCoords, cortao_float mipmap, cortao_uint2 size)
{
    // Keep the independent sample loads branch-free. Mask off the black
    // border after fetching inside the prepass's floor-sized mip.
    bool inside = all(texCoords >= 0.0f) && all(texCoords < 1.0f);
    uint max_mip = min(5u, uint(firstbithigh(min(size.x, size.y))));
    uint mip = uint(clamp(floor(mipmap + 0.5f), 0.0f, float(max_mip)));
    uint2 mip_size = size >> mip;
    uint2 pixel = min(uint2(saturate(texCoords) * size) >> mip, mip_size - 1u);
    uint packed = asuint(tex3.Load(int3(pixel, mip)).r);
    return inside ? packed : 0u;
}

cortao_half3 cortao_loadNormal(cortao_int2 pixelCoords)
{
    return cortao_load_view_normal(pixelCoords);
}

// r16 unorm stand in for the r16 uint table, the bits come back exactly
cortao_uint cortao_sampleOccluderLookupTable(cortao_float3 texCoords)
{
    return uint(tex3d.SampleLevel(samplers[sampler_point_clamp], texCoords, 0.0f).r * 65535.0f + 0.5f);
}

// 256x256 r8g8 unorm holding the raw snorm bytes, one texel per ray mask
cortao_half3 cortao_loadBentNormalLookupTable(cortao_uint rayBits)
{
    uint2 bytes  = uint2(tex4.Load(int3(rayBits & 0xFFu, rayBits >> 8u, 0)).rg * 255.0f + 0.5f);
    int2 values  = int2(bytes) - int2(bytes >= 128u) * 256;
    float2 xy    = max(float2(values) / 127.0f, -1.0f);
    return float3(xy, sqrt(max(0.0f, 1.0f - dot(xy, xy))));
}

void cortao_writeResult(cortao_int2 pixelCoords, cortao_half occlusion, cortao_half3 bentNormal, cortao_half3x3 tangentSpaceTransform, cortao_uint rayBits)
{
    // Filter the deviation from the receiving normal so smoothing preserves curvature.
    // An open hemisphere has no bend. A fully blocked one carries no directional weight.
    const float visibility = saturate(occlusion);
    float3 offset = 0.0f;
    if (rayBits != 0u && visibility > 0.0f)
    {
        float3 delta = normalize(bentNormal) - tangentSpaceTransform[2];
        offset = view_to_world(float3(delta.xy, -delta.z), false);
    }
    tex_uav[pixelCoords] = float4(offset * visibility, visibility);
}

CORTAOMainPassParameters cortao_main_pass_parameters()
{
    // spartan projection is left handed, x' = p00 x / z + p20, y' = p11 y / z + p21, uv.y points down
    float4 projection  = cortao_projection_terms();
    float2 resolution  = float2(ssao_active_resolution());
    float inverse_x    = 1.0f / projection.x;
    float inverse_y    = 1.0f / projection.y;
    float apparent_max = inverse_y * g_ao_screen_radius_ratio * 2.0f;

    CORTAOMainPassParameters params;
    params.packedResolution                   = cortao_packed_resolution();
    params.randomSeed                         = pcg_hash(buffer_frame.frame);
    params.normalBias                         = inverse_x / resolution.x * sqrt(2.0f);
    params.radius                             = g_ao_radius;
    params.unprojectParams                    = float4(2.0f * inverse_x, -2.0f * inverse_y, (-1.0f - projection.z) * inverse_x, (1.0f - projection.w) * inverse_y);
    params.projectionParams                   = float4(0.5f * projection.x, -0.5f * projection.y, -0.5f - 0.5f * projection.z, -0.5f + 0.5f * projection.w);
    params.maxApparentCircleRadiusCoefficient = apparent_max / sqrt(apparent_max * apparent_max + 1.0f);
    params.mipBias                            = log2(projection.y * resolution.y * 0.5f) + g_ao_mip_bias;
    params.inverseMaxSlopeCompensation        = 1.0f / g_ao_max_slope_compensation;
    params.backfaceThreshold                  = g_ao_backface_threshold;
    params.backfaceBoost                      = g_ao_backface_boost;
    params._padding0                          = 0;
    params._padding1                          = 0;
    params._padding2                          = 0;
    return params;
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    const uint2 pos = thread_id.xy;
    if (any(pos >= ssao_active_resolution()))
    {
        return;
    }

    // The prepass writes zero for sky at mip 0. Reuse the packed centre
    // depth for the receiver instead of reading the G-buffer again.
    const float linear_depth = tex3.Load(int3(pos, 0)).r;
    if (linear_depth == 0.0f)
    {
        tex_uav[pos] = float4(0, 0, 0, 1);
        return;
    }

    CORTAOMainPassParameters params = cortao_main_pass_parameters();
    // GI rays handle large occluders. Concentrate the same depth samples
    // around the small stems and stones that the rays cannot see.
    if (is_ray_traced_gi_enabled() && linear_depth < 9.0f)
    {
        uint guide = tex_normal[ssao_to_gbuffer_pixel(pos)].y;
        if ((guide & (gbuffer_terrain << 24u)) != 0u)
            params.radius = lerp(0.18f, params.radius, smoothstep(2.5f, 9.0f, linear_depth));
    }
    cortao_mainPass(pos, params, linear_depth);
}

#endif
