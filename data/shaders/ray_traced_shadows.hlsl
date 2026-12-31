/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============
#include "common.hlsl"
#include "rt_visibility.hlsl"
#include "ray_traced_shadows_sampling.hlsl"
#include "distant_shadows.hlsl"
//==========================

// blockers beyond this distance are treated as non occluding, prunes traversal through the far tlas
static const float SHADOW_RAY_MAX_DISTANCE = 200.0f;

// Inline queries resolve foliage cutouts here. The pipeline's shared hit group is unused.
float2 trace_opaque_shadow(float3 origin, float3 direction, float t_max)
{
    float hit_distance = rt_trace_foliage_shadow(origin, direction, t_max);
    if (hit_distance >= 0.0f)
    {
        return float2(0.0f, hit_distance);
    }

    return float2(1.0f, 0.0f);
}

// Fast hardware-only opaque shadow query for distant receivers (> 55 m) where individual leaf cutouts are sub-pixel.
float2 trace_fast_opaque_shadow(float3 origin, float3 direction, float t_max)
{
    RayDesc ray;
    ray.Origin    = origin;
    ray.Direction = direction;
    ray.TMin      = 0.001f;
    ray.TMax      = max(t_max, 0.001f);
    RayQuery<RT_TRIANGLE_FLAGS | RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> query;
    query.TraceRayInline(tlas, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0x11, ray);
    query.Proceed();
    if (query.CommittedStatus() != COMMITTED_NOTHING)
    {
        return float2(0.0f, query.CommittedRayT());
    }
    return float2(1.0f, 0.0f);
}

// rgb visibility through the glass in xyz, distance to the nearest glass hit in w, negative when the ray crossed none
float4 trace_glass_shadow(float visibility, float3 origin, float3 direction, float t_max)
{
    if (visibility <= 0.0f)
    {
        return float4(0.0f, 0.0f, 0.0f, -1.0f);
    }

    RtTransmittance glass = rt_trace_transmittance(origin, direction, t_max);
    return float4(visibility * glass.color, glass.distance);
}

// an opaque blocker sizes the penumbra, a pixel dimmed only by glass uses the glass, sigma treats it as blocked
// there and carries the colour through its translucency signal, zero means nothing was hit
float shadow_blocker_distance(bool opaque_hit, float opaque_distance, float glass_distance)
{
    return opaque_hit ? opaque_distance : max(glass_distance, 0.0f);
}

void write_local_shadow(uint2 pixel, uint slice, float3 visibility, float blocker_distance)
{
    tex_uav_rt_shadows_local[uint3(pixel, slice)] = shadow_mask_pack(visibility, blocker_distance);
}

// Fixed stratified samples keep stationary shadows stable. Long showroom tubes need
// most of the samples along their long axis, while panels sample both dimensions.
// Area lights bypass SIGMA, so each checkerboard pixel evaluates all 4 fast opaque strata
// (still 4x fewer rays than full-rate) to avoid stratum-splitting bands on thin geometry.
static const uint AREA_SHADOW_SAMPLES = 4u;

float2 area_shadow_rect_uv(uint sample_index, uint loop_index, float width, float height, uint2 cell)
{
    // Use a 2x2 grid for square/near-square softboxes so penumbras never split into 4 vertical stripes;
    // keep 4x1 / 1x4 only for genuinely elongated showroom tubes.
    uint nx = 2u;
    if (width >= height * 2.2f)
    {
        nx = AREA_SHADOW_SAMPLES;
    }
    else if (height >= width * 2.2f)
    {
        nx = 1u;
    }
    uint ny = AREA_SHADOW_SAMPLES / nx;

    // 128x128 RG blue noise on contiguous checkerboard cell coordinates keeps spatial error isotropic
    // at high frequencies so light.hlsl's bilateral blur removes it cleanly without temporal flicker.
    // Ray Reconstruction averages over time instead, noise that stays put looks like texture to it.
    float2 bn          = noise_blue2(float2(cell), pass_bool(pass_ray_traced_shadows::temporal_noise));
    float2 jitter      = frac(bn + float(loop_index) * float2(0.75487766625f, 0.56984029100f)) - 0.5f;
    float2 cell_center = float2(sample_index % nx, sample_index / nx) + 0.5f;
    return (cell_center + jitter * 0.90f) / float2(nx, ny) - 0.5f;
}

void trace_local_light_shadow(uint2 launch_id, uint slice, LightParameters light, float3 ray_origin, float camera_distance, bool checkerboard)
{
    bool is_area = (light.flags & (1u << 6)) != 0u;
    float3 to_light = light.position - ray_origin;
    float dist_to_light = length(to_light);
    if (dist_to_light < 0.001f)
        return;

    float3 area_right = float3(0.0f, 0.0f, 0.0f);
    float3 area_up = float3(0.0f, 0.0f, 0.0f);
    if (is_area)
    {
        // Area emitters are one-sided, matching Light::compute_attenuation_area.
        if (dot(-to_light, light.direction) <= 0.0f)
            return;
        area_right = light.direction_right;
        area_up = light.area_up;
        float3 from_center = -to_light;
        float3 closest = light.position
            + area_right * clamp(dot(from_center, area_right), -light.area_width * 0.5f, light.area_width * 0.5f)
            + area_up * clamp(dot(from_center, area_up), -light.area_height * 0.5f, light.area_height * 0.5f);
        dist_to_light = length(closest - ray_origin);
    }
    if (dist_to_light >= light.range)
        return;

    // Stop before the fixture around the emitter, without ignoring nearby blockers
    // at the receiver (car seats, body panels and tire contacts must still occlude).
    float emitter_safety = is_area
        ? min(min(light.area_width, light.area_height) * 0.5f, 0.08f) + 0.01f
        : 0.01f;
    // Area lights bypass SIGMA and rely on the 2x2 checkerboard fill plus light.hlsl bilateral blur.
    // Tracing all 4 strata per checkerboard pixel still uses 4x fewer rays than full-rate while
    // eliminating stratum-splitting bands even on thin depth-discontinuous geometry (e.g. car side skirts).
    uint2 cell         = checkerboard ? (launch_id >> 1u) : launch_id;
    uint  sample_count = is_area ? AREA_SHADOW_SAMPLES : 1u;
    float visibility_sum = 0.0f;
    float hit_min = SHADOW_RAY_MAX_DISTANCE;
    bool any_hit = false;
    for (uint s = 0u; s < sample_count; s++)
    {
        float3 target = light.position;
        if (is_area)
        {
            float2 rect_uv = area_shadow_rect_uv(s, s, light.area_width, light.area_height, cell);
            target += area_right * rect_uv.x * light.area_width + area_up * rect_uv.y * light.area_height;
        }
        float3 to_sample = target - ray_origin;
        float distance = length(to_sample);
        float2 vis = float2(1.0f, 0.0f);
        if (distance > emitter_safety + 0.001f)
        {
            float ray_max = min(distance - emitter_safety, SHADOW_RAY_MAX_DISTANCE);
            if (is_area)
            {
                // Indoor/showroom area fixtures bypass SIGMA and never need per-leaf alpha cutouts;
                // hardware-only FORCE_OPAQUE + ACCEPT_FIRST_HIT runs purely in RT Core silicon.
                vis = trace_fast_opaque_shadow(ray_origin, to_sample / distance, ray_max);
            }
            else
            {
                vis = trace_opaque_shadow(ray_origin, to_sample / distance, ray_max);
            }
        }
        visibility_sum += vis.x;
        if (vis.x < 1.0f)
        {
            hit_min = min(hit_min, vis.y);
            any_hit = true;
        }
    }
    float center_distance = length(to_light);
    float vis_avg         = visibility_sum / float(sample_count);
    float glass_t_max     = min(max(center_distance - emitter_safety, 0.001f), SHADOW_RAY_MAX_DISTANCE);
    float4 visibility     = float4(vis_avg.xxx, -1.0f);
    [branch] if (vis_avg > 0.0f && !is_area && camera_distance < 10.0f && center_distance < 8.0f)
        visibility = trace_glass_shadow(vis_avg, ray_origin, to_light / center_distance, glass_t_max);
    write_local_shadow(launch_id, slice, visibility.rgb, shadow_blocker_distance(any_hit, hit_min, visibility.w));
}

// Keep the normal bias camera-relative until the final addition for the TLAS.
// At several kilometres from the origin, a millimetre spans only a few float values.
float3 shadow_ray_origin(float3 position_relative, float3 normal, float offset)
{
    precise float3 origin = get_camera_position() + (position_relative + normal * offset);
    return origin;
}

[shader("raygeneration")]
void ray_gen()
{
    // Checkerboard the ray tracing
    uint2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    uint2 active_resolution = max(uint2(floor(float2(resolution) * buffer_frame.resolution_scale)), uint2(1u, 1u));
    uint2 launch_id         = DispatchRaysIndex().xy;
    bool checkerboard       = any(DispatchRaysDimensions().xy < active_resolution);
    uint2 phase             = uint2(buffer_frame.frame & 1u, (buffer_frame.frame >> 1u) & 1u);
    uint2 pixel             = checkerboard ? launch_id * 2u + min(phase, active_resolution - 1u) : launch_id;
    if (any(pixel >= active_resolution))
    {
        return;
    }
    float2 uv = rt_shadow_receiver_uv(pixel, float2(resolution));

    [unroll]
    for (uint clear_slice = 0; clear_slice < nrd_local_shadow_max; clear_slice++)
    {
        if (pass_uint(pass_ray_traced_shadows::local_shadow_lights + clear_slice) != 0u)
            write_local_shadow(pixel, clear_slice, 1.0f, 0.0f);
    }

    float depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
    if (depth <= 0.0f)
    {
        tex_uav[pixel] = shadow_mask_pack(1.0f, 0.0f);
        return;
    }

    // The inverse projection predates jitter. Unproject relative to the eye as in
    // the visibility pass so a large world translation never enters the divide.
    float2 ndc          = uv_to_ndc(render_uv_to_screen_uv(uv)) - buffer_frame.taa_jitter_current;
    float4 view         = mul(float4(ndc, depth, 1.0f), get_projection_inverted());
    float3 pos_relative = mul(view.xyz / view.w, (float3x3)get_view_inverted());
    float3 pos_ws       = get_camera_position() + pos_relative;
    float3 normal_ws    = get_normal(uv);
    uint material_index = get_material_index(uv);
    MaterialParameters material = material_parameters[material_index];
    Surface receiver;
    receiver.flags    = material.flags;
    receiver.position = pos_ws;
    receiver.normal   = normal_ws;
    bool has_scattering = material.subsurface_scattering > 0.0f;
    bool thin_foliage = has_scattering && receiver.is_foliage();

    float3 to_camera      = -pos_relative;
    float camera_distance = length(to_camera);

    float base_offset     = 0.01f + camera_distance * 0.0001f;

    // the lod error is along the drawn surface, so the offset follows its geometric normal, the visible side faces the camera
    float3 offset_normal = get_geometric_normal(uv);
    if (dot(offset_normal, offset_normal) == 0.0f)
    {
        offset_normal = normal_ws;
    }
    if (dot(offset_normal, to_camera) < 0.0f)
    {
        offset_normal = -offset_normal;
    }

    {
        // slot 0 holds a local light when the world has no sun, and a sun that is off, dark or shadowless is never
        // shadowed by the lighting pass, the denoise makes the same call from the same entry
        LightParameters sun = light_parameters[0];
        bool sun_casts      = (sun.flags & (1u << 0)) != 0u && (sun.flags & (1u << 3)) != 0u && sun.intensity > 0.0f;
        float3 light_dir    = normalize(-sun.direction);
        float n_dot_l       = dot(normal_ws, light_dir);
        if (!sun_casts)
        {
            tex_uav[pixel] = shadow_mask_pack(1.0f, 0.0f);
        }
        else if (n_dot_l <= 0.0f && !has_scattering)
        {
            tex_uav[pixel] = shadow_mask_pack(0.0f, 0.0f);
        }
        else
        {
            // Procedural grass is absent from the TLAS. Offset along the ray so a rotating
            // two-sided blade cannot shift the canopy sample sideways by twice the bias.
            float3 sun_normal = receiver.is_grass_blade() ? light_dir : offset_normal;
            float3 transmission = 0.0f;
            const float sun_range = directional_ray_range(SHADOW_RAY_MAX_DISTANCE);
            float blocker = sun_range;
            bool blocked = false;
            const uint sun_samples = checkerboard && resolution.x < (uint)buffer_frame.resolution_render.x ? 1u : 2u;
            float3 disk_offset     = rt_sun_disk_offset(pixel, light_dir, sun_samples == 2u, pass_bool(pass_ray_traced_shadows::temporal_noise));
            [unroll(2)] for (uint i = 0; i < sun_samples; ++i)
            {
                float3 sample_dir  = normalize(light_dir + (i == 0u ? disk_offset : -disk_offset));
                float normal_sign  = thin_foliage && dot(sun_normal, sample_dir) < 0.0f ? -1.0f : 1.0f;
                float sample_offset = max(base_offset, rt_lod_offset(camera_distance));
                float3 origin      = shadow_ray_origin(pos_relative, sun_normal, sample_offset * normal_sign);
                // Nearby leaves and solid receivers can share a traversal. Only
                // leaf receivers accumulate transmission along the way.
                float2 vis;
                [branch] if (!thin_foliage && camera_distance > 35.0f)
                    vis = trace_fast_opaque_shadow(origin, sample_dir, sun_range);
                else
                    vis = rt_trace_canopy_transmission(origin, sample_dir, sun_range, thin_foliage);
                vis = distant_shadow(vis, pos_ws, sample_dir, camera_distance, thin_foliage, SHADOW_RAY_MAX_DISTANCE);
                float4 glass = float4(vis.x.xxx, -1.0f);
                [branch] if (vis.x > 0.0f && camera_distance < 12.0f)
                    glass = trace_glass_shadow(vis.x, origin, sample_dir, min(SHADOW_RAY_MAX_DISTANCE, 12.0f));
                transmission      += glass.rgb;
                float distance     = shadow_blocker_distance(vis.x < 0.99f, vis.y, glass.w);
                if (distance > 0.0f)
                {
                    blocker = min(blocker, distance);
                    blocked = true;
                }
            }
            tex_uav[pixel] = shadow_mask_pack(transmission / sun_samples, blocked ? blocker : 0.0f);
        }
    }

    // The lighting pass samples these slots instead of the shadow atlas. Every
    // assigned local light must write its own visibility, even with no active sun.
    [unroll] for (uint slot = 0u; slot < nrd_local_shadow_max; slot++)
    {
        uint light_i = pass_uint(pass_ray_traced_shadows::local_shadow_lights + slot);
        if (light_i == 0u || light_i >= buffer_frame.cluster_light_count)
            continue;
        LightParameters light = light_parameters[light_i];
        // No reflected light reaches a receiver facing away from every point
        // on the emitter. Keep transmission receivers and straddling rectangles
        // on the full path; their back lighting still needs shadow visibility.
        if (pass_bool(pass_ray_traced_shadows::light_culling) && !has_scattering)
        {
            float facing = dot(normal_ws, light.position - pos_ws);
            if ((light.flags & (1u << 6)) != 0u)
            {
                facing += 0.5f * (light.area_width * abs(dot(normal_ws, light.direction_right))
                               + light.area_height * abs(dot(normal_ws, light.area_up)));
            }
            if (facing < -0.001f)
            {
                write_local_shadow(pixel, slot, 0.0f, 0.0f);
                continue;
            }
        }
        // the lighting pass drops a light whose exposed energy at this pixel is sub perceptual and never reads its shadow,
        // headlights in daylight reach a few tens of meters of a 300 m range, the rest of the screen needs no ray
        Light reach;
        reach.Build(light_i, receiver);
        if (!reach.can_contribute())
            continue;
        float3 to_light    = normalize(light.position - pos_ws);
        float local_offset = max(0.001f + min(camera_distance * 0.00001f, 0.002f), rt_lod_offset(camera_distance));
        float normal_sign  = thin_foliage && dot(offset_normal, to_light) < 0.0f ? -1.0f : 1.0f;
        float3 origin      = shadow_ray_origin(pos_relative, offset_normal, local_offset * normal_sign);
        trace_local_light_shadow(pixel, slot, light, origin, camera_distance, checkerboard);
    }
}
