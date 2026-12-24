/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================
#include "common.hlsl"
#include "brdf.hlsl"
#include "fog_volume.hlsl"
#include "common_ray_surface.hlsl"
//============================

// shades ray traced reflection hits, analytic lights with ray traced visibility, the diffuse bounce
// from the world space radiance cache, a traced second specular bounce on smooth hits, clearcoat and
// sheen layers, and the mist the reflected ray crosses, hits of a lobe wider than the cache resolves
// read all of that from their cache cell instead

// a lobe narrower than this resolves each hit, so the two strongest shadowed local lights get their own shadow ray and
// the rest share one sampled ray, a wider lobe averages hundreds of hits and samples one ray for all of them
static const float k_exact_shadow_alpha     = 0.12f;
// a converged cache cell knows how open to the sky it is, a hit only traces its own sky visibility once the sky it
// reflects weighs this much, metals and grazing gloss
static const float k_sky_ray_weight         = 0.25f;
// a hit takes its lighting from its cache cell once the lobe lands this many cells wide, and only under a lobe wide
// enough for the denoiser to resolve the dither between cells, mirrors and polished floors shade every hit
static const float k_cached_footprint_start = 1.0f;
static const float k_cached_footprint_end   = 2.0f;
static const float k_cached_alpha_start     = 0.05f;
static const float k_cached_alpha_end       = 0.11f;
// hits smoother than this trace their own reflection, rougher ones read the prefiltered sky
static const float k_second_bounce_start    = 0.06f;
static const float k_second_bounce_end      = 0.12f;
// a 0.25 m cell is covered by many pixels, so one write in thirty-two still fills it smoothly
static const uint  k_cache_update_divisor   = 32;
// diffuse bounces only need nearby occlusion, the specular bounce below keeps the long ray
static const float k_cache_bounce_distance  = 32.0f;
// a facing clearcoat is a few percent of the lobe, trace the coat only once it carries real energy
static const float k_coat_trace_fresnel     = 0.25f;
// misses cross this much air before reaching the sky
static const float k_fog_miss_distance      = 256.0f;
// paper whites one ray may add to its pixel, and the ggx alpha range over which that bound sets in
static const float k_ray_limit_whites       = 1.1f;
static const float k_ray_limit_alpha_start  = 0.001f;
static const float k_ray_limit_alpha_end    = 0.025f;

float3 reflections_compress_luminance(float3 color, float knee, float shoulder)
{
    float luma = luminance(color);
    if (luma <= knee)
    {
        return color;
    }

    float excess          = luma - knee;
    float compressed_luma = knee + excess / (1.0f + excess / max(shoulder, 1e-3f));
    return color * (compressed_luma / max(luma, FLT_MIN));
}

// the most radiance one ray may return, reflections_apply weighs it with the split sum of the lobe the
// tracer carried and the display path with the exposure, so the bound is set where it is seen, in paper
// whites on screen, a lobe narrower than a small light resolves it with every ray and is left alone
float reflections_ray_limit(float2 uv, float3 position, float roughness, float coat, float alpha)
{
    float sparse = smoothstep(k_ray_limit_alpha_start, k_ray_limit_alpha_end, alpha);
    if (sparse <= 0.0f)
        return FLT_MAX_16U;

    float3 view     = normalize(get_camera_position() - position);
    float  n_dot_v  = saturate(dot(get_normal(uv), view));
    float3 albedo   = tex_albedo.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).rgb;
    float  metallic = gbuffer_unpack_material(tex_material[gbuffer_texel(uv)]).g;
    float3 f0       = lerp(lerp(0.04f, albedo, metallic), 0.04f, coat);
    float2 brdf     = ray_env_brdf(roughness, n_dot_v);
    float  weight   = max(luminance(f0 * brdf.x + brdf.y), 0.01f);
    // paper-white budget per ray scales down as the lobe widens so mirrors (<0.06) keep crisp bright glints
    // while rough/semi-glossy lobes (car interiors next to glowing switches, brushed metal tubes) cannot fire
    // blinding single-ray fireflies that NRD smears into boiling clouds under high indoor auto-exposure
    float  whites   = lerp(k_ray_limit_whites, 0.25f, smoothstep(0.06f, 0.35f, roughness));
    float  limit    = whites / (weight * LUMINOUS_EFFICACY_MAX * get_effective_exposure());
    return min(limit / max(sparse, 0.15f), FLT_MAX_16U);
}

// the reflected ray crosses the same mist the camera looks through, the froxel volume holds the
// medium and its in-scattered light at every world point it covers, so the segment is marched through
// it, points outside the frustum take the nearest froxel and the phase stays the camera's
float3 reflections_fog(float3 radiance, float3 origin, float3 direction, float distance)
{
    float3 transmittance = 1.0f;
    float3 scattering    = 0.0f;
    float  previous      = 0.0f;
    uint   steps         = distance < 24.0f ? 2u : 4u;
    float  inv_steps     = rcp(float(steps));
    [loop]
    for (uint i = 0; i < steps; i++)
    {
        // quadratic spacing, most short reflections end inside the first slices
        float fraction = float(i + 1u) * inv_steps;
        float t        = distance * fraction * fraction;
        float dt       = t - previous;
        float3 p       = origin + direction * (previous + dt * 0.5f);
        previous       = t;

        float3 p_view = world_to_view(p);
        p_view.z      = max(p_view.z, buffer_frame.camera_near);
        float3 coord  = float3(saturate(view_to_uv(p_view)), fog_distance_to_slice(length(p - get_camera_position())));
        float2 medium = tex_fog_extinction.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), coord, 0.0f).rg;
        float  air    = max(medium.r, 0.0f) * (1.0f - saturate(medium.g));
        float3 source = tex_fog_air_source.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), coord, 0.0f).rgb * (1.0f - saturate(medium.g));

        scattering    += transmittance * max(source, 0.0f) * fog_segment_weight(air, dt);
        transmittance *= exp(-air * dt);
    }
    return radiance * transmittance + scattering;
}

// the skysphere holds no local mist, the camera sees its sky through the whole froxel column, so a
// miss whose direction is on screen takes that column's transport, a few metres of origin offset are
// negligible against it, directions off screen fall back to the short march
float3 reflections_fog_sky(float3 radiance, float3 origin, float3 direction)
{
    float3 dir_view = world_to_view(direction, false);
    if (dir_view.z > 0.05f)
    {
        float2 uv       = view_to_uv(dir_view, false);
        float2 edge     = min(uv, 1.0f - uv);
        float on_screen = smoothstep(0.0f, 0.05f, min(edge.x, edge.y));
        if (on_screen > 0.0f)
        {
            FogTransport column = sample_fog_volume(uv, fog_far);
            float3 sky = radiance * column.transmittance + column.scattering;
            if (on_screen >= 1.0f)
                return sky;

            return lerp(reflections_fog(radiance, origin, direction, k_fog_miss_distance), sky, on_screen);
        }
    }
    return reflections_fog(radiance, origin, direction, k_fog_miss_distance);
}

struct LightCandidate
{
    float3 radiance;
    float  weight;
    uint   index;
};

// the weighted reservoir keeps one of the lights streamed through it with probability weight / total
void reflections_stream_light(inout LightCandidate selected, inout float total, LightCandidate candidate, inout uint seed)
{
    if (candidate.weight <= 0.0f)
        return;
    total += candidate.weight;
    if (pcg_random(seed) * total < candidate.weight)
    {
        selected = candidate;
    }
}

// feeds the radiance cache cell under a surface point, one cosine distributed bounce from it, its far end shaded
// with the sun, one local light and whatever the cache already knows there, so bounces compound over frames,
// and the light the sun and one sampled local light deliver to the point itself, each behind its shadow ray
void reflections_feed_cache(float3 position, float3 normal, uint2 pixel, inout uint seed, float mip_count, uint light_count, bool refresh_converged)
{
    float  cache_conf;
    float  cache_open;
    float3 cache_direct;
    radiance_cache_lookup(position, normal, 0.0f, cache_conf, cache_open, cache_direct);

    if (cache_conf >= 0.85f && !refresh_converged)
        return;

    float3 direct = ray_direct_light_diffuse(position, normal, float2(pixel), light_count);

    // when screen-probe RTGI is enabled, on-screen primary cells are already fed with clean 64-ray filtered irradiance
    // by rt_gi_probe_filter — refresh only their direct light; off-screen reflected cells (like the garage ceiling above
    // cars) keep accumulating smooth bounce samples up to full window convergence instead of freezing at noisy count=8
    if (is_ray_traced_gi_enabled())
    {
        float3 p_view = world_to_view(position);
        float2 p_uv   = p_view.z > 0.0f ? view_to_uv(p_view) : float2(-1.0f, -1.0f);
        bool on_screen_cell = false;
        if (p_view.z > 0.0f && is_valid_uv(p_uv))
        {
            float scene_z = linearize_depth(tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), screen_uv_to_render_uv(p_uv), 0).r);
            on_screen_cell = abs(scene_z - p_view.z) < (p_view.z * 0.08f + 0.15f);
        }
        if (on_screen_cell && cache_conf >= 0.35f)
        {
            radiance_cache_update_direct(position, normal, 0.0f, direct);
            return;
        }
    }

    float2 xi = float2(pcg_random(seed), pcg_random(seed));
    float3 t, b;
    find_best_axis_vectors(normal, t, b);
    float  radius    = sqrt(xi.x);
    float  phi       = xi.y * PI2;
    float3 bounce    = normalize(t * (radius * cos(phi)) + b * (radius * sin(phi)) + normal * sqrt(max(0.0f, 1.0f - xi.x)));

    RayDesc ray;
    ray.Origin    = position + normal * 0.01f;
    ray.Direction = bounce;
    ray.TMin      = 0.001f;
    ray.TMax      = k_cache_bounce_distance;
    RaySurface far_end = ray_surface_trace(ray, float2(0.0f, 0.5f));
    float3 incoming;
    [branch]
    if (far_end.hit)
    {
        bool rides = radiance_cache_space != 0u;
        radiance_cache_ride(radiance_cache_hit_rides(rides, far_end.position, far_end.hit_distance));
        incoming = ray_surface_shade_secondary(far_end, -bounce, tex4, mip_count, float2(pixel), light_count);
        radiance_cache_ride(rides);
    }
    else
        incoming = tex4.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(bounce), mip_count * 0.5f).rgb;
    bool emissive = far_end.hit && any(far_end.emission > 1e-4f);
    // Reflection and probe rays update the same cell. Preserve the same
    // diffuse daylight range while limiting specular and sky outliers.
    float bounce_sun_luma = far_end.hit
        ? luminance(far_end.albedo * (1.0f - far_end.metallic) * radiance_cache_sun_diffuse(far_end.normal)) : 0.0f;
    if (!emissive)
        incoming = reflections_compress_luminance(max(incoming, 0.0f), max(2.0f, bounce_sun_luma), 4.0f);
    radiance_cache_update(position, normal, 0.0f, incoming, far_end.hit ? 0.0f : 1.0f, direct, emissive, bounce_sun_luma);
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    float2 resolution_out;
    tex_uav.GetDimensions(resolution_out.x, resolution_out.y);
    uint2 active_resolution = max(uint2(floor(resolution_out * buffer_frame.resolution_scale)), uint2(1u, 1u));

    // the trace targets and the output share the packed layout, only screen lookups use the unpacked pixel
    bool  checkerboard = pass_bool(pass_reflections_shade::checkerboard);
    uint2 pixel        = checkerboard ? reflections_checkerboard_pixel(thread_id.xy) : thread_id.xy;
    if (any(pixel >= active_resolution))
        return;

    float4 gbuffer_position = tex[thread_id.xy];
    float  hit_distance     = gbuffer_position.w;
    float2 uv_source        = (pixel + 0.5f) / resolution_out;
    float  mip_count        = pass_float(pass_reflections_shade::mip_count);
    uint   light_count      = pass_uint(pass_reflections_shade::light_count);

    // the tracer leaves the pixels it does not own all zero, sky, what restir covers and lobes past the roughness cut,
    // a miss carries its direction
    bool traced = any(gbuffer_position != 0.0f);

    // Compact the rotating 4x4 (8x8 with GI) cache samples into contiguous
    // waves. Otherwise a whole wave runs a secondary bounce for one lane.
    bool  rt_gi_active = is_ray_traced_gi_enabled();
    uint  shift        = rt_gi_active ? 3u : 2u;
    uint  mask         = (1u << shift) - 1u;
    uint  frame        = buffer_frame.frame;
    uint  cycle        = frame >> 6u;
    uint  phase        = frame;
    uint2 feed_id      = thread_id.xy << shift;
    if (rt_gi_active && all(feed_id < active_resolution))
    {
        // Visit every packed offset once per 64 frames. Flip the frame parity
        // of each visit on alternate cycles to cover both checkerboard pixels.
        phase ^= pcg_hash(thread_id.x | (thread_id.y << 16u));
        phase ^= checkerboard ? (cycle & 1u) : 0u;
    }
    feed_id += uint2(phase, phase >> shift) & mask;
    uint2 feed_pixel   = checkerboard ? reflections_checkerboard_pixel(feed_id) : feed_id;
    if (all(feed_pixel < active_resolution))
    {
        float4 hit      = tex[feed_id];
        float2 feed_uv  = (feed_pixel + 0.5f) / resolution_out;
        uint   seed     = (feed_pixel.x * 1973u + feed_pixel.y * 9277u + buffer_frame.frame * 26699u) | 1u;
        bool   own_cell = false;
        if (!rt_gi_active && get_depth(feed_uv) > 0.0f)
        {
            float own_share = get_rt_reflection_cached(feed_uv);
            own_cell = any(hit != 0.0f) ? pcg_random(seed) < own_share : own_share >= 1.0f;
        }
        if (own_cell || hit.w > 0.0f)
        {
            float3 feed_position = own_cell ? get_position(feed_uv) : hit.xyz;
            float3 feed_normal   = own_cell ? get_normal(feed_uv) : tex2[feed_id].xyz;
            bool refresh_converged;
            if (rt_gi_active)
            {
                // Gate 8x4 blocks independently of the pixel offset to keep lanes
                // together. Both layouts refresh each screen pixel once in 512 frames.
                uint block_phase = (thread_id.x >> 3u) + 3u * (thread_id.y >> 2u);
                uint gate        = frame + block_phase + (checkerboard ? (cycle >> 1u) : cycle);
                refresh_converged = (gate & (checkerboard ? 3u : 7u)) == 0u;
            }
            else
            {
                refresh_converged = ((feed_pixel.x * 7u + feed_pixel.y * 13u + frame) & 7u) == 0u;
            }
            float  feed_depth = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), feed_uv, 0).r;
            float2 feed_screen = render_uv_to_screen_uv(feed_uv);
            bool   feed_rides = radiance_cache_receiver_rides(gbuffer_texel(feed_uv), get_position(feed_depth, feed_screen), feed_screen);
            radiance_cache_ride(own_cell ? feed_rides : radiance_cache_hit_rides(feed_rides, hit.xyz, hit.w));
            reflections_feed_cache(feed_position, feed_normal, feed_pixel, seed, mip_count, light_count, refresh_converged);
            radiance_cache_ride(false);
        }
    }

    if (!traced)
    {
        tex_uav[thread_id.xy] = 0.0f;
        return;
    }

    float  source_coat, source_alpha;
    float  source_roughness = get_rt_reflection_roughness(uv_source, source_coat, source_alpha);
    // perceptual roughness ramp (using source_roughness, not squared alpha, so brushed metals at 0.20-0.35 engage firefly control)
    float  rough_reflection = smoothstep(0.08f, 0.45f, source_roughness);
    float  source_depth     = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv_source, 0).r;
    float3 source_pos       = get_position(source_depth, render_uv_to_screen_uv(uv_source));

    // miss returns sky color, prefiltered by source surface roughness so smooth metals get sharp sky
    if (hit_distance == 0.0f)
    {
        float3 ray_dir         = gbuffer_position.xyz;
        float  sky_mip         = source_roughness * source_roughness * (mip_count - 1.0f);
        float3 sky_color       = tex4.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(ray_dir), sky_mip).rgb;
        sky_color              = reflections_fog_sky(sky_color, source_pos, ray_dir);
        float  ray_limit       = reflections_ray_limit(uv_source, source_pos, source_roughness, source_coat, source_alpha);
        sky_color              = reflections_compress_luminance(sky_color, ray_limit * 0.5f, ray_limit * 0.5f);
        tex_uav[thread_id.xy]  = validate_output(float4(sky_color, 1000.0f));
        return;
    }

    float4 gbuffer_normal   = tex2[thread_id.xy];
    float4 gbuffer_albedo   = tex3[thread_id.xy];
    float4 gbuffer_emission = tex5[thread_id.xy];

    float3 position       = gbuffer_position.xyz;
    float3 normal         = gbuffer_normal.xyz;
    bool   source_rides   = radiance_cache_receiver_rides(gbuffer_texel(uv_source), source_pos, render_uv_to_screen_uv(uv_source));
    bool   hit_rides      = radiance_cache_hit_rides(source_rides, position, hit_distance);
    radiance_cache_ride(hit_rides);
    uint   material_index = unpack_material_index(gbuffer_normal.w);
    float3 albedo         = gbuffer_albedo.rgb;
    float  roughness      = gbuffer_albedo.a;
    float  metallic       = gbuffer_emission.a;

    // hit, the material layers and the view direction back toward the source pixel
    MaterialParameters mat = material_parameters[material_index];
    float3 F0              = lerp(0.04f, albedo, metallic);
    float3 view_dir        = source_pos - position;
    float  view_dist       = length(view_dir);
    view_dir               = view_dist > 0.0001f ? view_dir / view_dist : -normal;
    float  n_dot_v         = saturate(dot(normal, view_dir));
    float  n_dot_v_brdf    = max(n_dot_v, lerp(0.001f, 0.04f, rough_reflection));
    float  edge            = 1.0f - n_dot_v;
    float  edge5           = edge * edge * edge * edge * edge;
    float  pearl_blend     = saturate(mat.pearl_strength * edge5);
    float  coat_blend      = saturate(mat.coat_tint.a * lerp(0.35f, 1.0f, edge5));
    albedo                 = lerp(albedo, mat.pearl_color.rgb, pearl_blend);
    albedo                *= lerp(float3(1.0f, 1.0f, 1.0f), mat.coat_tint.rgb, coat_blend);
    F0                     = lerp(F0, mat.pearl_color.rgb, pearl_blend * 0.35f);
    float3 hit_flake_color = 0.0f;
    paint_iridescence(saturate(mat.iridescence), mat.iridescence_thickness, mat.clearcoat, n_dot_v, F0, hit_flake_color);
    float  clearcoat       = saturate(mat.clearcoat);
    float  coat_roughness  = saturate(mat.clearcoat_roughness);
    float3 coat_tint       = lerp(float3(1.0f, 1.0f, 1.0f), mat.coat_tint.rgb, saturate(mat.coat_tint.a));
    float  sheen           = saturate(mat.sheen);
    float3 multiscatter    = compute_multiscatter_energy(F0, n_dot_v_brdf, roughness);

    // compute cache blend weight before lookup so narrow glossy hits use a single hash probe instead of 4-tap bilinear filtering
    float footprint    = source_alpha * hit_distance;
    float cached_share = smoothstep(k_cached_footprint_start, k_cached_footprint_end, footprint / radiance_cache_cell_size(position));
    cached_share      *= smoothstep(k_cached_alpha_start, k_cached_alpha_end, source_alpha);

    float  cache_confidence;
    float  cache_openness;
    float3 cache_direct;
    float  direct_confidence;
    float3 cached = radiance_cache_lookup_filtered(position, normal, 0.0f, cache_confidence, cache_openness, cache_direct, direct_confidence);

    // An expired lamp sample only needs fresh direct lighting. Keep a
    // converged bounce so this does not trigger another reflection ray.
    float cached_direct_share = light_count > 0u ? cached_share * direct_confidence : 0.0f;
    cached_share             *= cache_confidence;
    bool shade_hit            = cached_share < 1.0f;

    // analytic lights: directional and unshadowed lights are exact, and the top 6 strongest shadowed local
    // lights are resolved deterministically (zero stochastic RIS boiling in multi-lamp interiors like garages)
    float3 out_direct = 0.0f;
    if (light_count > 0u && cached_direct_share < 1.0f)
    {
#ifndef RT_FEW_SHADOW_LIGHTS
        float3 top_c[6] = { float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f) };
        float  top_w[6] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
        uint   top_i[6] = { 0u,   0u,   0u,   0u,   0u,   0u   };
#endif
        Surface hit_surface  = (Surface)0;
        hit_surface.position = position;
        hit_surface.normal   = normal;
        uint first_light = light_parameters[0].intensity > 0.0f ? 0u : 1u;
        for (uint i = first_light; i < light_count; i++)
        {
            LightParameters light_p = light_parameters[i];

            bool is_directional = (light_p.flags & uint(1U << 0)) != 0;
            bool is_area        = (light_p.flags & uint(1U << 6)) != 0;
            bool has_shadows    = ray_light_casts_shadows(light_p);

            // Reject lights with zero contribution before constructing area bases,
            // spot trigonometry and attenuation. Area range is measured from the
            // rectangle, so expand the cheap sphere by its half diagonal.
            if (pass_bool(pass_reflections_shade::light_culling))
            {
                float3 center_to_light = is_directional ? -light_p.direction : light_p.position - position;
                // A panel's integrated light direction can be above the horizon
                // even when the direction to its center is below it.
                if (!is_area && dot(normal, center_to_light) <= 0.0f)
                    continue;
                if (!is_directional)
                {
                    float extent = max(light_p.range, 0.0f);
                    if (is_area) extent += light_p.area_radius;
                    extent += 0.001f; // keep the boundary conservative after float roundoff
                    if (light_p.range <= 0.0f || dot(center_to_light, center_to_light) > extent * extent)
                        continue;
                }
            }

            // Share range, cone and area attenuation with primary surface lighting.
            Light hit_light;
            hit_light.Build(i, hit_surface, pass_bool(pass_reflections_shade::light_culling));
            float3 to_light      = -hit_light.to_pixel;
            float attenuation    = hit_light.attenuation;
            float light_distance = hit_light.distance_to_pixel;

            float n_dot_l = hit_light.n_dot_l;
            if (n_dot_l <= 0.0f || attenuation <= 0.0f)
                continue;

            // the same gate primary lighting runs, the inverse square tail of a lamp reaches far past where it can be
            // seen, without it every hit inside that tail spends shadow rays on light nobody can see
            if (pass_bool(pass_reflections_shade::light_culling) && !hit_light.can_contribute())
                continue;

            float3 h_unorm = to_light + view_dir;
            float  h_len2  = dot(h_unorm, h_unorm);
            if (h_len2 <= 1e-6f)
                continue;
            float3 h       = h_unorm * rsqrt(h_len2);
            float  n_dot_h = saturate(dot(normal, h));
            float  l_dot_h = saturate(dot(to_light, h));

            // the source lobe and the area of the light widen the highlight the reflection resolves
            float area_alpha = 0.0f;
            if (is_area)
            {
                float area_size = max(light_p.area_width, light_p.area_height) * 0.5f;
                area_alpha      = saturate(area_size / (2.0f * max(light_distance, 0.01f)));
            }
            float filter2        = source_alpha * source_alpha * 0.35f + area_alpha * area_alpha;
            float hit_alpha      = material_reflection_alpha(mat, roughness);
            float alpha2         = saturate(hit_alpha * hit_alpha + filter2);

            float3 radiance = hit_light.radiance;

            // base, the same layering light.hlsl runs, coat and sheen take their energy from what is below
            float3 F             = base_fresnel(F0, metallic, mat.ior, clearcoat, l_dot_h);
            float3 specular      = D_GGX(n_dot_h, alpha2) * V_SmithGGX(n_dot_v_brdf, n_dot_l, alpha2) * F * multiscatter;
            float3 diffuse       = albedo * INV_PI * (1.0f - metallic) * (1.0f - F);
            if (clearcoat > 0.0f)
            {
                float coat_alpha2 = clamp(coat_roughness * coat_roughness + filter2, 1e-6f, 1.0f);
                float coat_f      = F_Schlick(0.04f, 1.0f, l_dot_h) * clearcoat;
                float through     = coat_transmission(clearcoat, n_dot_v_brdf, n_dot_l);
                specular          = specular * through + D_GGX(n_dot_h, coat_alpha2) * V_SmithGGX(n_dot_v_brdf, n_dot_l, coat_alpha2) * coat_f * coat_tint;
                diffuse          *= through;
            }
            if (sheen > 0.0f)
            {
                bool   explicit_color = any(mat.sheen_color.rgb > 0.0f);
                float3 sheen_color    = explicit_color ? mat.sheen_color.rgb : albedo * sheen;
                float  sheen_rough    = explicit_color ? max(mat.sheen_color.w, 0.07f) : max(roughness, 0.3f);
                float3 sheen_f        = explicit_color ? sheen_color : lerp(sheen_color * 0.2f, sheen_color, edge5);
                float  sheen_weight   = explicit_color ? max(max(sheen_color.r, sheen_color.g), sheen_color.b) : sheen;
                specular             += D_Charlie(sheen_rough, n_dot_h) * V_Neubelt(n_dot_v_brdf, n_dot_l) * sheen_f;
                diffuse              *= 1.0f - sheen_weight * 0.5f;
            }
            float specular_knee = lerp(128.0f, 6.0f, rough_reflection);
            specular            = reflections_compress_luminance(specular * radiance, specular_knee, specular_knee * 0.5f);

            float3 cand_c = diffuse * radiance + specular;
            float  cand_w = luminance(cand_c);
            if (cand_w <= 0.0f)
                continue;

            if (!has_shadows)
            {
                out_direct += cand_c;
            }
#ifdef RT_FEW_SHADOW_LIGHTS
            else
            {
                out_direct += cand_c * ray_trace_shadow_deterministic(light_p, position, normal);
            }
#else
            else if (is_directional)
            {
                out_direct += cand_c * ray_trace_shadow_deterministic(light_p, position, normal);
            }
            else
            {
                uint cand_i = i;
                [unroll]
                for (uint k = 0u; k < 6u; k++)
                {
                    if (cand_w > top_w[k])
                    {
                        float3 prev_c = top_c[k];
                        float  prev_w = top_w[k];
                        uint   prev_i = top_i[k];
                        top_c[k] = cand_c;
                        top_w[k] = cand_w;
                        top_i[k] = cand_i;
                        cand_c   = prev_c;
                        cand_w   = prev_w;
                        cand_i   = prev_i;
                    }
                }
            }
#endif
        }
#ifndef RT_FEW_SHADOW_LIGHTS
        [unroll]
        for (uint k = 0u; k < 6u; k++)
        {
            if (top_w[k] > 0.0f)
            {
                out_direct += top_c[k] * ray_trace_shadow_deterministic(light_parameters[top_i[k]], position, normal);
            }
        }
#endif
    }

    // diffuse bounce from the radiance cache, the dim sky fallback gated by one visibility ray covers
    // cells that have not converged yet; partially converged cells (>= 0.5) already hold valid sky_openness
    float3 reflect_dir    = reflect(-view_dir, normal);
    float  sky_visibility = -1.0f;
    float3 indirect       = cached;
    if (shade_hit && cache_confidence < 1.0f)
    {
        if (!is_split_rc_enabled() && cache_confidence < 0.5f)
        {
            float3 sky_vis_dir = normalize(lerp(normal, reflect_dir, metallic));
            float  raw_sky_vis = ray_trace_sky_visibility(position, normal, sky_vis_dir);
            // soften binary 0/1 sky visibility on rough reflections so moving-car self-hits do not sparkle
            sky_visibility     = lerp(raw_sky_vis, lerp(0.25f, 1.0f, raw_sky_vis), rough_reflection);
        }
        else
        {
            sky_visibility = cache_openness;
        }
        indirect = lerp(ray_sky_ambient(tex4, mip_count, normal) * sky_visibility, cached, cache_confidence);
    }
    float3 diffuse_energy = (1.0f - metallic) * (1.0f - F_Schlick(F0, get_f90(), n_dot_v));
    if (clearcoat > 0.0f)
        diffuse_energy = coat_diffuse_energy(diffuse_energy, F0, metallic, mat.ior, clearcoat, n_dot_v);
    float3 diffuse_color  = albedo * diffuse_energy;


    // specular environment at the hit, without it metal and glossy black hits shade to a silhouette,
    // smooth hits and coats trace it, a reflection inside the reflection, rougher ones read the sky
    float  env_roughness = saturate(max(roughness, source_roughness * rough_reflection));
    float2 env_brdf      = ray_env_brdf(env_roughness, n_dot_v_brdf);
    float3 env_weight    = F0 * env_brdf.x + env_brdf.y;
    float3 env_energy    = env_weight * compute_multiscatter_energy_split_sum(F0, env_brdf);
    float  coat_weight   = 0.0f;
    if (clearcoat > 0.0f)
        coat_weight = coat_environment(F0, metallic, mat.ior, env_roughness, n_dot_v_brdf, clearcoat, coat_roughness, env_energy);
    float3 shaded        = 0.0f;
    if (shade_hit)
    {
        float  traced_share  = 1.0f - smoothstep(k_second_bounce_start, k_second_bounce_end, env_roughness);
        float  coat_fresnel  = F_Schlick(0.04f, 1.0f, n_dot_v) * clearcoat;
        bool   trace_bounce  = traced_share > 0.0f || coat_fresnel > k_coat_trace_fresnel;
        float3 bounce_light  = 0.0f;
        if (trace_bounce)
        {
            RayDesc ray;
            ray.Origin    = position + normal * 0.01f;
            ray.Direction = reflect_dir;
            ray.TMin      = 0.001f;
            ray.TMax      = 120.0f;
            float  pixel_angle = 2.0f * tan(buffer_frame.camera_fov * 0.5f) / get_render_resolution_active().x;
            float2 cone        = float2((length(source_pos - get_camera_position()) + view_dist) * pixel_angle, pixel_angle + source_alpha + ggx_alpha_from_roughness(roughness));
            RaySurface second  = ray_surface_trace(ray, cone);
            [branch]
            if (second.hit)
            {
                radiance_cache_ride(radiance_cache_hit_rides(hit_rides, second.position, second.hit_distance));
                bounce_light = ray_surface_shade_secondary(second, -reflect_dir, tex4, mip_count, float2(pixel), light_count);
                radiance_cache_ride(hit_rides);
            }
            else
                bounce_light = tex4.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(reflect_dir), env_roughness * env_roughness * (mip_count - 1.0f)).rgb;
        }

        float3 sky_specular = 0.0f;
        if (traced_share < 1.0f)
        {
            if (sky_visibility < 0.0f)
            {
                // the cell is converged, the openness its bounce rays measured is the visibility of a wide lobe, a ray
                // is only worth it where the hit mirrors enough sky for the direction to show and the source lobe resolves it
                bool heavy     = max(env_weight.r, max(env_weight.g, env_weight.b)) > k_sky_ray_weight && rough_reflection < 0.15f;
                sky_visibility = cache_openness;
                [branch]
                if (heavy && !is_split_rc_enabled())
                {
                    sky_visibility = ray_trace_sky_visibility(position, normal, reflect_dir);
                }
            }
            float spec_mip = env_roughness * env_roughness * (mip_count - 1.0f);
            sky_specular   = tex4.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(reflect_dir), spec_mip).rgb * sky_visibility;
        }
        // A rough secondary reflection inside a room sees lit walls even where
        // the sky is occluded. Use the local bounce estimate for that part of the lobe.
        sky_specular = lerp(sky_specular, cached, cache_confidence * (1.0f - cache_openness));
        float3 env_base     = lerp(sky_specular, bounce_light, traced_share);
        float3 ibl_specular = env_base * env_energy;
        if (clearcoat > 0.0f)
        {
            float3 coat_env = trace_bounce ? bounce_light : sky_specular;
            ibl_specular   += coat_env * coat_weight * coat_tint;
        }
        shaded = diffuse_color * indirect + ibl_specular;
    }
    float3 cell_response = diffuse_color + env_energy + coat_weight * coat_tint;
    shaded  = lerp(shaded, cell_response * cached, cached_share);
    shaded += lerp(out_direct, cell_response * cache_direct, cached_direct_share);

    // Bound known mesh lights in scene units. A sparse but legitimate emitter
    // would otherwise be clipped here and again against a dark neighborhood.
    float ray_limit     = reflections_ray_limit(uv_source, source_pos, source_roughness, source_coat, source_alpha);
    float rough_clamp   = smoothstep(0.04f, 0.35f, source_roughness);
    // Give NRD a neighborhood's worth of headroom, while limiting the single
    // high-throughput samples that cause bright flashes on brushed metal.
    float emission_knee = min(lerp(32.0f, 12.0f, rough_clamp), max(1.0f, 16.0f * ray_limit));
    float3 emission     = reflections_compress_luminance(gbuffer_emission.rgb, emission_knee, emission_knee * 0.5f);
    float3 final_color  = reflections_fog(shaded + emission, source_pos, -view_dir, view_dist);

    float final_knee = lerp(128.0f, 6.0f, rough_clamp);
    float emitted    = luminance(emission);
    final_color = reflections_compress_luminance(final_color, final_knee + emitted, final_knee * 0.5f);
    final_color = reflections_compress_luminance(final_color, ray_limit * 0.5f + emitted, ray_limit * 0.5f);

    // Pack the emitter flag into the distance sign until nrd_pack_reflections.
    // validate_output clamps negatives, so validate before setting the sign.
    float4 result = validate_output(float4(final_color, hit_distance));
    if (emitted > 1e-4f)
        result.a = -result.a;
    tex_uav[thread_id.xy] = result;
}
