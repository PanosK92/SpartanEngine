/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common.hlsl"

// AMD FidelityFX SDK v1.1.4 reflection denoiser. The upstream kernels and
// their license are in dnsr/. Only the full precision kernels are used.
// The tile-list wrappers are replaced by a 2D dispatch. Reprojection also
// initializes rejected history UVs and synchronizes shared memory reuse.
// https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v1.1.4/sdk/include/FidelityFX/gpu/denoiser
#define FFX_HLSL 1
#define FfxBoolean bool
#define FfxInt32 int
#define FfxInt32x2 int2
#define FfxInt32x3 int3
#define FfxUInt32 uint
#define FfxUInt32x2 uint2
#define FfxFloat32 float
#define FfxFloat32x2 float2
#define FfxFloat32x3 float3
#define FfxFloat32x4 float4
#define FfxFloat32Mat4 float4x4
#define FFX_PARAMETER_OUT out
#define FFX_GROUPSHARED groupshared
#define FFX_GROUP_MEMORY_BARRIER GroupMemoryBarrierWithGroupSync()
#define FFX_MATRIX_MULTIPLY(m, v) mul(v, m)
#define FFX_SELECT(c, a, b) uint2((c).x ? (a).x : (b).x, (c).y ? (a).y : (b).y)
#define ffxF32ToF16 f32tof16
#define ffxFract frac
#define ffxLerp lerp
#define InvProjection dnsr_projection_inverted
#define InvView get_view_inverted
#define PrevViewProjection get_view_projection_previous

// The frame's inverse projection has no jitter, but the depth and the previous
// view projection do. Remove the current jitter here, or the virtual hit point
// lands off by it and the reflection history slides every frame.
float4x4 dnsr_projection_inverted()
{
    float4x4 m = get_projection_inverted();
    m[3] -= buffer_frame.taa_jitter_current.x * m[0] + buffer_frame.taa_jitter_current.y * m[1];
    return m;
}

uint2 RenderSize() { return uint2(pass_uint(pass_dnsr::width), pass_uint(pass_dnsr::height)); }
float2 InverseRenderSize() { return rcp(float2(RenderSize())); }
int2 dnsr_pixel(int2 p) { return clamp(p, 0, int2(RenderSize()) - 1); }
float2 dnsr_uv(int2 p)
{
    return (float2(dnsr_pixel(p)) + 0.5f) * InverseRenderSize() * get_render_resolution_active() / buffer_frame.resolution_render;
}

float dnsr_depth(float2 uv) { return tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r; }

float RoughnessThreshold()
{
#if defined(DNSR_REPROJECT)
    if (!pass_bool(pass_dnsr::history_valid))
        return -1.0f;
#endif
    return 1.01f;
}

// Keep history in scene units. Use a common exposure for current and
// reprojected radiance so the filter thresholds work indoors and outdoors.
float dnsr_scale()
{
    // Reflections are incident radiance before the BRDF. Normalize the filter's
    // luminance thresholds to a dielectric with 4% reflectance, then undo it.
    return max(0.04f * LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-6f);
}
float3 dnsr_radiance(float3 c) { return clamp(c * dnsr_scale(), 0.0f, 60000.0f); }
float FFX_DNSR_Reflections_LoadRoughness(int2 p)
{
    float2 uv = dnsr_uv(p);
    if (dnsr_depth(uv) <= 0.0f || get_rt_reflection_cached(uv) >= 1.0f)
        return 2.0f;
    float coat, alpha;
    get_rt_reflection_roughness(uv, coat, alpha);
    return alpha;
}
float3 FFX_DNSR_Reflections_LoadRadiance(int2 p)
{
#if defined(DNSR_RESOLVE)
    return tex[dnsr_pixel(p)].rgb;
#else
    return dnsr_radiance(tex[dnsr_pixel(p)].rgb);
#endif
}

#define FFX_DNSR_REFLECTIONS_ESTIMATES_LOCAL_NEIGHBORHOOD
#include "dnsr/ffx_denoiser_reflections_common.h"

#if defined(DNSR_REPROJECT)
float FFX_DNSR_Reflections_LoadDepth(int2 p) { return dnsr_depth(dnsr_uv(p)); }
float3 FFX_DNSR_Reflections_LoadWorldSpaceNormal(int2 p) { return get_normal(dnsr_uv(p)); }
float FFX_DNSR_Reflections_LoadRayLength(int2 p) { return abs(tex[dnsr_pixel(p)].a); }
float2 FFX_DNSR_Reflections_LoadMotionVector(int2 p)
{
    float2 velocity = tex_velocity.SampleLevel(GET_SAMPLER(sampler_point_clamp), dnsr_uv(p), 0).xy;
    return (buffer_frame.taa_jitter_previous - buffer_frame.taa_jitter_current - velocity) * float2(0.5f, -0.5f);
}

float2 dnsr_history_uv(float2 uv)
{
    uint2 size;
    tex2.GetDimensions(size.x, size.y);
    return clamp(uv * RenderSize(), 0.5f, float2(RenderSize()) - 0.5f) / size;
}

float3 FFX_DNSR_Reflections_LoadRadianceHistory(int2 p) { return dnsr_radiance(tex2[dnsr_pixel(p)].rgb); }
float3 FFX_DNSR_Reflections_LoadWorldSpaceNormalHistory(int2 p) { return tex3[dnsr_pixel(p)].xyz; }
float FFX_DNSR_Reflections_LoadDepthHistory(int2 p) { return tex4[dnsr_pixel(p)].x; }
float3 FFX_DNSR_Reflections_SampleRadianceHistory(float2 uv) { return dnsr_radiance(tex2.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), dnsr_history_uv(uv), 0).rgb); }
float FFX_DNSR_Reflections_SampleVarianceHistory(float2 uv) { return tex2.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), dnsr_history_uv(uv), 0).a; }
float3 FFX_DNSR_Reflections_SampleWorldSpaceNormalHistory(float2 uv) { return tex3.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), dnsr_history_uv(uv), 0).xyz; }
float FFX_DNSR_Reflections_SampleRoughnessHistory(float2 uv) { return tex3.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), dnsr_history_uv(uv), 0).w; }
float FFX_DNSR_Reflections_SampleDepthHistory(float2 uv) { return tex4.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), dnsr_history_uv(uv), 0).x; }
float FFX_DNSR_Reflections_SampleNumSamplesHistory(float2 uv) { return tex4.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), dnsr_history_uv(uv), 0).y; }

// Pack RGB and variance in one store. On a reset no previous sample is read.
static float4 dnsr_previous = float4(0, 0, 0, 1);
static float dnsr_samples = 1.0f;
void FFX_DNSR_Reflections_StoreVariance(int2 p, float v) { dnsr_previous.a = v; }
void FFX_DNSR_Reflections_StoreNumSamples(int2 p, float v) { dnsr_samples = v; }
void FFX_DNSR_Reflections_StoreRadianceReprojected(int2 p, float3 v) { dnsr_previous.rgb = v; }
void FFX_DNSR_Reflections_StoreAverageRadiance(int2 p, float3 v) { tex_uav3[p] = float4(v, 0); }
#include "dnsr/ffx_denoiser_reflections_reproject.h"
#else
float3 FFX_DNSR_Reflections_SampleAverageRadiance(float2 uv)
{
    uint2 size;
    tex3.GetDimensions(size.x, size.y);
    uint2 active = (RenderSize() + 7) / 8;
    float2 tile_uv = clamp(uv * active, 0.5f, float2(active) - 0.5f) / size;
    return tex3.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), tile_uv, 0).rgb;
}
#if defined(DNSR_PREFILTER)
float3 LoadRadiance(int3 p) { return FFX_DNSR_Reflections_LoadRadiance(p.xy); }
float LoadVariance(int3 p) { return tex2[dnsr_pixel(p.xy)].a; }
float3 FFX_DENOISER_LoadWorldSpaceNormal(int2 p) { return get_normal(dnsr_uv(p)); }
float FFX_DENOISER_LoadDepth(int2 p, int mip) { return dnsr_depth(dnsr_uv(p)); }
void FFX_DNSR_Reflections_StorePrefilteredReflections(int2 p, float3 c, float v)
{
    if (all(uint2(p) < RenderSize()))
        tex_uav[p] = float4(c, v);
}
#include "dnsr/ffx_denoiser_reflections_prefilter.h"
#else
float FFX_DNSR_Reflections_LoadVariance(int2 p) { return tex[dnsr_pixel(p)].a; }
float FFX_DNSR_Reflections_LoadNumSamples(int2 p) { return tex4[dnsr_pixel(p)].r; }
float3 FFX_DNSR_Reflections_LoadRadianceReprojected(int2 p) { return tex2[dnsr_pixel(p)].rgb; }
void FFX_DNSR_Reflections_StoreTemporalAccumulation(int2 p, float3 c, float v)
{
    if (any(uint2(p) >= RenderSize()))
        return;
    float2 uv = dnsr_uv(p);
    float roughness = FFX_DNSR_Reflections_LoadRoughness(p);
    float3 result = roughness <= 1.0f ? c / dnsr_scale() : 0.0f;
    // a perfect mirror has no noise, keep the traced radiance the target still holds
    if (roughness <= 0.0f)
        result = max(tex_uav[p].rgb, 0.0f);
    tex_uav[p]  = float4(result, 1.0f);
    tex_uav2[p] = float4(result, v);
    tex_uav3[p] = float4(get_normal(uv), roughness);
    tex_uav4[p] = float4(dnsr_depth(uv), tex4[p].r, 0, 0);
}
#include "dnsr/ffx_denoiser_reflections_resolve_temporal.h"
#endif
#endif

// Spartan dispatches a 2D grid. Keep out-of-bounds lanes alive across
// group barriers and clamp the neighborhood loads at the active rectangle.
[numthreads(8, 8, 1)]
void main_cs(uint3 id : SV_DispatchThreadID, uint3 lane : SV_GroupThreadID)
{
    const float stability = pass_float(pass_dnsr::stability);
#if defined(DNSR_REPROJECT)
    FFX_DNSR_Reflections_Reproject(id.xy, lane.xy, RenderSize(), stability, 32);
    if (all(id.xy < RenderSize()))
    {
        tex_uav[id.xy]  = dnsr_previous;
        tex_uav2[id.xy] = dnsr_samples;
    }
#elif defined(DNSR_PREFILTER)
    FFX_DNSR_Reflections_Prefilter(id.xy, lane.xy, RenderSize());
#else
    FFX_DNSR_Reflections_ResolveTemporal(id.xy, lane.xy, RenderSize(), InverseRenderSize(), stability);
#endif
}
