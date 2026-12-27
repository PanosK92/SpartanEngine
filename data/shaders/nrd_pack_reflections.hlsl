/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ====================
#include "common_reflections.hlsl"
#include "nrd/NRD.hlsli"
//===============================

// packs gbuffer guides + shaded reflections into nrd reblur specular inputs
// tex       = reflections (rgb radiance, a hit distance, negative for a mesh emitter)
// tex_uav   = in_mv (prev_uv - curr_uv, prev_view_z - curr_view_z)
// tex_uav2  = in_normal_roughness
// tex_uav3  = in_viewz
// tex_uav4  = in_spec_radiance_hitdist

static const float3 k_reblur_hit_dist_params = float3(3.0f, 0.1f, 20.0f);

// NRD assumes alpha = roughness squared. Convert our specular remap so its
// filtering and virtual-image reprojection follow the lobe actually traced.
float get_nrd_roughness(float2 uv)
{
    float coat, alpha;
    get_rt_reflection_roughness(uv, coat, alpha);
    return sqrt(alpha);
}

// radiance shaded for pixel, read from where the shade pass stored it, which is the packed column under checkerboard
float4 pack_radiance(uint2 source, uint2 pixel, uint2 resolution, uint2 active_resolution, bool checkerboard, float denoising_range)
{
    if (pixel.x >= resolution.x)
    {
        return 0.0f;
    }

    const float2 uv = (pixel + 0.5f) / float2(resolution);
    if (!is_valid_render_uv(uv))
    {
        return 0.0f;
    }

    float depth  = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r;
    float view_z = linearize_depth(depth);
    if (depth <= 0.0f || view_z >= denoising_range || get_rt_reflection_cached(uv) >= 1.0f)
    {
        return 0.0f;
    }

    float4 reflection       = tex[source];
    float3 radiance         = max(reflection.rgb, 0.0f);
    float  hit_dist         = abs(reflection.a);
    float  source_coat, source_alpha;
    float  source_roughness = get_rt_reflection_roughness(uv, source_coat, source_alpha);
    float  nrd_roughness    = sqrt(source_alpha);
    float  norm_hit_dist    = REBLUR_FrontEnd_GetNormHitDist(hit_dist, view_z, k_reblur_hit_dist_params, nrd_roughness);

    // Depth- and geometric-normal-aware 3x3 trimmed neighborhood firefly suppressor & hit-distance stabilizer.
    // Thresholds are scaled in exposure-aware paper-white units so dim indoor rooms get the same outlier protection as outdoors,
    // while multi-pixel mirror reflections stay crisp because their neighbors share the same high radiance.
    // A perfect mirror has no fireflies, a lone bright pixel in it is a distant lamp.
    float rough_t = smoothstep(0.04f, 0.35f, source_roughness);
    if (source_alpha > 0.0f)
    {
        float3 normal_ws   = get_normal(uv);
        float3 geo_center  = get_geometric_normal(uv);
        bool   has_geo_c   = dot(geo_center, geo_center) > 0.25f;
        if (has_geo_c && dot(geo_center, normal_ws) < 0.0f)
        {
            geo_center = -geo_center;
        }
        float3 ref_normal  = has_geo_c ? normalize(geo_center) : normal_ws;
        int2   max_src     = int2(checkerboard ? (active_resolution.x + 1u) / 2u : active_resolution.x, active_resolution.y) - 1;
        const int2 offsets[8] =
        {
            int2(-1, -1), int2(0, -1), int2(1, -1),
            int2(-1,  0),              int2(1,  0),
            int2(-1,  1), int2(0,  1), int2(1,  1)
        };

        // Use the existing taps to spread sparse emitter samples over the
        // same rough reflector before denoising. Leave mirror detail intact.
        uint   material    = get_material_index(uv);
        bool   emitter     = reflection.a < 0.0f;
        float3 emitter_sum = emitter ? radiance : 0.0f;
        float  emitter_hits = emitter ? 1.0f : 0.0f;
        float  weight      = 1.0f;

        float luma_sum    = 0.0f;
        float luma_max1   = 0.0f;
        float luma_max2   = 0.0f;
        float hit_sum     = 0.0f;
        float valid_count = 0.0f;

        [unroll]
        for (uint k = 0u; k < 8u; k++)
        {
            int2   src_n   = clamp(int2(source) + offsets[k], int2(0, 0), max_src);
            uint2  px_n    = checkerboard ? reflections_checkerboard_pixel(uint2(src_n)) : uint2(src_n);
            if (any(px_n >= active_resolution))
            {
                continue;
            }
            float2 uv_n    = (float2(px_n) + 0.5f) / float2(resolution);
            float  depth_n = tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv_n, 0).r;
            if (depth_n <= 0.0f)
            {
                continue;
            }
            float  vz_n    = linearize_depth(depth_n);
            if (vz_n >= denoising_range || abs(vz_n - view_z) > view_z * 0.08f + 0.02f)
            {
                continue;
            }
            float3 n_n = get_normal(uv_n);
            if (has_geo_c)
            {
                float3 geo_n = get_geometric_normal(uv_n);
                if (dot(geo_n, geo_n) > 0.25f)
                {
                    if (dot(geo_n, n_n) < 0.0f)
                    {
                        geo_n = -geo_n;
                    }
                    n_n = normalize(geo_n);
                }
            }
            if (dot(n_n, ref_normal) < lerp(0.88f, 0.45f, rough_t))
            {
                continue;
            }

            float4 refl_n = tex[uint2(src_n)];
            float3 rad_n  = max(refl_n.rgb, 0.0f);
            float  ln     = luminance(rad_n);
            if (!isfinite(ln))
            {
                continue;
            }
            if (rough_t > 0.0f && get_material_index(uv_n) == material)
            {
                float w = smoothstep(0.97f, 0.998f, dot(ref_normal, n_n));
                if (refl_n.a < 0.0f)
                {
                    emitter_sum  += rad_n * w;
                    emitter_hits += w;
                }
                weight += w;
            }
            luma_sum += ln;
            if (ln >= luma_max1)
            {
                luma_max2 = luma_max1;
                luma_max1 = ln;
            }
            else if (ln > luma_max2)
            {
                luma_max2 = ln;
            }
            hit_sum     += REBLUR_FrontEnd_GetNormHitDist(abs(refl_n.a), vz_n, k_reblur_hit_dist_params, nrd_roughness);
            valid_count += 1.0f;
        }

        if (valid_count >= 1.0f)
        {
            float trimmed_mean;
            if (valid_count >= 5.0f && rough_t > 0.0f)
            {
                trimmed_mean = (luma_sum - luma_max1 - luma_max2) / (valid_count - 2.0f);
            }
            else if (valid_count >= 2.0f)
            {
                trimmed_mean = (luma_sum - luma_max1) / (valid_count - 1.0f);
            }
            else
            {
                trimmed_mean = luma_sum;
            }
            // On mirror/clearcoat surfaces (rough_t near 0), a thin 1-2 px reflected line (neon bar, text stroke)
            // only has two bright neighbors along the line; keeping luma_max2 as reference preserves crisp lines
            // while still suppressing isolated single-pixel fireflies. Rough lobes (>= 0.09) use pure trimmed_mean.
            float ref_luma    = (valid_count >= 2.0f) ? lerp(max(trimmed_mean, luma_max2), trimmed_mean, smoothstep(0.0f, 0.15f, rough_t)) : trimmed_mean;
            float paper_white = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-4f));
            float luma_cap    = ref_luma * lerp(3.5f, 1.20f, rough_t) + paper_white * lerp(0.12f, 0.008f, rough_t);
            float cur_luma    = luminance(radiance);
            if (!emitter && cur_luma > luma_cap && cur_luma > 1e-6f)
            {
                float excess   = cur_luma - luma_cap;
                float new_luma = luma_cap + excess / (1.0f + excess / max(luma_cap * lerp(0.25f, 0.12f, rough_t), 1e-6f));
                radiance      *= new_luma / cur_luma;
            }
            if (rough_t > 0.0f)
            {
                // Only redistribute marked energy. Unrelated sky and BRDF
                // outliers must still go through the neighborhood limit above.
                float blend = smoothstep(0.055f, 0.18f, source_roughness);
                float3 spread = emitter_sum / weight;
                // A lamp that most of the rays around here hit is resolved and keeps its brightness. A tiny one is met
                // by a stray ray, and at night exposure that one hit would glow as a square, so it gets the limit of any other ray.
                if (emitter_hits > 0.0f)
                {
                    float  limit   = reflections_ray_limit(uv, get_position(depth, render_uv_to_screen_uv(uv)), source_roughness, source_coat, source_alpha) * 0.5f * emitter_hits / weight;
                    float3 limited = reflections_compress_luminance(spread, limit, limit);
                    spread         = lerp(limited, spread, smoothstep(1.5f, 4.5f, emitter_hits));
                }
                radiance = lerp(radiance, (emitter ? 0.0f : radiance) + spread, blend);
                norm_hit_dist = lerp(norm_hit_dist, hit_sum / valid_count, rough_t * 0.85f);
            }
        }
        // prevent ultra-close self-reflection hits on brushed/curved metals from collapsing NRD's blur radius to 1 px
        norm_hit_dist = max(norm_hit_dist, rough_t * 0.12f);
    }

    return REBLUR_FrontEnd_PackRadianceAndNormHitDist(radiance, norm_hit_dist, true);
}

[numthreads(8, 8, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    uint2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    uint2 active_resolution = max(uint2(floor(float2(resolution) * buffer_frame.resolution_scale)), uint2(1u, 1u));
    if (any(thread_id.xy >= active_resolution))
    {
        return;
    }

    const float denoising_range = max(buffer_frame.camera_far * 0.99f, 1.0f);

    // nrd reads the checkerboard signal from the left half only, the right half is left untouched
    bool checkerboard = pass_bool(pass_nrd_reflections::checkerboard);
    if (!checkerboard || thread_id.x < (active_resolution.x + 1u) / 2u)
    {
        uint2 pixel = checkerboard ? reflections_checkerboard_pixel(thread_id.xy) : thread_id.xy;
        tex_uav4[thread_id.xy] = pack_radiance(thread_id.xy, pixel, resolution, active_resolution, checkerboard, denoising_range);
    }

    const float2 uv = (thread_id.xy + 0.5f) / float2(resolution);
    float depth     = is_valid_render_uv(uv) ? tex_depth.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0).r : 0.0f;
    float view_z    = linearize_depth(depth);
    // a pixel past the roughness cut carries no traced signal, nrd skips it the way it skips the sky
    if (depth <= 0.0f || view_z >= denoising_range || get_rt_reflection_cached(uv) >= 1.0f)
    {
        tex_uav[thread_id.xy]  = float4(0.0f, 0.0f, 0.0f, 0.0f);
        // pack a valid unit normal so nrd guide fetches stay finite even though view_z marks the texel out of range
        tex_uav2[thread_id.xy] = NRD_FrontEnd_PackNormalAndRoughness(float3(0.0f, 0.0f, 1.0f), 1.0f, 0.0f);
        tex_uav3[thread_id.xy] = float4(denoising_range * 2.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    float3 normal_ws      = get_normal(uv);
    float  nrd_roughness  = get_nrd_roughness(uv);
    // Relax noisy normal maps toward the face normal, but keep interpolated
    // normals on smooth meshes so the denoiser does not reveal their triangles.
    float3 geo_normal = get_geometric_normal(uv);
    if (dot(geo_normal, geo_normal) > 0.25f && nrd_roughness > 0.05f && material_parameters[get_material_index(uv)].has_texture_normal())
    {
        if (dot(geo_normal, normal_ws) < 0.0f)
        {
            geo_normal = -geo_normal;
        }
        float relax_w = smoothstep(0.05f, 0.40f, nrd_roughness) * 0.65f;
        normal_ws     = normalize(lerp(normal_ws, geo_normal, relax_w));
    }
    float4 velocity       = tex_velocity.SampleLevel(GET_SAMPLER(sampler_point_clamp), uv, 0);
    float2 mv             = velocity.xy * float2(-0.5f, 0.5f);
    // NRD reconstructs previous view depth as view_z + mv.z; velocity.w stores signed previous view depth
    float3 position_ws           = get_position(depth, render_uv_to_screen_uv(uv));
    float  previous_view_z_static = abs(mul(float4(position_ws, 1.0f), buffer_frame.view_previous).z);
    float  previous_view_z        = abs(velocity.w);
    if (!isfinite(previous_view_z) || previous_view_z <= 0.0f || previous_view_z >= FLT_MAX_16U)
    {
        previous_view_z = previous_view_z_static;
    }
    float depth_motion = previous_view_z - view_z;

    float4 prev_clip   = mul(float4(position_ws, 1.0f), get_view_projection_previous_unjittered());
    float  material_id = 0.0f;
    if (prev_clip.w > 1e-4f)
    {
        float2 prev_uv_static = prev_clip.xy / prev_clip.w * float2(0.5f, -0.5f) + 0.5f;
        float2 curr_uv_static = render_uv_to_screen_uv(uv) - buffer_frame.taa_jitter_current * float2(0.5f, -0.5f);
        float2 mv_static      = prev_uv_static - curr_uv_static;
        float  static_px      = length(mv_static * float2(active_resolution));
        float  dyn_px         = length((mv - mv_static) * float2(active_resolution));

        // A driven car or a cabin rides with the camera while the world streams past. Following the reflected world across
        // its curved paint loses the history every frame and leaves blotches that flicker, so reuse the history of the same
        // spot on screen. Decide it from motion alone, a test on the traced hit distance flips between pixels and frames.
        float attached_px = length(mv * float2(active_resolution));
        float attached_dz = abs(depth_motion) / max(view_z, 0.1f);
        if (dyn_px > 0.6f && attached_px < 2.0f && attached_dz < 0.02f)
        {
            material_id = 1.0f;
        }
        // Only apply the tangent-plane mirror invariance override for truly stationary-camera turntables (static_px < 0.25),
        // never on moving cars whose horizontal roofs/hoods translate inside their tangent plane.
        if (static_px < 0.25f && dyn_px > 0.25f)
        {
            // A flat reflector spinning purely inside its own tangent plane (e.g. a rotating showroom turntable disc)
            // leaves the mirror plane invariant: static environment reflections do not drag with the spin.
            float2 prev_uv_surf  = curr_uv_static + mv;
            float2 prev_ndc      = uv_to_ndc(prev_uv_surf);
            float  proj_x        = max(abs(buffer_frame.projection_previous[0][0]), 1e-4f);
            float  proj_y        = max(abs(buffer_frame.projection_previous[1][1]), 1e-4f);
            float3 prev_pos_view = float3(prev_ndc.x * previous_view_z / proj_x, prev_ndc.y * previous_view_z / proj_y, previous_view_z);
            float3 prev_pos_ws   = buffer_frame.camera_position_previous + mul((float3x3)buffer_frame.view_previous, prev_pos_view);
            float3 world_delta   = position_ws - prev_pos_ws;
            float  world_move    = length(world_delta);
            float3 plane_normal  = dot(geo_normal, geo_normal) > 0.25f ? normalize(geo_normal) : normal_ws;
            float  normal_move   = abs(dot(world_delta, plane_normal));
            bool   same_plane    = false;
            if (is_valid_uv(prev_uv_surf))
            {
                uint2  prev_npack  = tex_normal_previous[gbuffer_texel(screen_uv_to_render_uv(prev_uv_surf))];
                float3 prev_geo    = gbuffer_unpack_geometric_normal(prev_npack);
                float3 prev_normal = dot(prev_geo, prev_geo) > 0.25f ? normalize(prev_geo) : gbuffer_unpack_normal(prev_npack);
                same_plane         = dot(plane_normal, prev_normal) > 0.995f;
            }
            if (same_plane && world_move > 1e-4f && normal_move < max(world_move * 0.06f, 0.002f))
            {
                mv           = mv_static;
                depth_motion = previous_view_z_static - view_z;
            }
        }
    }

    tex_uav[thread_id.xy]  = float4(mv, depth_motion, 0.0f);
    tex_uav2[thread_id.xy] = NRD_FrontEnd_PackNormalAndRoughness(normal_ws, nrd_roughness, material_id);
    tex_uav3[thread_id.xy] = float4(view_z, 0.0f, 0.0f, 0.0f);
}
