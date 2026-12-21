/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// Camera rays and all subsequent surface bounces are traced against the scene.
// No G-buffer, screen-space lighting, reservoir reuse or temporal reconstruction.
#include "common.hlsl"
#include "brdf.hlsl"
#include "common_ray_surface.hlsl"
#include "restir_reservoir.hlsl"
#include "rt_visibility.hlsl"
#include "fog_camera.hlsl"

#ifdef PATH_TRACING_GUIDES
#include "nrd/NRD.hlsli"
[[vk::image_format("rgba32f")]] RWTexture2D<float4> pt_diffuse_history  : register(u68);
[[vk::image_format("rgba32f")]] RWTexture2D<float4> pt_specular_history : register(u71);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> pt_diffuse_factor   : register(u72);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> pt_specular_factor  : register(u73);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> pt_emission_history : register(u74);

void pt_nrd_material_factors(RaySurface hit, MaterialParameters mat, float3 view_dir,
    out float3 diffuse_factor, out float3 specular_factor, out float nrd_roughness)
{
    restir_nrd_opaque_factors(mat, hit.albedo, hit.metallic, hit.roughness, saturate(dot(hit.normal, view_dir)),
        false, diffuse_factor, specular_factor, nrd_roughness);
}

float pt_nrd_hit_distance(float3 direct, float3 indirect, float direct_dist, float bounce_dist)
{
    float direct_lum   = luminance(direct);
    float indirect_lum = luminance(indirect);
    float total_lum    = direct_lum + indirect_lum;
    return total_lum > 1e-6f ? (direct_lum * direct_dist + indirect_lum * bounce_dist) / total_lum : bounce_dist;
}
#endif

// This pass always binds an RGBA32F history, including for typed UAV loads.
[[vk::image_format("rgba32f")]] RWTexture2D<float4> pt_history : register(u0);

RaySurface pt_trace(RayDesc ray, float2 cone, uint instance_mask = 0xFF)
{
#ifdef PATH_TRACING_SKY_ONLY
    return (RaySurface)0;
#else
    RayQuery<RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> query;
    query.TraceRayInline(tlas, RAY_FLAG_NONE, instance_mask, ray);
    while (query.Proceed())
    {
        if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
            continue;
        // only cutouts discard by texture alpha, opaque materials ignore it and blending is resolved per hit
        MaterialParameters mat = material_parameters[geometry_infos[query.CandidateInstanceIndex()].material_index];
        if (!mat.is_alpha_tested() || rt_candidate_opaque(query.CandidateInstanceIndex(), RT_CANDIDATE_PRIMITIVE(query),
                query.CandidateTriangleBarycentrics(), ray.Origin + ray.Direction * query.CandidateTriangleRayT()))
            query.CommitNonOpaqueTriangleHit();
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        return (RaySurface)0;
    float2 b = query.CommittedTriangleBarycentrics();
    return ray_surface_reconstruct(query.CommittedRayT(), query.CommittedInstanceIndex(),
        RT_COMMITTED_PRIMITIVE(query), float3(1.0f - b.x - b.y, b), ray, cone, instance_mask == 0x8Fu);
#endif
}

bool pt_is_blended(MaterialParameters mat)
{
    return mat.alpha_blend > 0.5f && !mat.is_alpha_tested();
}

// the engine authors beer lambert density in units of 1/50 metre, a thin shell tints once over its thickness
float3 pt_transmittance(float3 color, float absorption, float distance)
{
    float exponent = max(absorption, 0.0f) * max(distance, 0.0f) * 50.0f;
    return exponent > 0.0f ? pow(saturate(color), exponent) : 1.0f;
}

// Summing internal reflections at both faces of a thin dielectric sheet.
float pt_sheet_reflectance(float cos_i, float ior)
{
    float cos_t;
    float f = restir_dielectric_fresnel(1.0f / ior, cos_i, cos_t);
    return 2.0f * f / (1.0f + f);
}

// A resolved volume supplies its own chord length. An authored optical shell can be
// much thinner than the mesh used to display it (for example a coated glass sample).
float3 pt_medium_transmittance(RestirMediumState medium, float distance, float cosine)
{
    uint index = restir_medium_material(medium.slots.x);
    if (index == RESTIR_NO_MEDIUM) return 1.0f;
    MaterialParameters mat = material_parameters[index];
    if (mat.thickness > 0.0f && (mat.flags & (1u << 13u)) == 0)
        distance = min(distance, mat.thickness / max(abs(cosine), 1e-4f));
    return restir_medium_transmittance(medium, distance);
}

PathSurface pt_bsdf_surface(RaySurface hit, MaterialParameters mat)
{
    PathSurface surface = (PathSurface)0;
    surface.hit_normal = hit.normal;
    surface.geometric_normal = hit.geometric_normal;
    surface.material_index = hit.material_index;
    surface.albedo = hit.albedo;
    surface.roughness = hit.roughness;
    surface.metallic = hit.metallic;
    surface.layered = restir_layered(mat);
    surface.front_facing = hit.front_face;
    surface.ior = max(mat.ior, 1.0f);
    surface.thin_walled = mat.is_thin_walled();
    surface.absorption = mat.absorption;
    surface.thickness = mat.thickness;
    return surface;
}

// A straight shadow connection can cross alpha coverage and thin panes. Solid glass
// changes direction at the boundary and is handled by sampling the dielectric BSDF.
float3 pt_visibility(float3 origin, float3 direction, float distance)
{
    float3 transmittance = 1.0f;
    float  remaining     = max(distance - compute_ray_offset(origin), 0.001f);
    for (uint layer = 0; layer < 8; layer++)
    {
        RayDesc ray;
        ray.Origin    = origin;
        ray.Direction = direction;
        ray.TMin      = 0.001f;
        ray.TMax      = remaining;
        RaySurface surface = pt_trace(ray, float2(0, 0));
        if (!surface.hit)
            return transmittance;

        MaterialParameters mat = material_parameters[surface.material_index];
        if (pt_is_blended(mat))
        {
            transmittance *= 1.0f - surface.alpha;
        }
        else if (restir_is_dielectric(mat) && mat.is_thin_walled())
        {
            float reflectance = pt_sheet_reflectance(saturate(dot(-direction, surface.normal)), max(mat.ior, 1.0f));
            transmittance *= (1.0f - reflectance) * pt_transmittance(surface.albedo, mat.absorption, mat.thickness);
        }
        else
        {
            return 0.0f;
        }

        if (all(transmittance < 1e-4f))
            return 0.0f;
        float offset = compute_ray_offset(surface.position);
        origin       = surface.position - surface.geometric_normal * offset;
        remaining   -= surface.hit_distance + offset;
        if (remaining <= 0.001f)
            return transmittance;
    }
    return 0.0f;
}

float3 pt_direct(RaySurface surface, PathSurface bsdf, float3 view_dir, inout uint seed, bool dielectric, float eta, RestirMediumState medium, bool split_diffuse, out float3 diffuse_light, out float direct_dist)
{
    diffuse_light = 0.0f;
    direct_dist   = 0.0f;
    float3 shading_pos = surface.position;
    uint light_count = (uint)buffer_frame.restir_pt_light_count;
    if (light_count == 0)
        return 0.0f;
    // Select one analytic light and divide by its discrete selection probability.
    uint light_idx = min(uint(random_float(seed) * light_count), light_count - 1);
    LightParameters light = light_parameters[light_idx];

    if (light.intensity <= 0.0f)
        return 0.0f;

    uint light_flags    = light.flags;
    bool is_directional = (light_flags & (1u << 0)) != 0;
    bool is_point       = (light_flags & (1u << 1)) != 0;
    bool is_spot        = (light_flags & (1u << 2)) != 0;
    bool is_area        = (light_flags & (1u << 6)) != 0;

    float3 light_color = light.color.rgb;
    float3 light_dir;
    float  light_dist;
    float  light_pdf    = 1.0f;
    float  attenuation  = 1.0f;

    if (is_directional)
    {
        // A measured panorama already contains the direct sun.
        if (pass_float(pass_path_tracing::environment_scale) > 0.0f)
            return 0.0f;
        light_dir  = -light.direction;
        attenuation = cloud_shadow_sample(tex6, GET_SAMPLER(sampler_bilinear_clamp), shading_pos, light_dir, get_camera_position());
        light_dist = 1e15f;
        light_pdf  = 1.0f;
    }
    else if (is_area && light.area_width > 0.0f && light.area_height > 0.0f)
    {
        float3 light_normal = light.direction;
        // Use the authored roll, matching the primary rectangle and shadows.
        float3 light_right = normalize(light.direction_right);
        float3 light_up = normalize(cross(light_normal, light_right));

        // urena 2013 spherical rectangle solid angle sampling
        float3 ex          = light_right * light.area_width;
        float3 ey          = light_up    * light.area_height;
        float3 rect_origin = light.position - 0.5f * ex - 0.5f * ey;

        float2 xi = random_float2(seed);
        float3 light_sample_pos;
        float  solid_angle;
        sample_spherical_rectangle(shading_pos, rect_origin, ex, ey, xi, light_sample_pos, solid_angle);

        // Tiny or distant emitters lose precision in the spherical excess
        // calculation. Sample their area instead of losing their entire flux.
        bool sample_area = solid_angle < MIN_AREA_LIGHT_SOLID_ANGLE;
        if (sample_area)
            light_sample_pos = light.position + (xi.x - 0.5f) * ex + (xi.y - 0.5f) * ey;

        float3 to_light = light_sample_pos - shading_pos;
        light_dist      = length(to_light);
        if (light_dist < 1e-3f)
            return 0.0f;
        light_dir       = to_light / light_dist;

        float cos_light = dot(-light_dir, light_normal);
        if (cos_light <= 0.0f)
            return 0.0f;

        light_pdf = sample_area ? (light_dist * light_dist) / (cos_light * light.area_width * light.area_height)
                                : 1.0f / solid_angle;
        // the 1/d^2 term is baked into the solid angle pdf, only the artistic range window applies
        attenuation = lighting_range_window(light_dist, light.range);
    }
    else if (is_point || is_spot)
    {
        float3 to_light = light.position - shading_pos;
        light_dist      = length(to_light);
        if (light_dist <= 0.0f) return 0.0f;
        light_dir       = to_light / light_dist;
        light_pdf       = 1.0f;

        if (light.range <= 0.0f || light_dist >= light.range)
        {
            return 0.0f;
        }

        attenuation = lighting_range_window(light_dist, light.range) * lighting_inverse_square(dot(to_light, to_light));

        if (is_spot)
        {
            attenuation *= light_spot_factor(light_flags, -light_dir, light.direction, light.direction_right, light.angle);
        }
    }
    else
    {
        return 0.0f;
    }

    float pdf;
    MaterialParameters mat = material_parameters[bsdf.material_index];
    bool sheet = dielectric && mat.is_thin_walled();
    float3 brdf = restir_surface_evaluate(bsdf, view_dir, light_dir, pdf, 1.0f, dielectric, eta, restir_surface_transmission_tint(bsdf));
    float3 incoming = light_color * light.intensity * attenuation * (float(light_count) / light_pdf);
    bool trace_shadow = is_directional || (buffer_frame.options & frame_option::path_local_shadows) != 0u;
    float3 scattered = 0.0f;
    float3 leaf_transmission = 0.0f;
    if (!dielectric && is_subsurface_diffusion_enabled() && mat.has_subsurface_profile())
    {
        float incidence = -dot(surface.geometric_normal, light_dir);
        float back_facing = saturate((incidence + 0.06f) / 0.26f);
        if (mat.is_foliage())
        {
            // The shadow ray below starts on the light-facing side of the sheet.
            float cosine = saturate(incidence);
            leaf_transmission = foliage_transmittance(surface.albedo, mat.subsurface_radius, mat.thickness, mat.ior, cosine)
                * surface.albedo * (1.0f - surface.metallic) * (0.96f * INV_PI * cosine * saturate(mat.subsurface_scattering));
        }
        else if (back_facing > 0.0f)
        {
            float safety = is_area ? min(min(light.area_width, light.area_height) * 0.5f, 0.08f) + 0.01f : 0.01f;
            scattered = incoming * rt_subsurface_transmittance(shading_pos, surface.geometric_normal, light_dir,
                light_dist, safety, mat.subsurface_radius, trace_shadow) * surface.albedo * (1.0f - surface.metallic) *
                (0.96f * INV_PI * back_facing * saturate(mat.subsurface_scattering));
        }
    }
    diffuse_light = scattered;
    if (!any(brdf > 0.0f) && !any(leaf_transmission > 0.0f)) return scattered;
    bool transmission = dot(surface.geometric_normal, light_dir) < 0.0f;
    if (dielectric && !sheet && transmission)
        restir_medium_cross(medium, bsdf.material_index, 0u, bsdf.front_facing);
    float side = transmission ? -1.0f : 1.0f;
    float3 origin = shading_pos + side * surface.geometric_normal * compute_ray_offset(shading_pos);
    float3 visibility = pt_medium_transmittance(medium, light_dist, dot(surface.geometric_normal, light_dir));
    if (trace_shadow)
        visibility *= pt_visibility(origin, light_dir, light_dist);
    scattered += incoming * visibility * leaf_transmission;
    diffuse_light = scattered;
    if (any(visibility > 0.0f))
    {
        direct_dist = is_directional ? 100.0f : light_dist;
    }
#ifdef PATH_TRACING_GUIDES
    if (split_diffuse)
        diffuse_light += restir_surface_evaluate(bsdf, view_dir, light_dir, pdf, 1.0f, false, 1.0f, 1.0f, 1u) * visibility * incoming;
#endif
    return scattered + brdf * visibility * incoming;
}

RayDesc pt_camera_ray(float2 uv)
{
    RayDesc ray;
    // Reverse-Z near/far points also generate parallel rays for orthographic cameras.
    ray.Origin = get_position(1.0f, uv);
    ray.Direction = normalize(get_position(0.0001f, uv) - ray.Origin);
    ray.TMin = 0.001f;
    ray.TMax = 1e15f;
    return ray;
}

[numthreads(8, 8, 1)]
void main_cs(uint3 tid : SV_DispatchThreadID)
{
    uint2 size;
    pt_history.GetDimensions(size.x, size.y);
    uint stride = pass_uint(pass_path_tracing::stride);
    uint phase = pass_uint(pass_path_tracing::phase);
    uint2 block = tid.xy * stride;
    uint2 pixel = block + uint2(phase % stride, phase / stride);
    if (any(pixel >= size)) return;
    uint samples = pass_uint(pass_path_tracing::samples);
    uint seed = create_seed_for_pass(pixel, samples, 0u);
    float2 uv = (float2(pixel) + random_float2(seed)) / float2(size);
    RayDesc ray = pt_camera_ray(uv);
    float2 cone = float2(0.0f, 2.0f * tan(buffer_frame.camera_fov * 0.5f) / size.y);
    float3 radiance = 0.0f;
    float3 throughput = 1.0f;
    uint max_bounces = pass_uint(pass_path_tracing::bounces);
    RestirMediumState medium = (RestirMediumState)0;
#ifdef PATH_TRACING_GUIDES
    // A spatial filter needs a repeatable surface even at silhouettes and through alpha blending.
    if (pass_bool(pass_path_tracing::write_guides))
    {
        RayDesc guide_ray = pt_camera_ray((float2(pixel) + 0.5f) / float2(size));
        RaySurface guide  = pt_trace(guide_ray, cone, 0x8F);
        bool valid_guide  = false;
        float3 guide_diff_factor = 0.0f;
        float3 guide_spec_factor = 0.01f;
        float guide_roughness    = 1.0f;
        float3 guide_normal      = float3(0.0f, 0.0f, 1.0f);
        float denoising_range    = max(buffer_frame.camera_far * 0.99f, 1.0f);
        float guide_depth        = denoising_range * 2.0f;

        if (guide.hit)
        {
            MaterialParameters guide_mat = material_parameters[guide.material_index];
            if (!restir_is_dielectric(guide_mat))
            {
                valid_guide  = true;
                guide_normal = guide.normal;
                guide_depth  = max(abs(mul(float4(guide.position, 1.0f), buffer_frame.view).z), 1e-3f);
                pt_nrd_material_factors(guide, guide_mat, -guide_ray.Direction, guide_diff_factor, guide_spec_factor, guide_roughness);
            }
        }

        tex_uav2[pixel]           = NRD_FrontEnd_PackNormalAndRoughness(guide_normal, guide_roughness, 0.0f);
        tex_uav3[pixel]           = float4(guide_depth, 0.0f, 0.0f, 0.0f);
        pt_diffuse_factor[pixel]  = float4(guide_diff_factor, valid_guide ? 1.0f : 0.0f);
        pt_specular_factor[pixel] = float4(guide_spec_factor, 1.0f);
    }
#endif
    float3 primary_diffuse     = 0.0f;
    float3 primary_specular    = 0.0f;
    float3 primary_emission    = 0.0f;
    float3 primary_radiance    = 0.0f;
    float3 diffuse_share       = 0.0f;
    float3 sample_diff_factor  = 0.0f;
    float3 sample_spec_factor  = 0.01f;
    float direct_hit_dist      = 0.0f;
    float bounce1_dist         = 100.0f;
    bool has_bounce1           = false;
    bool primary_opaque        = false;
    bool primary_is_dielectric = false;
    bool primary_sky           = true;
    bool primary_ocean         = false;
    float3 primary_position    = 0.0f;
    uint bounce = 0;
    uint transparent_hits = 0;
    while (bounce <= max_bounces)
    {
        RaySurface surface = pt_trace(ray, cone, bounce == 0 ? 0x8Fu : 0xFFu);
        if (bounce == 1)
        {
            bounce1_dist = surface.hit ? surface.hit_distance : 100.0f;
            has_bounce1  = true;
        }
        if (!surface.hit)
        {
            // The camera sees the visible sun disc. Its lighting at scattering vertices is sampled analytically.
            float scale = pass_float(pass_path_tracing::environment_scale);
            float3 sky = (bounce == 0 || scale > 0.0f)
                ? tex3.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(ray.Direction), 0).rgb * (scale > 0.0f ? scale : 1.0f)
                : sample_sky(ray.Direction);
            if (bounce == 0)
            {
                primary_emission = throughput * sky;
            }
            radiance += throughput * sky;
            break;
        }
        MaterialParameters mat = material_parameters[surface.material_index];
        bool is_dielectric = restir_is_dielectric(mat);

        throughput *= pt_medium_transmittance(medium, surface.hit_distance, dot(surface.geometric_normal, ray.Direction));
        if (pt_is_blended(mat) && random_float(seed) >= surface.alpha)
        {
            if (++transparent_hits > 32) break;
            cone = ray_cone_propagate(cone, surface.hit_distance);
            ray.Origin = surface.position - surface.geometric_normal * compute_ray_offset(surface.position);
            continue;
        }
        if (bounce == 0)
        {
            // Use the first accepted surface, after stochastic alpha rejection.
            primary_sky = false;
            primary_position = surface.position;
            primary_ocean = buffer_frame.ocean_enabled > 0.5f && get_camera_position().y >= buffer_frame.ocean_sea_level &&
                material_is_open_water(mat);
            primary_emission = throughput * surface.emission;
        }
        radiance += throughput * surface.emission;
        PathSurface bsdf = pt_bsdf_surface(surface, mat);
        float3 direction;
        float3 diffuse_light;
        float  direct_dist;
        float3 exit_offset = 0.0f;
        if (is_dielectric)
        {
            if (bounce == 0)
            {
                primary_is_dielectric = true;
            }
            float eta = restir_surface_eta(bsdf, medium);
            radiance += throughput * pt_direct(surface, bsdf, -ray.Direction, seed, true, eta, medium, false, diffuse_light, direct_dist);
            if (bounce == max_bounces) break;
            RestirSurfaceSample scatter = restir_surface_sample(bsdf, -ray.Direction, random_float3(seed), 1.0f, true, eta, restir_surface_transmission_tint(bsdf));
            if (!scatter.valid) break;
            direction = scatter.direction;
            throughput *= scatter.weight;
            if (scatter.transmission && bsdf.thin_walled)
            {
                float3 inside = refract(ray.Direction, surface.normal, eta);
                exit_offset = inside * (bsdf.thickness / max(abs(dot(inside, surface.normal)), 0.001f));
            }
            restir_surface_cross_medium(medium, bsdf, scatter);
        }
        else
        {
            float3 direct_total = pt_direct(surface, bsdf, -ray.Direction, seed, false, 1.0f, medium, bounce == 0, diffuse_light, direct_dist);
            radiance += throughput * direct_total;
#ifdef PATH_TRACING_GUIDES
            if (bounce == 0)
            {
                primary_opaque   = true;
                primary_diffuse  = throughput * diffuse_light;
                primary_specular = max(throughput * direct_total - primary_diffuse, 0.0f);
                primary_radiance = radiance;
                direct_hit_dist  = direct_dist;
                float unused_r;
                pt_nrd_material_factors(surface, mat, -ray.Direction, sample_diff_factor, sample_spec_factor, unused_r);
            }
#endif
            if (bounce == max_bounces) break;
            float pdf;
            direction = sample_reflection_brdf(surface.albedo, surface.roughness, surface.metallic,
                surface.normal, surface.geometric_normal, -ray.Direction, random_float2(seed), pdf, 1.0f);
            if (!(pdf > 0.0f)) break;
            float eval_pdf;
            float3 total = restir_surface_evaluate(bsdf, -ray.Direction, direction, eval_pdf, 1.0f);
#ifdef PATH_TRACING_GUIDES
            if (bounce == 0)
            {
                float3 diffuse = restir_surface_evaluate(bsdf, -ray.Direction, direction, eval_pdf, 1.0f, false, 1.0f, 1.0f, 1u);
                diffuse_share = saturate(diffuse / max(total, 1e-20f));
            }
#endif
            throughput *= total / pdf;
        }
        if (!all(isfinite(throughput))) break;
        if (bounce >= 3)
        {
            float survival = clamp(max(throughput.x, max(throughput.y, throughput.z)), 0.05f, 0.95f);
            if (random_float(seed) >= survival) break;
            throughput /= survival;
        }
        cone = ray_cone_propagate(cone, surface.hit_distance);
        cone.y = max(cone.y, surface.roughness * 0.1f);
        float side = dot(direction, surface.geometric_normal) >= 0.0f ? 1.0f : -1.0f;
        ray.Origin = surface.position + exit_offset + side * surface.geometric_normal * compute_ray_offset(surface.position);
        ray.Direction = direction;
        ++bounce;
    }
    if (!all(isfinite(radiance))) radiance = 0.0f;
    // Apply the camera segment to this sample only, never to the running mean.
    FogTransport fog = sample_camera_fog(uv, random_float2(seed), primary_sky, primary_position, primary_ocean);
#ifdef PATH_TRACING_GUIDES
    uint denoiser_samples = pass_uint(pass_path_tracing::denoiser_samples);
    float3 diff_irrad     = 0.0f;
    float3 spec_irrad     = 0.0f;
    float  diff_hit_dist  = 10.0f;
    float  spec_hit_dist  = 10.0f;
    float3 emit_sample    = primary_is_dielectric ? radiance : primary_emission;
    if (!all(isfinite(emit_sample))) emit_sample = 0.0f;

    if (primary_opaque)
    {
        float3 indirect      = max(radiance - primary_radiance, 0.0f);
        float3 diff_indirect = diffuse_share * indirect;
        float3 spec_indirect = (1.0f - diffuse_share) * indirect;
        float3 diff_rad      = max(primary_diffuse + diff_indirect, 0.0f);
        float3 spec_rad      = max(primary_specular + spec_indirect, 0.0f);

        diff_irrad = float3(
            sample_diff_factor.x > 1e-4f ? diff_rad.x / sample_diff_factor.x : 0.0f,
            sample_diff_factor.y > 1e-4f ? diff_rad.y / sample_diff_factor.y : 0.0f,
            sample_diff_factor.z > 1e-4f ? diff_rad.z / sample_diff_factor.z : 0.0f
        );
        spec_irrad = spec_rad / sample_spec_factor;

        float bounce_dist = has_bounce1 ? clamp(bounce1_dist, 0.01f, 100.0f) : 10.0f;
        float direct_d    = direct_hit_dist > 0.0f ? clamp(direct_hit_dist, 0.01f, 100.0f) : bounce_dist;
        diff_hit_dist     = pt_nrd_hit_distance(primary_diffuse, diff_indirect, direct_d, bounce_dist);
        spec_hit_dist     = pt_nrd_hit_distance(primary_specular, spec_indirect, direct_d, bounce_dist);
    }

    if (!all(isfinite(diff_irrad))) diff_irrad = 0.0f;
    if (!all(isfinite(spec_irrad))) spec_irrad = 0.0f;

    // In-scattering is independent of the material and bypasses NRD demodulation.
    float4 diff_accum = float4(diff_irrad * fog.transmittance, diff_hit_dist);
    float4 spec_accum = float4(spec_irrad * fog.transmittance, spec_hit_dist);
    float3 emit_accum = emit_sample * fog.transmittance + fog.scattering;
    if (denoiser_samples > 0)
    {
        float weight = rcp(float(denoiser_samples) + 1.0f);
        diff_accum   = lerp(pt_diffuse_history[pixel], diff_accum, weight);
        spec_accum   = lerp(pt_specular_history[pixel], spec_accum, weight);
        emit_accum   = lerp(pt_emission_history[pixel].rgb, emit_accum, weight);
    }
    pt_diffuse_history[pixel]  = diff_accum;
    pt_specular_history[pixel] = spec_accum;
    pt_emission_history[pixel] = float4(emit_accum, 1.0f);
    tex_uav4[pixel] = RELAX_FrontEnd_PackRadianceAndHitDist(diff_accum.rgb, diff_accum.a, true);
    tex_uav5[pixel] = RELAX_FrontEnd_PackRadianceAndHitDist(spec_accum.rgb, spec_accum.a, true);
#endif
    radiance = radiance * fog.transmittance + fog.scattering;
    if (samples == 0 && phase == 0)
    {
        // Navigation preview. Each following phase overwrites its own pixel before any averaging.
        for (uint y = block.y; y < min(block.y + stride, size.y); ++y)
            for (uint x = block.x; x < min(block.x + stride, size.x); ++x)
                pt_history[uint2(x, y)] = float4(radiance, 1.0f);
    }
    else
    {
        if (samples > 0)
            radiance = lerp(pt_history[pixel].rgb, radiance, 1.0f / (float(samples) + 1.0f));
        pt_history[pixel] = float4(radiance, 1.0f);
    }
}
