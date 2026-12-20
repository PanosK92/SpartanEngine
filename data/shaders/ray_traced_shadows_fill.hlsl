/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// nrd sigma has no checkerboard mode (unlike reblur and relax), so the pixels a checkerboard shadow trace skipped are
// filled here from their four traced neighbours, before sigma or the lighting read the masks
//
// tex_uav                   = ray traced shadows, sun
// tex_uav_rt_shadows_local  = ray traced shadows, local lights, one slice per sigma slot
// both use the shadow_mask_pack layout, the visibility channels (r, b, a) are linear and get averaged, the blocker
// distance (g) is not, it's taken from one neighbour

//= INCLUDES ================
#include "common.hlsl"
#include "rt_visibility.hlsl"
#include "ray_traced_shadows_sampling.hlsl"
#include "distant_shadows.hlsl"
//===========================

static const float fill_depth_edge       = 0.05f;   // relative depth spread of the four neighbours that counts as an edge
static const float fill_normal_power     = 8.0f;    // sharpness of the normal weight
static const float fill_weight_epsilon   = 1e-4f;
static const float fill_shadow_ray_max   = 200.0f;

// Match ray_gen's jitter removal and camera-relative reconstruction for both
// plane weights and edge rays, including receivers far from the world origin.
float3 fill_receiver_relative(float2 uv, float depth)
{
    float2 ndc  = uv_to_ndc(render_uv_to_screen_uv(uv)) - buffer_frame.taa_jitter_current;
    float4 view = mul(float4(ndc, depth, 1.0f), get_projection_inverted());
    return mul(view.xyz / view.w, (float3x3)get_view_inverted());
}

float2 fill_trace_fast_opaque_shadow(float3 origin, float3 direction, float t_max)
{
    RayDesc ray;
    ray.Origin    = origin;
    ray.Direction = direction;
    ray.TMin      = 0.001f;
    ray.TMax      = max(t_max, 0.001f);
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> query;
    query.TraceRayInline(tlas, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0x11, ray);
    query.Proceed();
    if (query.CommittedStatus() != COMMITTED_NOTHING)
    {
        return float2(0.0f, query.CommittedRayT());
    }
    return float2(1.0f, 0.0f);
}

// Inline exact sun shadow ray for the ~1-2% boundary/silhouette pixels where the 4 checkerboard neighbours disagree
float4 fill_trace_sun_edge(uint2 pixel, float2 uv, float3 pos_relative, float3 normal_ws, float3 light_dir, bool thin_foliage, bool grass)
{
    float3 pos_ws         = get_camera_position() + pos_relative;
    float3 to_camera      = -pos_relative;
    float camera_distance = length(to_camera);
    float base_offset     = 0.01f + camera_distance * 0.0001f;
    float3 offset_normal  = get_geometric_normal(uv);
    if (dot(offset_normal, offset_normal) == 0.0f)
    {
        offset_normal = normal_ws;
    }
    if (dot(offset_normal, to_camera) < 0.0f)
    {
        offset_normal = -offset_normal;
    }

    if (grass)
        offset_normal = light_dir;
    uint width, height;
    tex_uav.GetDimensions(width, height);
    const uint sun_samples = width < (uint)buffer_frame.resolution_render.x ? 1u : 2u;
    float3 disk_offset     = rt_sun_disk_offset(pixel, light_dir, sun_samples == 2u);
    float  sample_off      = max(base_offset, rt_lod_offset(camera_distance));

    float3 transmission = 0.0f;
    float  sun_range    = directional_ray_range(fill_shadow_ray_max);
    float  blocker      = sun_range;
    bool   blocked      = false;
    [unroll(2)] for (uint i = 0; i < sun_samples; ++i)
    {
        float3 sample_dir = normalize(light_dir + (i == 0u ? disk_offset : -disk_offset));
        float normal_sign = thin_foliage && dot(offset_normal, sample_dir) < 0.0f ? -1.0f : 1.0f;
        precise float3 origin = get_camera_position() + (pos_relative + offset_normal * (sample_off * normal_sign));

        float2 vis;
        [branch] if (!thin_foliage && camera_distance > 35.0f)
        {
            vis = fill_trace_fast_opaque_shadow(origin, sample_dir, sun_range);
        }
        else
        {
            vis = rt_trace_canopy_transmission(origin, sample_dir, sun_range, thin_foliage);
        }

        vis = distant_shadow(vis, pos_ws, sample_dir, camera_distance, thin_foliage, fill_shadow_ray_max);
        float3 ray_trans = vis.x.xxx;
        float  ray_dist  = vis.x < 0.99f ? vis.y : 0.0f;
        if (vis.x > 0.0f && camera_distance < 12.0f)
        {
            RtTransmittance glass = rt_trace_transmittance(origin, sample_dir, min(fill_shadow_ray_max, 12.0f));
            ray_trans             = vis.x * glass.color;
            if (vis.x >= 0.99f && glass.distance > 0.0f)
            {
                ray_dist = glass.distance;
            }
        }

        transmission += ray_trans;
        if (ray_dist > 0.0f)
        {
            blocker = min(blocker, ray_dist);
            blocked = true;
        }
    }

    return shadow_mask_pack(transmission / sun_samples, blocked ? blocker : 0.0f);
}

// Inline exact local point/spot shadow ray for boundary pixels where traced neighbours disagree
float4 fill_trace_local_edge(LightParameters light, float2 uv, float3 pos_relative, float3 normal_ws)
{
    MaterialParameters material = material_parameters[get_material_index(uv)];
    bool has_scattering = material.subsurface_scattering > 0.0f;
    bool thin_foliage   = has_scattering && material.is_foliage();

    float3 pos_ws        = get_camera_position() + pos_relative;
    float3 to_light      = light.position - pos_ws;
    float  dist_to_light = length(to_light);
    if (dist_to_light < 0.001f || dist_to_light >= light.range)
    {
        return shadow_mask_pack(1.0f, 0.0f);
    }

    if (pass_bool(pass_ray_traced_shadows::light_culling) && !has_scattering && dot(normal_ws, to_light) < -0.001f)
    {
        return shadow_mask_pack(0.0f, 0.0f);
    }

    float3 to_camera      = -pos_relative;
    float camera_distance = length(to_camera);
    float3 offset_normal  = get_geometric_normal(uv);
    if (dot(offset_normal, offset_normal) == 0.0f)
    {
        offset_normal = normal_ws;
    }
    if (dot(offset_normal, to_camera) < 0.0f)
    {
        offset_normal = -offset_normal;
    }

    float3 light_dir   = normalize(to_light);
    float local_offset = max(0.001f + min(camera_distance * 0.00001f, 0.002f), rt_lod_offset(camera_distance));
    float normal_sign  = thin_foliage && dot(offset_normal, light_dir) < 0.0f ? -1.0f : 1.0f;
    precise float3 origin = get_camera_position() + (pos_relative + offset_normal * (local_offset * normal_sign));

    float3 to_target = light.position - origin;
    float  distance  = length(to_target);
    float  ray_max   = min(max(distance - 0.01f, 0.001f), fill_shadow_ray_max);
    float2 vis       = float2(1.0f, 0.0f);
    if (distance > 0.011f)
    {
        float hit_d = rt_trace_foliage_shadow(origin, to_target / distance, ray_max);
        vis         = hit_d >= 0.0f ? float2(0.0f, hit_d) : float2(1.0f, 0.0f);
    }

    float3 transmission = vis.x.xxx;
    float  blocker      = vis.x < 0.99f ? vis.y : 0.0f;
    if (vis.x > 0.0f && camera_distance < 10.0f && distance < 8.0f)
    {
        RtTransmittance glass = rt_trace_transmittance(origin, to_target / max(distance, 0.001f), ray_max);
        transmission          = vis.x * glass.color;
        if (vis.x >= 0.99f && glass.distance > 0.0f)
        {
            blocker = glass.distance;
        }
    }

    return shadow_mask_pack(transmission, blocker);
}

// Reconstruct a clean binary hit/miss (or true translucent glass) signal for NRD SIGMA.
// Mixing lit and opaque-blocked neighbours into intermediate visibility values with a non-zero blocker
// distance makes nrd_pack_shadows misclassify shadow borders as translucent glass and dilate every edge
// by 1-2 px in a 4-frame rotating staircase.
float4 fill_signal(float4 samples[4], float4 weights, float tie_threshold)
{
    float  lit_weight         = 0.0f;
    float  blocked_weight     = 0.0f;
    float  best_blocked_w     = -1.0f;
    float4 best_blocked       = shadow_mask_pack(0.0f, 0.0f);
    float3 glass_vis_sum      = 0.0f;
    float  glass_weight_sum   = 0.0f;

    [unroll]
    for (uint i = 0; i < 4; i++)
    {
        float3 vis     = shadow_mask_unpack(samples[i]);
        float  max_vis = max(vis.r, max(vis.g, vis.b));
        bool   is_lit  = all(vis >= 0.99f) || (samples[i].g <= 0.0f && max_vis > 0.5f);
        if (is_lit)
        {
            lit_weight += weights[i];
        }
        else
        {
            blocked_weight += weights[i];
            if (weights[i] > best_blocked_w)
            {
                best_blocked_w = weights[i];
                best_blocked   = samples[i];
            }
            if (max_vis > 0.02f)
            {
                glass_vis_sum    += vis * weights[i];
                glass_weight_sum += weights[i];
            }
        }
    }

    // Blue-noise tie-break around 0.5 prevents directional 1-px shadow bias across the 4-frame phase cycle
    float total_w = lit_weight + blocked_weight;
    if (total_w <= fill_weight_epsilon || lit_weight >= total_w * tie_threshold)
    {
        return shadow_mask_pack(1.0f, 0.0f);
    }

    if (glass_weight_sum > blocked_weight * 0.5f)
    {
        return shadow_mask_pack(glass_vis_sum / max(glass_weight_sum, fill_weight_epsilon), best_blocked.g);
    }

    return shadow_mask_pack(0.0f, best_blocked.g);
}

// Local lights still use the same reconstruction weights when the sun has a
// constant mask. Reject those sun pixels before fetching any traced neighbours.
float4 fill_sun_mask(uint2 pixel, float2 uv, float3 pos_relative, float3 normal, float depth,
    uint2 neighbours[4], int2 first, int2 last, int2 lower, int2 upper,
    float4 weights, float raw_weight_sum, float tie_threshold)
{
    LightParameters sun = light_parameters[0];
    bool sun_casts      = (sun.flags & (1u << 0)) != 0u && (sun.flags & (1u << 3)) != 0u && sun.intensity > 0.0f;
    [branch]
    if (!sun_casts)
        return shadow_mask_pack(1.0f, 0.0f);

    MaterialParameters material = material_parameters[get_material_index(uv)];
    bool has_scattering = material.subsurface_scattering > 0.0f;
    float3 light_dir    = normalize(-sun.direction);
    [branch]
    if (!has_scattering && dot(normal, light_dir) <= 0.0f)
        return shadow_mask_pack(0.0f, 0.0f);

    float4 samples[4];
    [unroll]
    for (uint i = 0; i < 4; i++)
    {
        samples[i] = tex_uav[neighbours[i]];
    }

    // Check the 4 immediate traced neighbours first, then the symmetric outer ring (+/-2..3 px) so
    // every parity sees equal coverage on all sides while staying fully unrolled and fast.
    bool has_lit     = false;
    bool has_blocked = false;
    bool has_partial = false;
    [unroll]
    for (uint i = 0; i < 4; i++)
    {
        float3 vis     = shadow_mask_unpack(samples[i]);
        float  max_vis = max(vis.r, max(vis.g, vis.b));
        bool   is_lit  = all(vis >= 0.99f) || (samples[i].g <= 0.0f && max_vis > 0.5f);
        bool   is_dark = max_vis <= 0.01f;
        has_lit        = has_lit || is_lit;
        has_blocked    = has_blocked || is_dark;
        has_partial    = has_partial || (!is_lit && !is_dark);
    }

    bool need_edge_trace = (has_lit && has_blocked) || has_partial || (raw_weight_sum <= 0.05f);
    if (!need_edge_trace && depth < fill_shadow_ray_max)
    {
        int2 ring_lo = lower - 2;
        int2 ring_hi = upper + 2;
        int2 ring_taps[12] =
        {
            int2(ring_lo.x, ring_lo.y),
            int2(lower.x,   ring_lo.y),
            int2(upper.x,   ring_lo.y),
            int2(ring_hi.x, ring_lo.y),
            int2(ring_lo.x, lower.y),
            int2(ring_hi.x, lower.y),
            int2(ring_lo.x, upper.y),
            int2(ring_hi.x, upper.y),
            int2(ring_lo.x, ring_hi.y),
            int2(lower.x,   ring_hi.y),
            int2(upper.x,   ring_hi.y),
            int2(ring_hi.x, ring_hi.y)
        };
        [unroll]
        for (uint r = 0; r < 12; r++)
        {
            uint2 tap      = uint2(clamp(ring_taps[r], first, last));
            float4 s       = tex_uav[tap];
            float3 vis     = shadow_mask_unpack(s);
            float  max_vis = max(vis.r, max(vis.g, vis.b));
            bool   is_lit  = all(vis >= 0.99f) || (s.g <= 0.0f && max_vis > 0.5f);
            bool   is_dark = max_vis <= 0.01f;
            has_lit        = has_lit || is_lit;
            has_blocked    = has_blocked || is_dark;
            has_partial    = has_partial || (!is_lit && !is_dark);
        }
        need_edge_trace = (has_lit && has_blocked) || has_partial;
    }

    if (need_edge_trace && depth < fill_shadow_ray_max)
        return fill_trace_sun_edge(pixel, uv, pos_relative, normal, light_dir, has_scattering && material.is_foliage(),
                                   (material.flags & (1u << 11)) != 0u);

    return fill_signal(samples, weights, tie_threshold);
}

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    uint2 active_resolution = max(uint2(floor(float2(resolution) * buffer_frame.resolution_scale)), uint2(1u, 1u));

    uint2 phase = min(uint2(buffer_frame.frame & 1u, (buffer_frame.frame >> 1u) & 1u), active_resolution - 1u);
    // Each group of four output rows contains two untraced rows and two
    // half-rows. Pack the latter together so every lane has a receiver.
    uint x   = thread_id.x;
    uint row = thread_id.y % 3u;
    uint y   = thread_id.y / 3u * 4u;
    uint2 pixel = (row == 1u)
        ? uint2((x & ~1u) + (phase.x ^ 1u), y + 2u * (x & 1u) + phase.y)
        : uint2(x, y + row + (phase.y ^ 1u));
    if (any(pixel >= active_resolution))
    {
        return;
    }

    uint layers = 0;
    {
        uint width;
        uint height;
        tex_uav_rt_shadows_local.GetDimensions(width, height, layers);
    }
    uint slices = min(layers, (uint)nrd_local_shadow_max);

    // The checkerboard and noise use mask coordinates. Resolve each receiver
    // against the allocated G-buffer size just as the trace and SIGMA do.
    float2 uv       = rt_shadow_receiver_uv(pixel, float2(resolution));
    float raw_depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
    if (raw_depth <= 0.0f)
    {
        tex_uav[pixel] = shadow_mask_pack(1.0f, 0.0f);
        for (uint slice = 0; slice < slices; slice++)
        {
            if (pass_uint(pass_ray_traced_shadows::local_shadow_lights + slice) != 0u)
                tex_uav_rt_shadows_local[uint3(pixel, slice)] = shadow_mask_pack(1.0f, 0.0f);
        }
        return;
    }

    float  depth        = linearize_depth(raw_depth);
    float3 normal       = get_normal(uv);
    float3 pos_relative = fill_receiver_relative(uv, raw_depth);
    float  plane_scale  = max(depth * 0.015f, 0.02f);

    // Read only traced texels. Clamp on the sample lattice so odd dimensions
    // and screen edges never read values another fill thread is writing.
    int2 first = int2(phase);
    int2 last = first + 2 * ((int2(active_resolution) - 1 - first) / 2);
    int2 lower = int2(pixel) - int2((pixel ^ phase) & 1u);
    int2 upper = int2(pixel) + int2((pixel ^ phase) & 1u);
    uint2  neighbours[4];
    float4 depths;
    float4 normal_weights;
    float4 plane_weights;
    [unroll]
    for (uint i = 0; i < 4; i++)
    {
        int2 neighbour    = int2((i & 1u) ? upper.x : lower.x, (i & 2u) ? upper.y : lower.y);
        neighbours[i]     = uint2(clamp(neighbour, first, last));
        float2 uv_n       = rt_shadow_receiver_uv(neighbours[i], float2(resolution));
        float d_raw       = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv_n, 0).r;
        depths[i]         = linearize_depth(d_raw);
        float3 n_neigh    = get_normal(uv_n);
        normal_weights[i] = pow(saturate(dot(normal, n_neigh)), fill_normal_power);
        float3 pos_n      = d_raw > 0.0f ? fill_receiver_relative(uv_n, d_raw) : pos_relative;
        float  plane_err  = abs(dot(pos_n - pos_relative, normal));
        plane_weights[i]  = d_raw > 0.0f ? exp2(-plane_err / plane_scale) : 0.0f;
    }

    // Distance-aware spatial weight + tangent-plane and normal edge stopping
    float4 weights = plane_weights * normal_weights;
    float  depth_min     = min(min(depths.x, depths.y), min(depths.z, depths.w));
    float  depth_max     = max(max(depths.x, depths.y), max(depths.z, depths.w));
    float  depth_average = dot(depths, 0.25f);
    if ((depth_max - depth_min) / (depth_average + fill_weight_epsilon) > fill_depth_edge)
    {
        weights *= 1.0f / (abs(depths - depth) + fill_weight_epsilon);
    }

    // every neighbour is on another surface, the one closest in depth stands in
    float raw_weight_sum = dot(weights, 1.0f);
    float weight_sum     = raw_weight_sum;
    if (weight_sum <= fill_weight_epsilon)
    {
        float4 delta = abs(depths - depth);
        float  least = min(min(delta.x, delta.y), min(delta.z, delta.w));
        weights      = float4(delta == least);
        weight_sum   = dot(weights, 1.0f);
    }
    weights /= weight_sum;

    float tie_threshold = lerp(0.48f, 0.52f, noise_blue(float2(pixel), false));

    tex_uav[pixel] = fill_sun_mask(pixel, uv, pos_relative, normal, depth, neighbours, first, last, lower, upper,
                                    weights, raw_weight_sum, tie_threshold);

    float4 samples[4];
    for (uint slice = 0; slice < slices; slice++)
    {
        uint light_i = pass_uint(pass_ray_traced_shadows::local_shadow_lights + slice);
        if (light_i == 0u || light_i >= buffer_frame.cluster_light_count)
        {
            continue;
        }

        LightParameters light = light_parameters[light_i];
        bool is_area          = (light.flags & (1u << 6)) != 0u;

        bool local_lit     = false;
        bool local_blocked = false;
        bool local_partial = false;
        [unroll]
        for (uint i = 0; i < 4; i++)
        {
            samples[i]     = tex_uav_rt_shadows_local[uint3(neighbours[i], slice)];
            float3 vis     = shadow_mask_unpack(samples[i]);
            float  max_vis = max(vis.r, max(vis.g, vis.b));
            bool   is_lit  = all(vis >= 0.99f) || (samples[i].g <= 0.0f && max_vis > 0.5f);
            bool   is_dark = max_vis <= 0.01f;
            local_lit      = local_lit || is_lit;
            local_blocked  = local_blocked || is_dark;
            local_partial  = local_partial || (!is_lit && !is_dark);
        }

        if (is_area)
        {
            // Area lights bypass SIGMA and store continuous 4-stratum visibility; blend linearly
            // with bilateral weights instead of binary snapping to avoid 4-frame staircase crawl.
            float3 vis_sum = 0.0f;
            [unroll]
            for (uint i = 0; i < 4; i++)
            {
                vis_sum += shadow_mask_unpack(samples[i]) * weights[i];
            }
            tex_uav_rt_shadows_local[uint3(pixel, slice)] = shadow_mask_pack(vis_sum, 0.0f);
            continue;
        }

        bool local_edge = (local_lit && local_blocked) || local_partial || (raw_weight_sum <= 0.05f);
        if (local_edge && depth < fill_shadow_ray_max)
        {
            tex_uav_rt_shadows_local[uint3(pixel, slice)] = fill_trace_local_edge(light, uv, pos_relative, normal);
        }
        else
        {
            tex_uav_rt_shadows_local[uint3(pixel, slice)] = fill_signal(samples, weights, tie_threshold);
        }
    }
}
