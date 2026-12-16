/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifdef LIGHT_FRAME_LEAN
#define RT_SHADOWS_ONLY
#define LIGHT_STANDARD
#endif

//= INCLUDES =================
#include "common.hlsl"
#include "brdf.hlsl"
#include "shadow_mapping.hlsl"
#include "sky/cloud_shadow.hlsl"
#include "light_cluster.hlsl"
#include "subsurface_scattering.hlsl"
#include "rt_visibility.hlsl"
#include "common_particle_fluid.hlsl"
//============================

// Soft ground/car-cast shadow attenuation through active smoke/dust fluid and froxel density grids
float particle_shadow_transmittance(float3 world_pos, float3 light_dir, float max_dist, uint2 pixel)
{
#ifdef LIGHT_FRAME_LEAN
    return 1.0f;
#endif
    bool has_fluid  = fluid_enabled();
    bool has_volume = pass_bool(pass_particles_fluid::history_valid);
    if (!has_fluid && !has_volume)
    {
        return 1.0f;
    }

    float trace_len = min(max_dist, 6.0f);
    if (trace_len <= 0.15f)
    {
        return 1.0f;
    }

    // Fast spatial rejection: skip the 4-tap 3D texture raymarch for pixels outside both the fluid box and froxel range
    float3 ray_end  = world_pos + light_dir * trace_len;
    bool hit_fluid  = false;
    if (has_fluid)
    {
        float3 box_min = fluid_origin();
        float3 box_max = box_min + fluid_size();
        float3 seg_min = min(world_pos, ray_end);
        float3 seg_max = max(world_pos, ray_end);
        hit_fluid      = all(seg_max >= box_min) && all(seg_min <= box_max);
    }

    bool hit_volume = false;
    if (has_volume)
    {
        float3 cam_pos = get_camera_position();
        float  max_r   = 64.0f + trace_len;
        float3 d0      = world_pos - cam_pos;
        hit_volume     = dot(d0, d0) < (max_r * max_r);
    }

    if (!hit_fluid && !hit_volume)
    {
        return 1.0f;
    }

    float jitter      = noise_blue(float2(pixel));
    float step_len    = trace_len * 0.25f;
    float optical_dep = 0.0f;
    float k           = 64.0f / 0.5f;
    float inv_log_k   = 1.0f / log(k);

    [unroll]
    for (uint i = 0u; i < 4u; i++)
    {
        float  d = ((float)i + 0.25f + jitter * 0.75f) * step_len;
        float3 p = world_pos + light_dir * d;

        float density = 0.0f;
        if (hit_fluid)
        {
            density += fluid_sample_density(p);
        }
        if (hit_volume)
        {
            float4 clip = mul(float4(p, 1.0f), buffer_frame.view_projection);
            if (clip.w > 0.05f)
            {
                float2 uv = (clip.xy / clip.w) * float2(0.5f, -0.5f) + 0.5f;
                if (all(uv > 0.0f) && all(uv < 1.0f))
                {
                    float cam_dist = distance(p, get_camera_position());
                    if (cam_dist < 64.0f)
                    {
                        float slice = saturate(log(max(cam_dist, 0.0f) / 64.0f * (k - 1.0f) + 1.0f) * inv_log_k);
                        float frox  = tex3d.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), float3(uv, slice), 0.0f).a;
                        if (isfinite(frox))
                        {
                            density += max(frox, 0.0f);
                        }
                    }
                }
            }
        }
        optical_dep += density * step_len;
    }

    return exp(-optical_dep * 1.15f);
}

#ifdef RAY_TRACING_ENABLED
// one alpha tested ray from the surface to the light, for local lights without a denoised slot
// and for every light in stereo, the denoised masks only exist for the left eye
float trace_local_light_visibility(Surface surface, Light light)
{
    // Match the shadow mask pass. Backlit cards trace from the light-facing side.
    float3 normal = surface.normal;
    if (surface.is_foliage())
    {
        normal = get_geometric_normal(surface.uv);
        normal *= dot(normal, light.to_pixel) > 0.0f ? -1.0f : 1.0f;
    }
    if (light.is_directional())
    {
        float3 direction = normalize(-light.forward);
        float offset     = max(0.01f + surface.camera_to_pixel_length * 0.0001f, rt_lod_offset(surface.camera_to_pixel_length));
        return rt_trace_visibility(surface.position + normal * offset, direction, 1000.0f);
    }

    float3 target = light.is_area()
        ? light.compute_closest_point_on_area(surface.position)
        : light.position;
    float3 to_light = target - surface.position;
    float distance  = length(to_light);
    // stop before the fixture around the emitter, like the denoised local rays
    float emitter_safety = light.is_area()
        ? min(min(light.area_width, light.area_height) * 0.5f, 0.08f) + 0.01f
        : 0.01f;
    if (distance <= emitter_safety + 0.002f)
    {
        return 1.0f;
    }

    float3 direction = to_light / distance;
    float offset     = max(0.001f + min(surface.camera_to_pixel_length * 0.00001f, 0.002f), rt_lod_offset(surface.camera_to_pixel_length));
    float3 origin    = surface.position + normal * offset;
    return rt_trace_visibility(origin, direction, distance - emitter_safety);
}
#endif

// samples the denoised ray traced shadow with depth-aware bilateral upsample when half-res, rgb so glass casts its colour
float3 sample_ray_traced_shadow(float2 uv, float center_linear_depth)
{
    if (!is_ray_traced_shadows_enabled())
    {
        return 1.0f;
    }

    float3 bilinear_vis = shadow_mask_unpack(tex4.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), uv, 0));

    uint2 shadow_res;
    tex4.GetDimensions(shadow_res.x, shadow_res.y);
    uint2 depth_res;
    tex_depth.GetDimensions(depth_res.x, depth_res.y);
    if (all(shadow_res == depth_res) || all(bilinear_vis >= 0.999f) || all(bilinear_vis <= 0.001f))
    {
        return bilinear_vis;
    }

    // 2x2 depth-aware bilateral upsample only on shadow penumbra pixels (~2% of screen)
    float2 fcoord    = uv * float2(shadow_res) - 0.5f;
    int2   base      = int2(floor(fcoord));
    float2 inv_sres  = 1.0f / float2(shadow_res);
    int2   max_tap   = int2(shadow_res) - 1;
    int2   t00       = clamp(base,                int2(0, 0), max_tap);
    int2   t10       = clamp(base + int2(1, 0),   int2(0, 0), max_tap);
    int2   t01       = clamp(base + int2(0, 1),   int2(0, 0), max_tap);
    int2   t11       = clamp(base + int2(1, 1),   int2(0, 0), max_tap);
    float4 tap_z     = float4(
        get_linear_depth((float2(t00) + 0.5f) * inv_sres),
        get_linear_depth((float2(t10) + 0.5f) * inv_sres),
        get_linear_depth((float2(t01) + 0.5f) * inv_sres),
        get_linear_depth((float2(t11) + 0.5f) * inv_sres)
    );
    float  inv_depth = 1.0f / max(center_linear_depth, 0.1f);
    float4 rel_z     = abs(tap_z - center_linear_depth) * inv_depth;
    if (max(max(rel_z.x, rel_z.y), max(rel_z.z, rel_z.w)) <= 0.05f)
    {
        return bilinear_vis;
    }

    float2 frac_uv = frac(fcoord);
    float4 w_b = float4(
        (1.0f - frac_uv.x) * (1.0f - frac_uv.y),
        frac_uv.x          * (1.0f - frac_uv.y),
        (1.0f - frac_uv.x) * frac_uv.y,
        frac_uv.x          * frac_uv.y
    );
    float4 w     = w_b / (1.0f + rel_z * 20.0f);
    float  w_sum = dot(w, 1.0f);
    if (w_sum <= 1e-5f)
    {
        return bilinear_vis;
    }
    float3 acc =
        shadow_mask_unpack(tex4.Load(int3(t00, 0))) * w.x +
        shadow_mask_unpack(tex4.Load(int3(t10, 0))) * w.y +
        shadow_mask_unpack(tex4.Load(int3(t01, 0))) * w.z +
        shadow_mask_unpack(tex4.Load(int3(t11, 0))) * w.w;
    return acc / w_sum;
}

float3 sample_nrd_local_shadow(float2 uv, uint slot, float center_linear_depth)
{
    if (!is_ray_traced_shadows_enabled() || slot == 0u)
    {
        return 1.0f;
    }

    uint slice = slot - 1u;
    float3 bilinear_vis = shadow_mask_unpack(tex_rt_shadows_local.SampleLevel(GET_SAMPLER(sampler_bilinear_clamp), float3(uv, slice), 0));

    uint shadow_w, shadow_h, layers;
    tex_rt_shadows_local.GetDimensions(shadow_w, shadow_h, layers);
    uint2 depth_res;
    tex_depth.GetDimensions(depth_res.x, depth_res.y);
    if ((shadow_w == depth_res.x && shadow_h == depth_res.y) || all(bilinear_vis >= 0.999f) || all(bilinear_vis <= 0.001f))
    {
        return bilinear_vis;
    }

    uint2  shadow_res = uint2(shadow_w, shadow_h);
    float2 fcoord     = uv * float2(shadow_res) - 0.5f;
    int2   base       = int2(floor(fcoord));
    float2 inv_sres   = 1.0f / float2(shadow_res);
    int2   max_tap    = int2(shadow_res) - 1;
    int2   t00        = clamp(base,                int2(0, 0), max_tap);
    int2   t10        = clamp(base + int2(1, 0),   int2(0, 0), max_tap);
    int2   t01        = clamp(base + int2(0, 1),   int2(0, 0), max_tap);
    int2   t11        = clamp(base + int2(1, 1),   int2(0, 0), max_tap);
    float4 tap_z      = float4(
        get_linear_depth((float2(t00) + 0.5f) * inv_sres),
        get_linear_depth((float2(t10) + 0.5f) * inv_sres),
        get_linear_depth((float2(t01) + 0.5f) * inv_sres),
        get_linear_depth((float2(t11) + 0.5f) * inv_sres)
    );
    float  inv_depth  = 1.0f / max(center_linear_depth, 0.1f);
    float4 rel_z      = abs(tap_z - center_linear_depth) * inv_depth;
    if (max(max(rel_z.x, rel_z.y), max(rel_z.z, rel_z.w)) <= 0.05f)
    {
        return bilinear_vis;
    }

    float2 frac_uv = frac(fcoord);
    float4 w_b = float4(
        (1.0f - frac_uv.x) * (1.0f - frac_uv.y),
        frac_uv.x          * (1.0f - frac_uv.y),
        (1.0f - frac_uv.x) * frac_uv.y,
        frac_uv.x          * frac_uv.y
    );
    float4 w     = w_b / (1.0f + rel_z * 20.0f);
    float  w_sum = dot(w, 1.0f);
    if (w_sum <= 1e-5f)
    {
        return bilinear_vis;
    }
    float3 acc =
        shadow_mask_unpack(tex_rt_shadows_local.Load(int4(t00, slice, 0))) * w.x +
        shadow_mask_unpack(tex_rt_shadows_local.Load(int4(t10, slice, 0))) * w.y +
        shadow_mask_unpack(tex_rt_shadows_local.Load(int4(t01, slice, 0))) * w.z +
        shadow_mask_unpack(tex_rt_shadows_local.Load(int4(t11, slice, 0))) * w.w;
    return acc / w_sum;
}

// depth and normal aware blur, hides the discrete rectangle sample steps
float3 sample_nrd_area_shadow(float2 uv, uint slot)
{
    if (!is_ray_traced_shadows_enabled() || slot == 0u)
    {
        return 1.0f;
    }

    uint slice = slot - 1u;
    float width;
    float height;
    float layers;
    tex_rt_shadows_local.GetDimensions(width, height, layers);
    float2 texel = float2(1.0f / max(width, 1.0f), 1.0f / max(height, 1.0f));

    float center_z  = get_linear_depth(uv);
    float3 center_n = get_normal(uv);

    // Integrate the Gaussian in four bilinear footprints along each axis. Each pair
    // samples at its weighted centroid, with a bilateral guide at the same location.
    static const float offsets[4] = { -2.348645f, -0.468791f, 1.407333f, 3.0f };
    static const float weights[4] = { 0.931183f, 1.882497f, 1.489028f, 0.324652f };
    float4 acc       = 0.0f;
    float weight_sum = 0.0f;

    [loop]
    for (uint y = 0; y < 4; y++)
    {
        [unroll]
        for (uint x = 0; x < 4; x++)
        {
            float2 tap_uv = uv + float2(offsets[x], offsets[y]) * texel;
            float4 visibility = tex_rt_shadows_local.SampleLevel(
                GET_SAMPLER(sampler_bilinear_clamp),
                float3(tap_uv, slice),
                0
            );
            float tap_z      = get_linear_depth(tap_uv);
            float3 tap_n     = get_normal(tap_uv);
            // Relative depth edge-stop so grazing flat floors keep full 2D Gaussian support while silhouettes stay crisp
            float rel_z      = abs(center_z - tap_z) / max(center_z, 0.25f);
            float weight_z   = saturate(1.0f - rel_z * 16.0f);
            float weight_n   = saturate(dot(center_n, tap_n));
            float weight_s   = weights[x] * weights[y];
            float weight     = weight_s * weight_z * weight_n;
            acc             += visibility * weight;
            weight_sum      += weight;
        }
    }

    return shadow_mask_unpack(acc / max(weight_sum, 1e-4f));
}

// Demodulated diffuse: composition applies the actual leaf/blade albedo once.
float3 subsurface_scattering(Surface surface, Light light, float3 base_albedo)
{
    float3 L = -light.to_pixel;
    if (surface.is_foliage())
    {
        float incidence = saturate(dot(surface.normal, -L));
        return light.radiance * (incidence * INV_PI) * foliage_transmittance(
            base_albedo, surface.subsurface_radius, surface.thickness, surface.ior, incidence);
    }
    return light.radiance * subsurface_diffuse_response(dot(surface.normal, L));
}

#ifdef RAY_TRACING_ENABLED
// Light that entered the far side of a thin part of a scattering solid and leaves towards the
// viewer, an ear or a nostril lit from behind. One ray from just under the surface measures the
// solid on the way to the light, a second one checks the light reaches the point where it entered.
// light.radiance carries the unshadowed energy without n_dot_l, the result is demodulated diffuse.
float3 subsurface_transmission(Surface surface, Light light)
{
    // Gate transmission on the true geometric normal so front-lit grazing surfaces (e.g. hands,
    // knuckles, forearms, cheeks) never self-transmit through their own front wall.
    float3 l           = -light.to_pixel;
    float3 geo_normal  = get_geometric_normal(surface.uv);
    float  geo_ndotl   = dot(geo_normal, l);
    float  back_facing = saturate((-geo_ndotl + 0.06f) / 0.26f);
    if (back_facing <= 0.0f)
    {
        return 0.0f;
    }

    float distance_max = 1000.0f;
    if (!light.is_directional())
    {
        float3 target = light.is_area() ? light.compute_closest_point_on_area(surface.position) : light.position;
        distance_max  = length(target - surface.position);
        l             = (target - surface.position) / max(distance_max, 1e-4f);
    }

    float safety = light.is_area() ? min(min(light.area_width, light.area_height) * 0.5f, 0.08f) + 0.01f : 0.01f;
    return light.radiance * back_facing * INV_PI * rt_subsurface_transmittance(
        surface.position, geo_normal, l, distance_max, safety, surface.subsurface_radius);
}
#endif

// The same light without rays. The shadow slices of a local light hold where the light entered the solid, the
// distance from there to the pixel is the thickness. A directional cascade is too coarse to measure millimetres.
float3 subsurface_transmission_shadow_map(Surface surface, Light light)
{
    if (light.is_directional())
    {
        return 0.0f;
    }

    // only the side that faces away from the light. a point the light reaches skims along under its own surface and comes out
    // with next to nothing, and around the terminator the slices hold the outline of the body, where a texel is half solid and
    // half the wall behind it. a head is centimetres thick by then, so the fade only costs the rim of something thin
    float n_dot_l = dot(surface.normal, -light.to_pixel);
    float facing  = saturate((-n_dot_l - 0.05f) / 0.15f);
    if (facing <= 0.0f)
    {
        return 0.0f;
    }

    float radius_max    = max(max(surface.subsurface_radius.x, surface.subsurface_radius.y), surface.subsurface_radius.z);
    float thickness_max = radius_max * 16.0f;
    float thickness     = local_shadow_thickness(light, surface.position);
    if (thickness < 0.0f || thickness > thickness_max)
    {
        return 0.0f;
    }

    float entry = saturate(0.3f - n_dot_l);
    return light.radiance * entry * facing * INV_PI * subsurface_burley_transmittance(thickness, surface.subsurface_radius);
}

bool surface_has_solid_profile(Surface surface)
{
    return !surface.is_foliage() && surface.has_subsurface_profile();
}

bool surface_is_standard(Surface surface, bool foliage_special)
{
    bool special_foliage = foliage_special && surface.is_foliage();
    return !surface.is_hair() && !special_foliage && !surface_has_solid_profile(surface) && !surface.is_eye();
}

void surface_make_standard(inout Surface surface)
{
#ifdef LIGHT_FRAME_LEAN
    surface.flags &= ~((1u << 11) | (1u << 12) | (1u << 21));
#endif
}

// evaluates a single light against the surface, accumulates into the out parameters
// surface is taken by value so per light tweaks do not leak
void evaluate_light(
    uint    light_index,
    uint2   pixel_xy,
    Surface surface,
    float3  base_albedo,
    bool    is_transparent,
    float3  diffuse_precomputed,
    float3  specular_precomputed,
    inout float3 out_diffuse,
    inout float3 out_specular)
{
    Light light;
    light.Build(light_index, surface);

    // raw light energy without n_dot_l, sss needs it since light.radiance bakes n_dot_l in
    float3 light_radiance_raw = light.color * light.intensity * light.attenuation;

    // ReSTIR already supplies reflected radiance. Only integrate the missing transmission lobe.
    if (is_restir_pt_enabled())
    {
#ifdef RAY_TRACING_ENABLED
        light.radiance = light_radiance_raw;
        float3 transmitted = 0.0f;
        if (surface.is_foliage())
        {
            if (light.can_contribute() && dot(surface.normal, light.to_pixel) > 0.0f)
            {
                float visibility = light.has_shadows() ? trace_local_light_visibility(surface, light) : 1.0f;
                transmitted = subsurface_scattering(surface, light, base_albedo) * visibility;
            }
        }
        else
        {
            transmitted = subsurface_transmission(surface, light);
        }
        out_diffuse += transmitted * saturate(surface.subsurface_scattering) *
            (1.0f - surface.metallic) * (1.0f - surface.F0);
#endif
        return;
    }

    float3 L_shadow        = 1.0f;
    float3 L_specular_sum  = 0.0f;
    float3 L_diffuse_term  = 0.0f;
    float3 L_subsurface    = 0.0f;
    float  micro_shadow    = 1.0f;
    // Only solids use the exit-surface query and skin lobes. A thin sheet transmits
    // the shadowed light below, then shares the same spatial diffusion pass.
#ifdef LIGHT_STANDARD
    bool   solid_profile       = false;
#else
    bool   solid_profile       = surface_has_solid_profile(surface) && surface.metallic < 1.0f;
#endif
    float  scattering_fraction = solid_profile || surface.is_water() ? 0.0f : saturate(surface.subsurface_scattering);

    // brdf needs light.radiance, sss needs only raw energy, the gate admits either path
    // cull the inverse square tail clustering cannot, skip when the exposed contribution is sub perceptual
    bool light_can_contribute       = light.can_contribute();
#ifdef LIGHT_STANDARD
    bool has_hair                   = false;
    bool is_eye_surface             = false;
#else
    bool has_hair                   = surface.is_hair() && !is_transparent;
    bool is_eye_surface             = surface.is_eye();
#endif
    bool has_brdf                   = any(light.radiance > 0.0f);
    bool has_sss                    = scattering_fraction > 0.0f && surface.metallic < 1.0f;
    // back lit thin parts measure the solid with rays, without a tlas the shadow slices of a local light stand in for them
    bool transmission_ray_traced    = is_ray_traced_shadows_enabled();
    bool has_transmission           = solid_profile && !is_transparent && !is_eye_surface && (transmission_ray_traced || (light.has_shadows() && !light.is_directional()));

    if (!surface.is_sky() && light_can_contribute && (has_brdf || has_sss || has_transmission || has_hair))
    {
        if (has_transmission)
        {
            // the light enters on the far side, this pixel's own shadow says nothing about it
            Light light_transmitted    = light;
            light_transmitted.radiance = light_radiance_raw;
            float3 transmitted         = 0.0f;
            if (transmission_ray_traced)
            {
            #ifdef RAY_TRACING_ENABLED
                transmitted = subsurface_transmission(surface, light_transmitted);
            #endif
            }
            else
            {
                transmitted = subsurface_transmission_shadow_map(surface, light_transmitted);
            }
            L_subsurface += transmitted * saturate(surface.subsurface_scattering);
        }

        float3 L_shadow_primary = 1.0f;
        float L_shadow_contact = 1.0f;

        {
            // Ray tracing and raster shadow maps are mutually exclusive.
            // Do not blend a raster near/foliage cascade into the RT result.
            // where restir owns the direct light both precomputed terms are zero, only light that passes through the
            // solid is left and it traces its own way, so there is nothing a shadow lookup could darken
            const bool shadowed_output       = has_sss || any(diffuse_precomputed > 0.0f) || any(specular_precomputed > 0.0f);
            const bool want_shadows          = light.has_shadows() && shadowed_output;
            const bool ray_traced            = want_shadows && is_ray_traced_shadows_enabled();
            // The masks were traced at opaque depth in the left eye. Other receivers trace from their own position.
            const bool screen_masks          = !pass_is_transparent() && !is_multiview_active();
            const bool use_rt_shadow_texture = ray_traced && screen_masks && light.is_directional();
            const bool use_nrd_local_shadow  = ray_traced && screen_masks && !light.is_directional() && light.nrd_local_shadow_slot() != 0u;
            const bool use_rt_inline         = ray_traced && !use_rt_shadow_texture && !use_nrd_local_shadow;
            const bool use_shadow_maps       = want_shadows && !ray_traced;

            if (use_rt_shadow_texture)
            {
                L_shadow_primary = sample_ray_traced_shadow(surface.uv, linearize_depth(surface.depth));
            }
            else if (use_nrd_local_shadow)
            {
                if (light.is_area())
                {
                    L_shadow_primary = sample_nrd_area_shadow(surface.uv, light.nrd_local_shadow_slot());
                }
                else
                {
                    L_shadow_primary = sample_nrd_local_shadow(surface.uv, light.nrd_local_shadow_slot(), linearize_depth(surface.depth));
                }
            }
            else if (use_rt_inline)
            {
            #ifdef RAY_TRACING_ENABLED
                // local lights beyond the denoised slots take one hard inline ray
                L_shadow_primary = trace_local_light_visibility(surface, light);
            #endif
            }
            else if (use_shadow_maps)
            {
                L_shadow_primary = compute_shadow(surface, light);
            }

            if (light.is_directional())
            {
                L_shadow_primary *= cloud_shadow_sample(tex5, GET_SAMPLER(sampler_bilinear_clamp), surface.position, normalize(-light.forward), get_camera_position());
                if (surface.is_opaque())
                {
                    L_shadow_primary *= particle_shadow_transmittance(surface.position + surface.normal * 0.08f, normalize(-light.forward), 8.0f, pixel_xy);
                }
            }
            else if (want_shadows && surface.is_opaque() && any(L_shadow_primary > 0.001f))
            {
                float3 target   = light.is_area() ? light.compute_closest_point_on_area(surface.position) : light.position;
                float3 to_light = target - surface.position;
                float  dist     = length(to_light);
                if (dist > 0.35f)
                {
                    L_shadow_primary *= particle_shadow_transmittance(surface.position + surface.normal * 0.08f, to_light / dist, dist - 0.15f, pixel_xy);
                }
            }

            // contact shadows apply on top of whatever produced the primary term, ray traced included.
            // a ray can only hit what is in the acceleration structure, and gpu scatter has no entities
            // behind it, so grass and micro detail cast nothing there. the screen space trace sees them
            // because it reads the depth buffer. min() below takes the darker term, so the pixels the
            // ray already resolved correctly do not change
            if (want_shadows && light.has_shadows_screen_space() && surface.is_opaque())
            {
                float contact = tex_uav_sss[
                    int3(
                        pixel_xy,
                        light_get_screen_space_shadow_slice(
                            light
                        )
                    )
                ].x;
                // Every visible depth sample can cast contact shadows, including foliage
                // impostors. A world-distance fade erased them beyond 75 metres even
                // though the screen-space pass had already paid to compute them.
                L_shadow_contact = contact;
            }
        }

        // Screen-space depth has no leaf thickness; preserve crisp volumetric shadow contrast while keeping foliage from crushing to black
        if (surface.is_foliage())
        {
            L_shadow_contact = lerp(L_shadow_contact, 1.0f, scattering_fraction * 0.22f);
            if (!is_ray_traced_shadows_enabled())
            {
                L_shadow_primary = lerp(L_shadow_primary, max(L_shadow_primary, 0.06f), scattering_fraction * 0.30f);
            }
        }
        if (has_hair)
        {
            // Mildly relax 1-pixel screen-space self-contact shadow on sub-mm temple strands while keeping macro RT shadows 100% strict.
            L_shadow_contact = lerp(L_shadow_contact, 1.0f, 0.28f);
        }
        if (surface.is_grass_blade())
        {
            // Thin blades transmit some sunlight, but still receive the
            // contact from a neighbouring stem at any viewing distance.
            L_shadow_contact = lerp(1.0f, L_shadow_contact, 0.65f);
        }
        if (light.is_directional() && surface.is_foliage() && surface.foliage_sun_shadow > 0.0f)
        {
            L_shadow_primary *= 1.0f - surface.foliage_sun_shadow;
        }
        L_shadow = min(L_shadow_primary, L_shadow_contact);
        if (!has_transmission && !any(L_shadow > 0.0f))
            return;

        // Transmission still needs a clear path to the light. Contact shadows also
        // contain the vegetation that is absent from the ray tracing structure.
        light.radiance     *= L_shadow;
        light_radiance_raw *= L_shadow;

#ifdef LIGHT_FRAME_LEAN
        const bool ocean_enabled = false;
#else
        const bool ocean_enabled = buffer_frame.ocean_enabled > 0.5f;
#endif
        if (light.is_directional() && surface.is_opaque() && ocean_enabled)
        {
            float footprint = ocean_foam_footprint(surface.camera_to_pixel_length, surface.position);
            float3 water_transmission = get_ocean_sun_transmission(surface.position, normalize(-light.forward), footprint, false);
            light.radiance *= water_transmission;
            light_radiance_raw *= water_transmission;
        }

        // The transparency pass applies foam coverage and albedo to this unit-albedo return.
        if (surface.is_water())
            out_diffuse += light.radiance * INV_PI;

        AngularInfo angular_info;
        angular_info.Build(light, surface);

        // chan 2018 microshadowing, ao driven terminator darkening, occlusion 1 means no effect
        // the aperture is centred on the bent normal, so light from the open side of a crevice is kept
        float bent_n_dot_l = saturate(dot(surface.bent_normal, -light.to_pixel));
        float micro_occ    = surface.is_grass_blade()
            ? grass_canopy_visibility(surface.occlusion)
            : (surface.is_foliage() ? foliage_canopy_visibility(surface.occlusion, surface.subsurface_scattering) : surface.occlusion);
        micro_shadow       = microw_shadowing_cod(bent_n_dot_l, micro_occ);

        // area lights widen specular roughness so the highlight matches the light's angular extent
        float original_roughness       = surface.roughness;
        float original_roughness_alpha = surface.roughness_alpha;
        if (light.is_area())
        {
            if (has_hair || (solid_profile && surface.clearcoat <= 0.05f))
            {
                // Add the angular variance of the emitter in half-vector space.
                // The isotropic approximation below would make a smooth fiber
                // nearly matte under a large portrait light.
                float2 angle = atan(0.5f * float2(light.area_width, light.area_height) / max(light.distance_to_pixel, 0.001f));
                surface.roughness_alpha = sqrt(saturate(original_roughness_alpha * original_roughness_alpha + dot(angle, angle) / 24.0f));
            }
            else
            {
                surface.roughness_alpha = light.compute_area_roughness_modification(surface.roughness_alpha, light.distance_to_pixel);
            }
            surface.roughness       = sqrt(surface.roughness_alpha);
        }

        float3 L_specular_lobes = 0.0f;
        const bool is_skin_surface = !has_hair && !is_transparent && !is_eye_surface && solid_profile && surface.clearcoat <= 0.05f;
        if (has_hair)
        {
            // Sample the real G-buffer hair albedo because light.hlsl builds Surface with replace_color_with_one=true.
            // Both diffuse and specular strictly obey real macro shadows (L_shadow) and microshadowing so hair matches scene lighting everywhere.
            float3 hair_albedo = tex_albedo.SampleLevel(samplers[sampler_point_clamp], surface.uv, 0).rgb;
            float3 hair_diffuse;
            float3 hair_specular;
            BRDF_Hair(surface, angular_info, hair_albedo, hair_diffuse, hair_specular);
            float  hair_occ = lerp(0.32f, 1.0f, micro_shadow);
            out_diffuse  += hair_diffuse  * light_radiance_raw * diffuse_precomputed  * hair_occ;
            out_specular += hair_specular * light_radiance_raw * specular_precomputed * hair_occ;
        }
        else if (has_brdf)
        {
            if (is_eye_surface)
            {
                if (light.is_area())
                {
                    // A smooth cornea reflects the emitter's radiance over the
                    // rectangle subtended by the source. Keep its actual shape.
                    float3 ray = reflect(-angular_info.v, surface.normal);
                    float facing = dot(ray, -light.forward);
                    float t = dot(light.position - surface.position, -light.forward) / max(facing, 1e-4f);
                    if (facing > 0.0f && t > 0.0f)
                    {
                        float3 right, up;
                        light.compute_area_light_basis(right, up);
                        float3 hit = surface.position + ray * t - light.position;
                        float2 edge = 0.5f * float2(light.area_width, light.area_height) - abs(float2(dot(hit, right), dot(hit, up)));
                        float blur = max(0.001f, t * surface.clearcoat_roughness * 2.0f);
                        float coverage = smoothstep(-blur, blur, min(edge.x, edge.y));
                        float fresnel = F_Schlick(surface.F0.x, 1.0f, angular_info.n_dot_v);
                        float3 source = light.color * light.intensity * light.compute_attenuation_range(light.distance_to_pixel);
                        out_specular += source * specular_precomputed * L_shadow * (coverage * fresnel * micro_shadow);
                        surface.diffuse_energy *= 1.0f - fresnel;
                    }
                }
                else
                {
                    float a2 = max(1e-6f, surface.clearcoat_roughness * surface.clearcoat_roughness);
                    float fresnel = F_Schlick(surface.F0.x, 1.0f, angular_info.v_dot_h);
                    L_specular_lobes += D_GGX(angular_info.n_dot_h, a2) * V_SmithGGX(angular_info.n_dot_v, angular_info.n_dot_l, a2) * fresnel;
                    surface.diffuse_energy *= 1.0f - fresnel;
                }
            }
            else
            {
                if (surface.anisotropic > 0.0f)
                {
                    L_specular_lobes += BRDF_Specular_Anisotropic(surface, angular_info);
                }
                else if (is_skin_surface)
                {
                    L_specular_lobes += BRDF_Specular_DualLobe_Skin(surface, angular_info, original_roughness);
                }
                else
                {
                    L_specular_lobes += BRDF_Specular_Isotropic(surface, angular_info);
                }

                if (surface.clearcoat > 0.0f)
                {
                    L_specular_lobes *= coat_transmission(surface.clearcoat, angular_info.n_dot_v, angular_info.n_dot_l);
                    L_specular_lobes += BRDF_Specular_Clearcoat(surface, angular_info);
                }
            }

            if (surface.flake_weight > 0.0f)
            {
                L_specular_lobes += BRDF_Specular_Flakes(surface, angular_info, light);
            }

            if (surface.sheen > 0.0f)
            {
                L_specular_lobes += BRDF_Specular_Sheen(surface, angular_info);
            }

            if (surface.is_foliage())
            {
                // Preserve crisp sunlit leaf cuticle sparkle on waxy upper faces while keeping grass blades soft
                L_specular_lobes *= surface.is_grass_blade() ? 0.46f : 0.62f;
            }
        }

        if (has_sss && !has_hair)
        {
            // sss uses raw radiance so it can fire on back faced surfaces
            Light light_sss    = light;
            light_sss.radiance = light_radiance_raw;
            L_subsurface += subsurface_scattering(surface, light_sss, base_albedo) * scattering_fraction;
        }

        L_specular_sum += L_specular_lobes;

        surface.roughness       = original_roughness;
        surface.roughness_alpha = original_roughness_alpha;

        // a leaf transmits on top of reflecting, only solid scattering media trade one for the other
        if (has_brdf && !is_transparent && !has_hair)
        {
            float reflected_fraction = surface.is_foliage() ? 1.0f : 1.0f - scattering_fraction;
            float3 diffuse_lobe = BRDF_Diffuse(surface, angular_info) * reflected_fraction;
            if (is_eye_surface)
            {
                // Natural upper-eyelid & eyelash cast shadow over the upper sclera and iris
                float  eye_lid_shadow = lerp(1.0f, 0.34f, smoothstep(0.04f, 0.52f, surface.normal.y));
                diffuse_lobe         *= BRDF_Eye_Iris_Caustic(surface, angular_info) * eye_lid_shadow;
            }
            else if (is_skin_surface)
            {
                // Subtle hemoglobin terminator warmth complementing real 3.6mm Burley screen-space diffusion
                float term_band = exp(-pow((angular_info.n_dot_l - 0.14f) * 3.6f, 2.0f));
                diffuse_lobe   *= lerp(float3(1.0f, 1.0f, 1.0f), float3(1.09f, 0.96f, 0.90f), term_band * 0.24f);
            }
            L_diffuse_term += diffuse_lobe;
        }
    }

    // Both sides of a leaf already share canopy, cast and contact visibility.
    // Applying the solid-surface AO terminator only to the reflected lobe can
    // extinguish it while the same leaf still transmits light from behind.
    const bool canopy_leaf = has_sss && surface.is_foliage() && !surface.is_grass_blade() && !surface.is_flower();
    // Share the dielectric/coat diffuse budget instead of adding an unbounded glow.
    // Backlit surfaces skip the specular BRDF, so explicitly retain its metal/Fresnel rejection.
    float3 scattering_energy = has_brdf ? surface.diffuse_energy : (1.0f - surface.metallic) * (1.0f - surface.F0);
    const bool is_skin_cavity = !has_hair && !is_transparent && solid_profile && surface.clearcoat <= 0.05f;
    float3 diffuse_micro_shadow = is_skin_cavity
        ? pow(max(micro_shadow, 0.05f), float3(0.58f, 0.86f, 1.08f))
        : float3(micro_shadow, micro_shadow, micro_shadow);
    if (canopy_leaf)
        diffuse_micro_shadow = 1.0f;
    out_diffuse  += (L_diffuse_term * light.radiance * diffuse_precomputed * surface.diffuse_energy) * diffuse_micro_shadow
                 + L_subsurface * scattering_energy * surface.alpha;
    out_specular += (L_specular_sum * light.radiance * specular_precomputed) * micro_shadow;
}

void light_pixel(uint2 pixel)
{
    float2 resolution_out;
    tex_uav.GetDimensions(resolution_out.x, resolution_out.y);
    // Alpha alone selects the pass. In particular the transparent dispatch
    // can reject opaque pixels before fetching their material and SSAO guides.
    float2 uv = (pixel + 0.5f) / resolution_out;
    float4 base = tex_albedo.SampleLevel(samplers[sampler_point_clamp], uv, 0);
    float alpha = base.a;
    bool transparent = alpha > 0.0f && alpha < 1.0f;
    if ((pass_is_opaque() && transparent) || (pass_is_transparent() && !transparent))
        return;
    if (alpha == 0.0f && pass_is_opaque())
    {
        tex_uav[pixel]  = 0.0f;
        tex_uav2[pixel] = 0.0f;
        return;
    }

    Surface surface;
    surface.Build(pixel, resolution_out, true, true);
#ifdef LIGHT_STANDARD
    surface_make_standard(surface);
#endif
    float3 out_diffuse  = 0.0f;
    float3 out_specular = 0.0f;

    if (is_restir_pt_enabled() && (!surface.has_subsurface_profile() || !surface.is_opaque()))
    {
        tex_uav[pixel] = 0.0f;
        return;
    }

    // glass skips alpha on specular and zeroes diffuse, alpha blended surfaces are premultiplied like opaque ones
    // ao is not applied to direct light, it only modulates indirect, contact comes from micro_shadow
    bool   is_transparent       = surface.is_glass();
    float3 specular_precomputed = is_transparent ? float3(1.0f, 1.0f, 1.0f) : float3(surface.alpha, surface.alpha, surface.alpha);
    float3 diffuse_precomputed  = is_transparent ? float3(0.0f, 0.0f, 0.0f) : float3(surface.alpha, surface.alpha, surface.alpha);

    uint total_lights = buffer_frame.cluster_light_count;

    // slot 0 is always the directional sun, evaluated unconditionally because it has no spatial bound
    if (total_lights > 0u)
    {
        evaluate_light(
            0u,
            pixel,
            surface,
            base.rgb,
            is_transparent,
            diffuse_precomputed,
            specular_precomputed,
            out_diffuse,
            out_specular
        );
    }

    // clustered point, spot and area lights
    if (!surface.is_sky() && total_lights > 1u)
    {
        // the cluster grid lives in the left eye view projection space, shared by both vr eyes
        float4 hp_left   = mul(float4(surface.position, 1.0f), buffer_frame.view_projection);
        float3 ndc_left  = hp_left.xyz / hp_left.w;
        float2 uv_lookup = float2(ndc_left.x * 0.5f + 0.5f, 0.5f - ndc_left.y * 0.5f);
        float  view_z    = mul(float4(surface.position, 1.0f), buffer_frame.view).z;
        uint3  cid       = cluster_id_from_screen(uv_lookup, view_z);
        uint   flat_id   = cluster_flat(cid);
        uint2  range     = cluster_light_grid[flat_id];

        for (uint k = 0u; k < range.y; k++)
        {
            uint light_idx = cluster_light_indices[range.x + k];
            evaluate_light(
                light_idx,
                pixel,
                surface,
                base.rgb,
                is_transparent,
                diffuse_precomputed,
                specular_precomputed,
                out_diffuse,
                out_specular
            );
        }
    }

    // Keep thin sheets and solids in separate diffusion groups. Most vegetation is
    // subpixel at driving distances, skip its material and depth reads in the gather.
    float diffuses = 0.0f;
    if (pass_is_opaque() && surface.is_opaque() && surface.has_subsurface_profile() && surface.metallic < 1.0f)
    {
        diffuses = 1.0f;
        // Keep skin diffusion out of the eye. The sclera scatters within
        // its own group, while the refracted iris keeps its fiber lighting.
        if (surface.is_eye())
        {
            diffuses = surface.iris_radial_packed > 0.0f ? 0.0f : 3.0f;
        }
        else if (surface.is_foliage())
        {
            float radius = max(max(surface.subsurface_radius.r, surface.subsurface_radius.g), surface.subsurface_radius.b);
            float limit = 2.5f * radius * abs(get_projection()[1][1]) * get_render_resolution_active().y;
            diffuses = linearize_depth(surface.depth) <= limit ? 2.0f : 0.0f;
        }
    }

    tex_uav[pixel]  = validate_output(float4(out_diffuse,  diffuses));
    tex_uav2[pixel] = validate_output(float4(out_specular, 1.0f));
}

static const uint light_tile_category_standard = 0u;
static const uint light_tile_category_special  = 1u;
static const uint light_tile_category_screen   = 2u;

uint2 light_active_resolution()
{
    uint2 resolution;
    tex_uav.GetDimensions(resolution.x, resolution.y);
    return max(uint2(floor(float2(resolution) * buffer_frame.resolution_scale)), uint2(1u, 1u));
}

uint light_tile_stride()
{
    uint2 tiles = (light_active_resolution() + THREAD_GROUP_COUNT_X - 1u) / THREAD_GROUP_COUNT_X;
    return tiles.x * tiles.y;
}

#if defined(LIGHT_CLASSIFY)
RWStructuredBuffer<IndirectDispatchArgs> light_tile_args : register(u86);
RWStructuredBuffer<uint>                 light_tiles     : register(u87);
groupshared uint gs_tile_special;

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint3 group_id : SV_GroupID, uint group_index : SV_GroupIndex)
{
    if (group_index == 0u)
    {
        gs_tile_special = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    if (all(thread_id.xy < light_active_resolution()))
    {
        float2 resolution_out;
        tex_uav.GetDimensions(resolution_out.x, resolution_out.y);
        float2 uv    = (thread_id.xy + 0.5f) / resolution_out;
        float  alpha = tex_albedo.SampleLevel(samplers[sampler_point_clamp], uv, 0).a;
        if (alpha >= 1.0f)
        {
            Surface surface;
            surface.Build(thread_id.xy, resolution_out, true, true);
            if (!surface_is_standard(surface, pass_bool(pass_light::foliage_special)))
            {
                InterlockedOr(gs_tile_special, 1u);
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (group_index == 0u)
    {
        uint category = gs_tile_special != 0u ? light_tile_category_special : light_tile_category_standard;
        uint slot;
        InterlockedAdd(light_tile_args[category].group_count_x, 1u, slot);
        light_tiles[category * light_tile_stride() + slot] = group_id.x | (group_id.y << 16u);
    }
}
#else
StructuredBuffer<uint> light_tiles : register(t96);

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID, uint3 group_id : SV_GroupID, uint3 group_thread_id : SV_GroupThreadID)
{
    uint2 pixel    = thread_id.xy;
    uint  category = pass_uint(pass_light::tile_category);
    if (category != light_tile_category_screen)
    {
        uint  packed = light_tiles[category * light_tile_stride() + group_id.x];
        uint2 tile   = uint2(packed & 0xffffu, packed >> 16u);
        pixel        = tile * THREAD_GROUP_COUNT_X + group_thread_id.xy;
        if (any(pixel >= light_active_resolution()))
        {
            return;
        }
    }

    light_pixel(pixel);
}
#endif
