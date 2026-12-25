/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =====================
#include "common_reflections.hlsl"
#include "brdf.hlsl"
//================================

// reflections for gpus without ray tracing, AMD FidelityFX SDK v1.1.4 stochastic screen space reflections march
// the closest depth pyramid along the same lobe ray the ray tracer would send, the upstream kernel and its
// license are in sssr/, the light comes from last frame's lit scene and the sky fills in what the screen cannot show
// https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v1.1.4/sdk/include/FidelityFX/gpu/sssr

#if defined(SSR_SNAPSHOT)

// keeps the lit scene for the next frame, before fog and clouds, with its depth to tell what was hidden since
[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    if (any(thread_id.xy >= uint2(get_render_resolution_active())))
        return;

    float depth            = linearize_depth(tex_depth.Load(int3(thread_id.xy, 0)).r);
    tex_uav[thread_id.xy]  = validate_output(float4(tex.Load(int3(thread_id.xy, 0)).rgb, min(depth, FLT_MAX_16U)));
}

#else

#define FFX_SSSR_OPTION_INVERTED_DEPTH 1
#define FfxBoolean bool
#define FfxInt32 int
#define FfxInt32x2 int2
#define FfxUInt32 uint
#define FfxFloat32 float
#define FfxFloat32x2 float2
#define FfxFloat32x3 float3
#define FfxFloat32x4 float4
#define FfxFloat32Mat4 float4x4
#define FFX_PARAMETER_OUT out
#define FFX_PARAMETER_INOUT inout
#define FFX_MATRIX_MULTIPLY(m, v) mul(v, m)
#define FFX_SELECT(c, a, b) float3((c).x ? (a).x : (b).x, (c).y ? (a).y : (b).y, (c).z ? (a).z : (b).z)
#define ffxReciprocal rcp
#define ffxAsUInt32 asuint
#define ffxWaveActiveCountBits(x) 1u // the low occupancy exit is off, it needs wave operations
#define InvProjection get_projection_inverted

// level 0 is the depth buffer, the pyramid starts at half of it
float FFX_SSSR_LoadDepth(int2 p, int mip)
{
    return mip == 0 ? tex_depth.Load(int3(p, 0)).r : tex.Load(int3(p, mip - 1)).r;
}

float3 FFX_SSSR_LoadWorldSpaceNormal(int2 p)
{
    return get_normal((p + 0.5f) / buffer_frame.resolution_render);
}

#include "sssr/ffx_sssr_intersect.h"

static const uint  k_max_steps          = 128;
// depth behind the drawn surface that still counts as that surface, in metres and as a share of its distance
static const float k_thickness          = 0.05f;
static const float k_thickness_distance = 0.015f;
// a hit this sure is kept outright, less sure ones blend with the sky
static const float k_sure_hit           = 0.25f;

struct ScreenHit
{
    float3 position;
    float3 light;
    float  confidence; // 0 the screen does not know, 1 this is what the ray meets
    bool   emitter;
    bool   sky;        // the ray reached open sky without passing behind anything
};

// last frame's light at a point that is on screen now, false where it was hidden or outside the view
bool load_light(int2 texel, float2 screen_uv, out float3 light)
{
    light = 0.0f;
    float4 velocity    = tex_velocity.Load(int3(texel, 0));
    float2 previous_uv = screen_uv + (buffer_frame.taa_jitter_previous - buffer_frame.taa_jitter_current - velocity.xy) * float2(0.5f, -0.5f);
    if (any(previous_uv <= 0.0f) || any(previous_uv >= 1.0f))
        return false;

    float2 active   = max(floor(buffer_frame.resolution_render * buffer_frame.resolution_scale_previous), 1.0f);
    float2 pixel    = clamp(previous_uv * active, 0.5f, active - 0.5f);
    float4 history  = tex2.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), pixel / buffer_frame.resolution_render, 0);
    float  expected = abs(velocity.w);
    light           = history.rgb;
    return abs(history.a - expected) < expected * 0.05f + 0.05f;
}

ScreenHit march(ReflectionRay ray, uint2 texel, float depth)
{
    ScreenHit result = (ScreenHit)0;

    float2 screen    = get_render_resolution_active();
    float3 origin    = float3((texel + 0.5f) / screen, depth);
    float3 origin_vs = FFX_SSSR_ScreenSpaceToViewSpace(origin);
    float3 dir_vs    = mul(float4(ray.direction, 0.0f), get_view()).xyz;

    // a ray towards the camera must not cross its plane, the projection flips there
    float reach      = dir_vs.z < 0.0f ? min(1.0f, 0.5f * origin_vs.z / -dir_vs.z) : 1.0f;
    // the projection carries the jitter and its inverse does not, so both ends go through it and it cancels out
    float3 direction = ProjectDirection(origin_vs, dir_vs * reach, ProjectPosition(origin_vs, get_projection()), get_projection());

    bool finished;
    float3 hit = FFX_SSSR_HierarchicalRaymarch(origin, direction, true, screen, 0, 0u, k_max_steps, finished);
    if (any(hit.xy <= 0.0f) || any(hit.xy >= 1.0f))
        return result;

    int2  hit_texel = int2(hit.xy * screen);
    float surface   = FFX_SSSR_LoadDepth(hit_texel, 0);
    if (surface <= 0.0f)
    {
        result.sky = direction.z < 0.0f && hit.z <= 1e-6f;
        return result;
    }

    float thickness = k_thickness + k_thickness_distance * linearize_depth(surface);
    float confidence = FFX_SSSR_ValidateHit(hit, origin.xy, ray.direction, screen, thickness);
    if (confidence <= 0.0f || !load_light(hit_texel, hit.xy, result.light))
        return result;

    result.confidence = saturate(confidence / k_sure_hit);
    result.position   = get_position(surface, hit.xy);
    result.emitter    = any(tex_emissive.Load(int3(hit_texel, 0)).rgb > 1e-4f);
    return result;
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    uint2 active_resolution = max(uint2(floor(float2(resolution) * buffer_frame.resolution_scale)), uint2(1u, 1u));

    // the same packed layout the rays use
    bool  checkerboard    = pass_bool(pass_reflections_ssr::checkerboard);
    uint2 pixel           = checkerboard ? reflections_checkerboard_pixel(thread_id.xy) : thread_id.xy;
    tex_uav[thread_id.xy] = 0.0f;
    if (any(pixel >= active_resolution))
        return;

    float2 uv = (pixel + 0.5f) / resolution;
    // at half resolution the uv sits on the corner of four texels, the march has to start from the one it took the depth of
    uint2 texel  = gbuffer_texel(uv);
    float depth  = tex_depth.Load(int3(texel, 0)).r;
    if (depth <= 0.0f)
        return;

    ReflectionRay ray = reflections_ray(pixel, uv, depth, checkerboard);
    ScreenHit hit     = (ScreenHit)0;
    if (pass_bool(pass_reflections_ssr::history_valid))
    {
        hit = march(ray, texel, depth);
    }
    float hit_distance = max(length(hit.position - ray.position), 1e-3f);

    // the sky stands in for what the screen cannot show, dimmed by how much of it the surface can see
    float visibility = 1.0f;
    if (!hit.sky && !material_is_open_water(material_parameters[get_material_index(uv)]))
    {
        float3 bent_normal = ray.normal;
        visibility         = gbuffer_unpack_material(tex_material[gbuffer_texel(uv)]).a;
        if (is_ssao_enabled())
        {
            float4 occlusion = tex_ssao.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0);
            if (!any(isnan(occlusion.rgb)) && dot(occlusion.rgb, occlusion.rgb) > 1e-6f)
                bent_normal = normalize(occlusion.rgb);
            visibility = min(visibility, occlusion.a);
        }
        visibility = specular_occlusion_bent(bent_normal, visibility, ray.direction, saturate(dot(ray.normal, ray.view)), ray.roughness, ray.roughness * ray.roughness);
    }

    float4 result = 0.0f;
    if (hit.confidence < 1.0f)
    {
        result = reflections_resolve_sky(tex3, pass_float(pass_reflections_ssr::mip_count), visibility, uv, ray.position, ray.direction, ray.roughness, ray.coat, ray.alpha);
    }
    if (hit.confidence > 0.0f)
    {
        float3 direction = (hit.position - ray.position) / hit_distance;
        float4 lit       = reflections_resolve(hit.emitter ? (float3)0.0f : hit.light, hit.emitter ? hit.light : (float3)0.0f, uv, ray.position, direction, hit_distance, ray.roughness, ray.coat, ray.alpha);
        result           = float4(lerp(result.rgb, lit.rgb, hit.confidence), lit.a);
    }
    tex_uav[thread_id.xy] = result;
}

#endif
