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
#include "common_reflections.hlsl"
#include "common_ray_surface.hlsl"
//=============================

// mirrors ignore glass over the first metres, the length of a cabin
static const float k_mirror_glass_skip = 4.0f;
// transparent instances in the tlas, seen and hidden from the primary camera
static const uint  k_glass_mask        = 0x22;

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

    // a lobe past the roughness cut is not traced, its pixel is lit from the radiance cache instead
    if (get_rt_reflection_cached(uv) >= 1.0f)
    {
        tex_uav[launch_id] = 0.0f;
        return;
    }
    ReflectionRay reflection = reflections_ray(pixel, uv, depth, checkerboard);
    float3 pos_ws            = reflection.position;
    float3 normal_ws         = reflection.normal;
    float3 R                 = reflection.direction;

    // ray origin offset scaled with camera distance, pushed along the reflection at grazing angles
    float3 to_camera      = get_camera_position() - pos_ws;
    float camera_distance = length(to_camera);
    float base_offset     = 0.001f + camera_distance * 0.0001f;
    float n_dot_v         = saturate(dot(normal_ws, reflection.view));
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
    float normal_offset = max(base_offset * 2.5f, rt_lod_offset(camera_distance) * 1.25f);
    float3 ray_origin   = pos_ws + offset_normal * normal_offset + R * base_offset * grazing_factor * 2.0f;

    RayDesc ray;
    ray.Origin    = ray_origin;
    ray.Direction = R;
    ray.TMin      = 0.0001f;
    ray.TMax      = 1000.0f;

    // the pixel's cone leaves the surface as wide as the pixel, and spreads by the pixel angle plus
    // the lobe width, textures at the hit are prefiltered to what the denoised lobe resolves anyway
    float pixel_angle = 2.0f * tan(buffer_frame.camera_fov * 0.5f) / get_render_resolution_active().x;
    float2 cone       = float2(camera_distance * pixel_angle, pixel_angle + reflection.alpha);

    HitPayload hit_record;

    // ensure geometry_infos is in pipeline layout
    if (geometry_infos[0].vertex_offset == 0xFFFFFFFF)
        return;

    // glass is solid to a ray, so a car mirror would only show the inside of the car's own windows,
    // a perfect mirror looks through the panes next to it and sees glass again further out
    bool needs_trace = true;
    if (reflection.alpha <= 0.0f)
    {
        ray.TMax = k_mirror_glass_skip;
        TraceRay(tlas, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0xFF & ~k_glass_mask, 0, 0, 0, ray, hit_record);
        needs_trace = hit_record.hit_distance < 0.0f;
        ray.TMin    = k_mirror_glass_skip;
        ray.TMax    = 1000.0f;
    }

    // All geometries share one hit group. Cluster triangle bases must not offset the shader table.
    if (needs_trace)
    {
        TraceRay(tlas, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0xFF, 0, 0, 0, ray, hit_record);
    }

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
