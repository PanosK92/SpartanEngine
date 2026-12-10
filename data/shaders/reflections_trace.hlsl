/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef DEBUG_RAY_TRACING
#define DEBUG_RAY_TRACING 0 // 1 = green hit, red miss, blue no geometry
#endif

//= INCLUDES ==================
#include "common.hlsl"
#include "common_ray_surface.hlsl"
//=============================

// Hash-based Owen-scrambled 2D Sobol (Burley 2020 JCGT / Laine-Karras permutation):
// per-pixel independent seed eliminates diagonal wave scrolling ("river" drift) while
// hitting 4/4 (2x2), 16/16 (4x4), and 64/64 (8x8) strata across consecutive frames for NRD REBLUR
uint reflections_pcg_hash(uint v)
{
    uint state = v * 747796405u + 2891336453u;
    uint word  = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

uint reflections_laine_karras(uint x, uint seed)
{
    x += seed;
    x ^= x * 0x6c50b47cu;
    x ^= x * 0xb82f1e52u;
    x ^= x * 0xc7afe638u;
    x ^= x * 0x8d22f6e6u;
    return x;
}

uint reflections_owen_scramble(uint x, uint seed)
{
    return reversebits(reflections_laine_karras(reversebits(x), seed));
}

float2 reflections_sobol_2d(uint2 pixel, uint sample_index)
{
    uint seed0 = reflections_pcg_hash(pixel.x ^ reflections_pcg_hash(pixel.y ^ 0x9e3779b9u));
    uint seed1 = reflections_pcg_hash(seed0 ^ 0x85ebca6bu);
    uint seed2 = reflections_pcg_hash(seed1 ^ 0xc2b2ae35u);

    uint y_bits = sample_index;
    y_bits ^= (y_bits & 0xAAAAAAAAu) >> 1u;
    y_bits ^= (y_bits & 0xCCCCCCCCu) >> 2u;
    y_bits ^= (y_bits & 0xF0F0F0F0u) >> 4u;
    y_bits ^= (y_bits & 0xFF00FF00u) >> 8u;
    y_bits ^=  y_bits                >> 16u;

    uint x = reflections_owen_scramble(reversebits(sample_index), seed1);
    uint y = reflections_owen_scramble(reversebits(y_bits),       seed2);
    return float2(x >> 8u, y >> 8u) * (1.0f / 16777216.0f);
}

[shader("raygeneration")]
void ray_gen()
{
    uint2 launch_id = DispatchRaysIndex().xy;
    uint2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    uint2 active_resolution = max(uint2(floor(float2(resolution) * buffer_frame.resolution_scale)), uint2(1u, 1u));

    // a launch narrower than the active rect is checkerboarded, each launch column traces one pixel of a horizontal pair
    bool checkerboard = DispatchRaysDimensions().x < active_resolution.x;
    uint2 pixel       = checkerboard ? reflections_checkerboard_pixel(launch_id) : launch_id;
    if (any(pixel >= active_resolution))
    {
        tex_uav[launch_id] = 0.0f;
        return;
    }
    float2 uv = (pixel + 0.5f) / resolution;

    // early out for sky
    float depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
    if (depth <= 0.0f)
    {
#if DEBUG_RAY_TRACING == 1
        tex_uav[launch_id] = float4(0, 0, 1, 1);
#else
        tex_uav[launch_id] = float4(0, 0, 0, 0);
#endif
        return;
    }

    float3 pos_ws    = get_position(depth, render_uv_to_screen_uv(uv));
    float3 normal_ws = get_normal(uv);
    float3 V         = normalize(get_camera_position() - pos_ws);

    // the lobe the tracer carries, its roughness drives the ray spread, the vndf sampler is mirror sharp at roughness 0
    MaterialParameters mat = material_parameters[get_material_index(uv)];
    // a lobe past the roughness cut is not traced, its pixel is lit from the radiance cache instead
    if (get_rt_reflection_cached(uv) >= 1.0f)
    {
        tex_uav[launch_id] = 0.0f;
        return;
    }
    float coat;
    float roughness = get_rt_reflection_roughness(uv, coat);

    // Rough lobes still need scene visibility. Sample their full width instead of
    // capping the spread and handing them back to an unoccluded sky probe.
    float alpha = ggx_alpha_from_roughness(roughness);

    // Owen-scrambled 2D Sobol per pixel eliminates directional wave scrolling while converging rapidly in NRD REBLUR;
    // under checkerboard each pixel is only traced every second frame, so shift frame by 1 to keep full Sobol stratification;
    // gently trim the extreme grazing GGX tail on glossy/brushed metals to cut high-variance firefly rays
    uint sample_index = checkerboard ? (buffer_frame.frame >> 1u) : buffer_frame.frame;
    float2 xi         = reflections_sobol_2d(pixel, sample_index);
    xi.x     *= lerp(0.95f, 0.45f, smoothstep(0.06f, 0.35f, roughness));

    // sample a microfacet normal and reflect about it to turn the mirror ray into a glossy lobe
    float3 tangent   = normalize(cross(abs(normal_ws.y) < 0.999f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f), normal_ws));
    float3 bitangent = cross(normal_ws, tangent);
    float3 v_local   = float3(dot(V, tangent), dot(V, bitangent), dot(V, normal_ws));
    v_local.z        = max(v_local.z, 1e-4f);
    float3 h_local   = ggx_vndf_sample(v_local, xi, alpha);
    float3 H         = h_local.x * tangent + h_local.y * bitangent + h_local.z * normal_ws;
    float3 R         = reflect(-V, H);

    // a grazing sample can push the ray below the surface, fall back to the mirror direction
    if (dot(R, normal_ws) <= 0.0f)
    {
        R = reflect(-V, normal_ws);
    }

    // the sea mostly reflects sky, and misses already sample it prefiltered by roughness, a jittered lobe only adds sparkle noise
    // the sea surface is not in the tlas either, a wave slope reflecting below the horizon would pass through it and return the seabed
    // on real water that ray meets the next wave and mirrors the sky above it, so fold it back over the horizon
    bool is_water = (mat.flags & (1u << 13)) != 0;
    if (is_water && buffer_frame.ocean_enabled > 0.5f)
    {
        R   = reflect(-V, normal_ws);
        R.y = max(abs(R.y), 0.01f);
    }

    // ray origin offset scaled with camera distance, pushed along the reflection at grazing angles
    float3 to_camera      = get_camera_position() - pos_ws;
    float camera_distance = length(to_camera);
    float base_offset     = 0.001f + camera_distance * 0.0001f;
    float n_dot_v         = saturate(dot(normal_ws, V));
    float grazing_factor  = 1.0f - n_dot_v;

    // the blas holds the full detail mesh while the g-buffer drew a lod, the lod error is along the drawn surface
    // so the offset follows its geometric normal, the visible side faces the camera
    float3 offset_normal = get_geometric_normal(uv);
    if (dot(offset_normal, offset_normal) == 0.0f)
    {
        offset_normal = normal_ws;
    }
    if (dot(offset_normal, to_camera) < 0.0f)
    {
        offset_normal = -offset_normal;
    }
    float normal_offset = max(base_offset * 2.5f, rt_lod_shadow_offset(camera_distance) * 1.25f);
    float3 ray_origin   = pos_ws + offset_normal * normal_offset + R * base_offset * grazing_factor * 2.0f;

    RayDesc ray;
    ray.Origin    = ray_origin;
    ray.Direction = normalize(R);
    ray.TMin      = 0.0001f;
    ray.TMax      = 1000.0f;

    // the pixel's cone leaves the surface as wide as the pixel, and spreads by the pixel angle plus
    // the lobe width, textures at the hit are prefiltered to what the denoised lobe resolves anyway
    float pixel_angle = 2.0f * tan(buffer_frame.camera_fov * 0.5f) / get_render_resolution_active().x;
    float2 cone       = float2(camera_distance * pixel_angle, pixel_angle + alpha);

    HitPayload hit_record;

    // ensure geometry_infos is in pipeline layout
    if (geometry_infos[0].vertex_offset == 0xFFFFFFFF)
        return;

    TraceRay(tlas, RAY_FLAG_NONE, 0xFF, 0, 1, 0, ray, hit_record);

#if DEBUG_RAY_TRACING == 1
    tex_uav[launch_id] = hit_record.hit_distance >= 0.0f ? float4(0, 1, 0, 1) : float4(1, 0, 0, 1);
#else
    float hit_distance = hit_record.hit_distance;
    uint instance      = hit_record.instance_index;
    uint primitive     = hit_record.primitive_index;
    uint barycentrics  = hit_record.barycentrics_packed;
    if (hit_distance < 0.0f)
    {
        // zero distance marks a miss, the direction goes in position for sky sampling, shade reads nothing else
        tex_uav[launch_id] = float4(ray.Direction, 0.0f);
        return;
    }

    RaySurface surface  = ray_surface_reconstruct(hit_distance, instance, primitive, unpack_hit_barycentrics(barycentrics), ray, cone);
    tex_uav[launch_id]  = float4(surface.position, surface.hit_distance);
    tex_uav2[launch_id] = float4(surface.normal, pack_material_index(surface.material_index));
    tex_uav3[launch_id] = float4(surface.albedo, surface.roughness);
    tex_uav4[launch_id] = float4(surface.emission, surface.metallic);
#endif
}
