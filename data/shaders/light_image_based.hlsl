/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// = INCLUDES ========================
#include "brdf.hlsl"
#include "spherical_harmonics.hlsl"
#include "subsurface_scattering.hlsl"
//====================================

// last frame's opaque gbuffer normals, bound when the gi is last frame's async output
Texture2D<uint2> tex_normal_previous : register(t87);

// approx of multi-bounce (inter-reflection) for ao
float3 gtao_multi_bounce(float visibility, float3 albedo)
{
    // Jimenez et al. 2016 approximation
    float3 a = 2.0404f * albedo - 0.3324f;
    float3 b = -4.7951f * albedo + 0.6417f;
    float3 c = 2.7552f * albedo + 0.6903f;
    
    return max(visibility, ((visibility * a + b) * visibility + c) * visibility);
}

float3 fresnel_schlick_roughness(float cos_theta, float3 F0, float roughness)
{
    // roughness modified fresnel
    return F0 + (max(1.0f - roughness.xxx, F0) - F0) * pow5(saturate(1.0f - cos_theta));
}

[numthreads(THREAD_GROUP_COUNT_X, THREAD_GROUP_COUNT_Y, 1)]
void main_cs(uint3 thread_id : SV_DispatchThreadID)
{
    if (any(thread_id.xy >= uint2(get_render_resolution_active())))
        return;

    // surface setup
    float2 resolution_out;
    tex_uav.GetDimensions(resolution_out.x, resolution_out.y);
    Surface surface;
    surface.Build(thread_id.xy, resolution_out, true, false);

    // sky check
    if (surface.is_sky())
        return;

    // the opaque pass lit everything else before the refraction background was copied
    if (pass_is_transparent() && !surface.is_transparent())
        return;

    // view and energy calculations
    const float3 view_dir = normalize(-surface.camera_to_pixel);
    const float n_dot_v   = saturate(dot(surface.normal, view_dir));
    
    // split-sum approximation: use F0 (not full fresnel) as the LUT already encodes fresnel response
    const bool eye = surface.is_eye();
    float reflection_roughness = eye ? sqrt(surface.clearcoat_roughness) : surface.roughness;
    const float2 envBRDF = (surface.is_water() || eye) ? reflection_env_brdf(reflection_roughness, n_dot_v) : tex2.SampleLevel(samplers[sampler_bilinear_clamp], float2(n_dot_v, reflection_roughness), 0.0f).xy;
    float3 specular_energy = (surface.F0 * envBRDF.x + envBRDF.y) * compute_multiscatter_energy_split_sum(surface.F0, envBRDF);
    
    if (surface.is_water()) specular_energy = saturate(specular_energy);

    // diffuse energy uses roughness-modified fresnel for proper energy conservation
    const float3 F              = fresnel_schlick_roughness(n_dot_v, surface.F0, reflection_roughness);
    float3 diffuse_energy = compute_diffuse_energy(F, surface.metallic);
    if (!eye && surface.clearcoat > 0.0f && surface.is_opaque())
    {
        diffuse_energy = coat_diffuse_energy(diffuse_energy, surface.F0, surface.metallic, surface.ior, surface.clearcoat, n_dot_v);
        if (!is_ray_traced_reflections_enabled())
        {
            float coat_weight = coat_environment(surface.F0, surface.metallic, surface.ior, surface.roughness,
                n_dot_v, surface.clearcoat, surface.clearcoat_roughness, specular_energy);
            specular_energy += coat_weight * lerp(1.0f, surface.coat_tint, saturate(surface.coat_tint_strength));
            reflection_roughness = lerp(surface.roughness, sqrt(saturate(surface.clearcoat_roughness)),
                get_rt_reflection_coat(surface.clearcoat, surface.metallic));
        }
    }

    // specular reflection setup
    float3 dominant_specular_direction = get_dominant_specular_direction(surface.normal, view_dir, reflection_roughness);
    float mip_count_environment        = pass_float(pass_light_image_based::environment_mip_count);
    float mip_level                    = reflection_roughness * reflection_roughness * (mip_count_environment - 1.0f);
    
    // water has analytic normals and an unoccluded sky view, the ao and bent normal terms run on placeholder data and wrongly crush its reflection, so the open ocean keeps only the horizon fade
    float specular_occlusion = 1.0f;
    if (!surface.is_water())
    {
        specular_occlusion = specular_occlusion_bent(surface.bent_normal, surface.occlusion, dominant_specular_direction, n_dot_v, reflection_roughness, reflection_roughness * reflection_roughness);
    }

    // Reflections Off still samples the environment. Both probe solvers
    // measure sky visibility, including blockers beyond the screen.
    const bool use_rt_gi     = is_ray_traced_gi_enabled() && pass_is_opaque() && pass_bool(pass_light_image_based::rt_gi_ready);
    const bool opaque_lobe   = !surface.is_water() && !surface.is_glass();
    const bool split_diffuse = pass_bool(pass_light_image_based::split_diffuse) && opaque_lobe;
    float4 split_incident    = 0.0f;
    if (split_diffuse)
    {
        split_incident = tex.Load(int3(thread_id.xy, 0));
    }
    if (opaque_lobe && !pass_bool(pass_light_image_based::split_specular) && !is_ray_traced_reflections_enabled())
    {
        // Taking the minimum avoids applying local occlusion twice.
        if (split_diffuse)
        {
            specular_occlusion = min(specular_occlusion, saturate(1.0f - split_incident.a));
        }
        else if (use_rt_gi)
        {
            specular_occlusion = min(specular_occlusion, tex.Load(int3(thread_id.xy, 0)).r);
        }
    }

    // horizon fade, lagarde 2014, stops sampling the panorama below the surface plane
    float horizon       = saturate(1.0f + dot(dominant_specular_direction, surface.normal));
    specular_occlusion *= horizon * horizon;

    // environment sampling, specular stays on the prefiltered skysphere
    float3 specular_skysphere = tex3.SampleLevel(
        samplers[sampler_trilinear_clamp],
        direction_sphere_uv(dominant_specular_direction),
        mip_level
    ).rgb;

    // diffuse directional gtao on sh, the sky is integrated over the visibility cone around the
    // bent normal, multi-bounce is applied as a relative boost so occlusion is not squared on top of the cone
    float3 sky_sh[9];
    sh_load_l2(tex5, sky_sh);
    const float ibl_visibility_floor = 0.1f;
    float  raw_visibility = surface.is_grass_blade()
        ? grass_canopy_visibility(surface.occlusion)
        : (surface.is_foliage() ? foliage_canopy_visibility(surface.occlusion, surface.subsurface_scattering) : surface.occlusion);
    float  ibl_visibility = max(raw_visibility, ibl_visibility_floor);
    float3 diffuse_skysphere = sh_irradiance_l2(
        surface.bent_normal,
        sky_sh,
        ibl_visibility
    );
    float3 multi_bounce = gtao_multi_bounce(ibl_visibility, surface.albedo.rgb);
    float3 bounce_boost = multi_bounce / ibl_visibility;

    // screen-probe ray traced gi replaces diffuse sky-sh ambient on opaque surfaces with true multi-bounce indirect lighting
    float3 indirect_diffuse_irradiance = diffuse_skysphere * INV_PI * bounce_boost;
    if (use_rt_gi)
    {
        float3 rt_gi_irradiance = tex6.Load(int3(thread_id.xy, 0)).rgb;
        uint   rt_gi_debug      = pass_uint(pass_light_image_based::rt_gi_debug);
        if (rt_gi_debug > 0u)
        {
            tex_uav[thread_id.xy] = validate_output(float4(rt_gi_irradiance, 0.0f));
            return;
        }
        indirect_diffuse_irradiance = rt_gi_irradiance;
        // Probe radiance has no material micro-occlusion. Apply it after
        // denoising so the filter cannot spread a crevice over open soil.
        // Terrain also receives short contacts from depth-only scatter.
        bool ground_detail = surface.is_terrain() || surface.is_grass_blade() || surface.is_flower();
        bool relief = surface.has_texture_height() && !surface.is_foliage() && surface.subsurface_scattering <= 0.0f;
        if ((ground_detail || relief) && surface.camera_to_pixel_length < 30.0f)
        {
            float weight = 1.0f - smoothstep(12.0f, 30.0f, surface.camera_to_pixel_length);
            float visibility = ground_detail ? ibl_visibility : max(get_material(surface.uv).a, ibl_visibility_floor);
            indirect_diffuse_irradiance *= lerp(1.0f, gtao_multi_bounce(visibility, surface.albedo.rgb), weight);
        }
    }

    if (surface.is_foliage() && surface.is_opaque() && surface.subsurface_scattering > 0.0f)
    {
        // The mean incidence cosine of diffuse irradiance is 2/3. Probe GI only
        // supplies one hemisphere, use it as a local estimate instead of adding sky twice.
        float3 reverse_irradiance = use_rt_gi ? indirect_diffuse_irradiance
            : sh_irradiance_l2(-surface.normal, sky_sh, ibl_visibility) * INV_PI;
        float3 transmission = foliage_transmittance(surface.albedo, surface.subsurface_radius,
            surface.thickness, surface.ior, 2.0f / 3.0f);
        indirect_diffuse_irradiance += reverse_irradiance * transmission * saturate(surface.subsurface_scattering);
    }

    float3 diffuse_ibl = indirect_diffuse_irradiance * diffuse_energy * surface.albedo.rgb;
    float3 specular_ibl = specular_skysphere * specular_energy * specular_occlusion;
    if (surface.is_foliage())
    {
        // Subtle sky cuticle sheen on exposed outer leaves while keeping interior crown cavities deep velvety green
        specular_ibl *= 0.42f * lerp(0.16f, 1.0f, ibl_visibility);
    }
    else if (surface.is_hair())
    {
        specular_ibl *= hair_environment_weight(surface.normal, view_dir, surface.hair_tangent_packed, surface.occlusion) * ibl_visibility;
        diffuse_ibl  *= lerp(0.24f, 0.52f, ibl_visibility);
    }
    else if (eye)
    {
        // Living eye: natural upper-eyelid & orbital-socket ambient shadow over the eyeball
        float eye_lid_shadow = lerp(1.0f, 0.38f, smoothstep(0.04f, 0.52f, surface.normal.y));
        diffuse_ibl         *= eye_lid_shadow;
    }
    else if (!surface.is_transparent() && surface.has_subsurface_profile() && surface.clearcoat <= 0.05f)
    {
        // Multi-bounce colored hemoglobin occlusion lifts dead coal-black inner ears & nostrils into warm living skin cavities,
        // paired with a soft grazing vellus peach-fuzz IBL rim
        float  occ_safe     = max(surface.occlusion, 0.06f);
        float3 skin_occ_rgb = pow(occ_safe, float3(0.56f, 0.85f, 1.06f)) / occ_safe;
        diffuse_ibl        *= min(skin_occ_rgb, float3(2.8f, 1.45f, 1.05f));
        float  vellus_rim   = pow(1.0f - saturate(n_dot_v), 3.8f) * 0.045f * ibl_visibility;
        specular_ibl       += diffuse_skysphere * INV_PI * float3(1.0f, 0.91f, 0.83f) * vellus_rim;
    }

    // transparents have no diffuse lobe, transmission is composited in reflections_apply, a sky
    // lambert layer on top reads as an opaque milky sheet, the specular sky reflection stays
    if (surface.is_water() || surface.is_glass())
    {
        diffuse_ibl = 0.0f;
    }

    // metallic flakes mirror the surroundings through a lobe far wider than the traced reflection, the
    // sky irradiance stands in for it, half of what they reflect is trapped by the coat's total internal reflection
    if (surface.flake_weight > 0.0f && !surface.is_transparent())
    {
        float flake_exit = 0.5f * coat_transmission(surface.clearcoat, n_dot_v, n_dot_v);
        diffuse_ibl     *= 1.0f - surface.flake_weight * 0.6f;
        diffuse_ibl     += indirect_diffuse_irradiance * surface.flake_color * surface.flake_weight * flake_exit;
    }

    // Traced reflections own specular at every roughness. The sky probe has no
    // scene visibility, so blending it back in makes sheltered rough surfaces glow.
    if (is_ray_traced_reflections_enabled())
    {
        specular_ibl = 0.0f;
    }

    // The cosine gather is already Lambert normalized and includes sky misses.
    // Replace lobes independently after all environment-specific adjustments.
    const bool contact = pass_bool(pass_light_image_based::split_contact);
    if (split_diffuse)
    {
        diffuse_ibl = split_incident.rgb * surface.albedo.rgb * diffuse_energy * (contact ? 1.0f : surface.occlusion);
    }
    if (pass_bool(pass_light_image_based::split_specular))
    {
        float3 incident = tex4.Load(int3(thread_id.xy, 0)).rgb;
        specular_ibl    = incident * specular_energy * (contact ? 1.0f : specular_occlusion);
    }

    // transparents take full ibl, fresnel inside the split sum already governs the reflection split
    float3 ibl  = diffuse_ibl + specular_ibl;
    ibl        *= surface.is_glass() ? 1.0f : surface.alpha;

    // output
    tex_uav[thread_id.xy] += validate_output(float4(ibl, 0.0f));
}
