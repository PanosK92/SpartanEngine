/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#define RESOURCES_TRANSPARENT
//= INCLUDES ========================
#include "common_vertex_processing.hlsl"
#include "common_glass.hlsl"
#include "brdf.hlsl"
#include "shadow_mapping.hlsl"
#include "sky/cloud_shadow.hlsl"
#include "light_cluster.hlsl"
#include "spherical_harmonics.hlsl"
#include "fog_volume.hlsl"
#include "common_rain.hlsl"
#include "common_car_dirt.hlsl"
#ifdef RAY_TRACING_ENABLED
#include "common_ray_surface.hlsl"
#endif
//===================================

// dual-source output: frame_render = radiance + transmittance * frame_render
struct transparent_output
{
    [[vk::location(0)]] [[vk::index(0)]] float4 radiance      : SV_Target0;
    [[vk::location(0)]] [[vk::index(1)]] float4 transmittance : SV_Target1;
};

static const float glass_ior_air               = 1.0f;
static const float glass_dispersion            = 0.03f;
static const uint  glass_frost_taps            = 4u;
static const float glass_parallax_scale        = 0.18f;
static const uint  glass_refraction_max_steps  = 8u;
static const float glass_refraction_max_dist   = 2.0f;
static const float glass_refraction_thickness  = 0.1f;
static const float glass_refraction_step_len   = glass_refraction_max_dist / (float)glass_refraction_max_steps;
static const float k_polished_glass_alpha      = 0.0025f; // the lobe of roughness 0.05, smoother glass is a flat mirror

static float4 sample_material_texture(gbuffer_vertex vertex, uint texture_index)
{
    return GET_TEXTURE(texture_index).Sample(GET_SAMPLER(sampler_anisotropic_wrap), vertex.uv_misc.xy);
}

float3 compute_refracted_dir(float3 incident_dir, float3 normal, float ior_outer, float ior_inner)
{
    float ior_ratio   = ior_outer / ior_inner;
    float cos_theta_i = -dot(incident_dir, normal);
    float sin_theta_i = sqrt(max(0.0f, 1.0f - cos_theta_i * cos_theta_i));
    float sin_theta_t = ior_ratio * sin_theta_i;
    if (sin_theta_t >= 1.0f)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float cos_theta_t = sqrt(max(0.0f, 1.0f - sin_theta_t * sin_theta_t));
    return normalize(ior_ratio * incident_dir + (ior_ratio * cos_theta_i - cos_theta_t) * normal);
}

float2 compute_refraction_uv(float3 surface_pos_ws, float3 refracted_dir_ws, float depth_transparent, float2 uv)
{
    float3 ray_pos  = world_to_view(surface_pos_ws);
    float3 ray_dir  = world_to_view(refracted_dir_ws, false);
    float3 ray_step = ray_dir * glass_refraction_step_len;
    ray_pos        += ray_dir * 0.02f;

    for (uint i = 0u; i < glass_refraction_max_steps; i++)
    {
        ray_pos       += ray_step;
        float2 ray_uv  = view_to_uv(ray_pos);
        if (!is_valid_uv(ray_uv))
        {
            break;
        }

        float depth_z     = linearize_depth(tex4.SampleLevel(samplers[sampler_point_clamp], ray_uv, 0.0f).r);
        float depth_delta = ray_pos.z - depth_z;
        if (depth_delta > 0.0f && depth_delta < glass_refraction_thickness && depth_z > depth_transparent + 0.01f)
        {
            return screen_uv_to_render_uv(ray_uv);
        }

        if (abs(depth_delta) > glass_refraction_thickness * 10.0f && i > 4u)
        {
            break;
        }
    }

    return uv;
}

// The parallel interfaces of the glass cancel in direction. From the cabin
// a ray enters water through the pane and exits the cap. From outside it
// crosses them in reverse. A flat patch therefore has zero deflection.
float3 rain_transmission(float3 incident, float3 pane, float3 cap, bool outside, float2 screen_uv,
    float pane_depth, float rim, uint view_id)
{
    const float ior = 1.333f;
    float3 entry = outside ? cap : pane;
    float3 exit_normal = outside ? pane : cap;
    float3 water = refract(incident, entry, rcp(ior));
    float cos_i = saturate(-dot(water, exit_normal));
    float k = 1.0f - ior * ior * (1.0f - cos_i * cos_i);
    float cos_t = sqrt(saturate(k));
    float3 ray = ior * water + (ior * cos_i - cos_t) * exit_normal;

    // Project directions, not distant world positions. Limit the angular
    // footprint at grazing angles and reject a ray hitting the cabin trim.
    float3 local = tex.SampleLevel(samplers[sampler_bilinear_clamp], screen_uv_to_render_uv(screen_uv), 0).rgb;
    float3 through = local;
    float escape = smoothstep(-0.08f, 0.08f, k) * (1.0f - pow5(1.0f - cos_t));
    if (escape > 0.0f)
    {
        float4 clip = mul(float4(ray, 0.0f), get_view_projection_for_view(view_id));
        float2 delta = ndc_to_uv(clip.xy / max(clip.w, 0.1f)) - screen_uv;
        delta *= rsqrt(1.0f + dot(delta, delta) * 25.0f);
        float2 uv = screen_uv + delta;
        if (is_valid_uv(uv))
        {
            float depth = linearize_depth(tex4.SampleLevel(samplers[sampler_point_clamp], uv, 0).r);
            float travel = saturate(1.0f - pane_depth / max(depth, 1e-4f));
            float2 at = screen_uv_to_render_uv(lerp(screen_uv, uv, travel));
            through = lerp(local, tex.SampleLevel(samplers[sampler_bilinear_clamp], at, 0).rgb, screen_fade(uv));
        }
    }
    // Above the critical angle only light scattered within the rim escapes.
    return lerp(local * 0.36f, through, escape) * (1.0f - 0.28f * rim);
}

#ifdef RAY_TRACING_ENABLED
float trace_forward_light_visibility(Surface surface, Light light, bool is_glass)
{
    if (light.is_directional())
    {
        float3 direction = normalize(-light.forward);
        float offset     = max(0.01f + surface.camera_to_pixel_length * 0.0001f, rt_lod_offset(surface.camera_to_pixel_length));
        if (is_glass)
        {
            // Hardware-only opaque shadow query keeps specular highlights crisp on car/building glass without software leaf loops.
            RayDesc ray;
            ray.Origin    = surface.position + surface.normal * offset;
            ray.Direction = direction;
            ray.TMin      = 0.001f;
            ray.TMax      = 150.0f;
            RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> q;
            q.TraceRayInline(tlas, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0x11, ray);
            q.Proceed();
            return q.CommittedStatus() != COMMITTED_NOTHING ? 0.0f : 1.0f;
        }
        return rt_trace_visibility(surface.position + surface.normal * offset, direction, 150.0f);
    }

    float3 target        = light.is_area() ? light.compute_closest_point_on_area(surface.position) : light.position;
    float3 to_light      = target - surface.position;
    float distance       = length(to_light);
    float emitter_safety = light.is_area() ? min(min(light.area_width, light.area_height) * 0.5f, 0.08f) + 0.01f : 0.01f;
    if (distance <= emitter_safety + 0.002f)
    {
        return 1.0f;
    }

    float3 direction = to_light / distance;
    float offset     = max(0.001f + min(surface.camera_to_pixel_length * 0.00001f, 0.002f), rt_lod_offset(surface.camera_to_pixel_length));
    return rt_trace_visibility(surface.position + surface.normal * offset, direction, distance - emitter_safety);
}
#endif

void evaluate_forward_light(
    uint light_index,
    Surface surface,
    bool is_glass,
    bool is_front_face,
    inout float3 out_diffuse,
    inout float3 out_specular
)
{
    Light light;
    light.Build(light_index, surface, true);

    if (!light.can_contribute() || !any(light.radiance > 0.0f))
    {
        return;
    }

    // For glass (which has no diffuse term), evaluate specular first and skip tracing an inline RT shadow ray
    // on the ~98% of pixels where the sun specular lobe contributes zero energy (exact lossless early-out).
    if (is_glass)
    {
        AngularInfo angular_info;
        angular_info.Build(light, surface);
        if (angular_info.n_dot_l <= 0.0f)
        {
            return;
        }

        float original_roughness       = surface.roughness;
        float original_roughness_alpha = surface.roughness_alpha;
        if (light.is_area())
        {
            surface.roughness_alpha = light.compute_area_roughness_modification(surface.roughness_alpha, light.distance_to_pixel);
            surface.roughness       = sqrt(surface.roughness_alpha);
        }

        float3 L_specular = surface.anisotropic > 0.0f
            ? BRDF_Specular_Anisotropic(surface, angular_info)
            : BRDF_Specular_Isotropic(surface, angular_info);

        if (surface.clearcoat > 0.0f)
        {
            L_specular *= coat_transmission(surface.clearcoat, angular_info.n_dot_v, angular_info.n_dot_l);
            L_specular += BRDF_Specular_Clearcoat(surface, angular_info);
        }

        surface.roughness       = original_roughness;
        surface.roughness_alpha = original_roughness_alpha;

        float3 contrib = L_specular * light.radiance;
        if (max(contrib.r, max(contrib.g, contrib.b)) <= 1e-4f)
        {
            return;
        }

        float3 L_shadow = 1.0f;
        if (light.has_shadows())
        {
            const float rt_shadow_max_dist = light.is_directional() ? 35.0f : 18.0f;
            // A single pane is also visible from the cabin. Both sides need to
            // test the roof and pillars before showing a solar highlight.
            const bool trace_rt_shadow     = light.is_directional() && surface.camera_to_pixel_length < rt_shadow_max_dist;
            if (is_ray_traced_shadows_enabled() && trace_rt_shadow)
            {
#ifdef RAY_TRACING_ENABLED
                L_shadow = trace_forward_light_visibility(surface, light, true);
#endif
            }
            else if (!is_ray_traced_shadows_enabled())
            {
                L_shadow = compute_shadow(surface, light);
            }
        }

        if (light.is_directional())
        {
            L_shadow *= cloud_shadow_sample(tex6, GET_SAMPLER(sampler_bilinear_clamp), surface.position, normalize(-light.forward), get_camera_position());
        }

        out_specular += contrib * L_shadow;
        return;
    }

    float3 L_shadow = 1.0f;
    if (light.has_shadows())
    {
        const float rt_shadow_max_dist = light.is_directional() ? 60.0f : 18.0f;
        const bool trace_rt_shadow     = is_front_face && surface.camera_to_pixel_length < rt_shadow_max_dist;
        if (is_ray_traced_shadows_enabled() && trace_rt_shadow)
        {
#ifdef RAY_TRACING_ENABLED
            L_shadow = trace_forward_light_visibility(surface, light, false);
#endif
        }
        else if (!is_ray_traced_shadows_enabled())
        {
            L_shadow = compute_shadow(surface, light);
        }
    }

    if (light.is_directional())
    {
        L_shadow *= cloud_shadow_sample(tex6, GET_SAMPLER(sampler_bilinear_clamp), surface.position, normalize(-light.forward), get_camera_position());
    }

    if (!any(L_shadow > 0.0f))
    {
        return;
    }

    light.radiance *= L_shadow;

    AngularInfo angular_info;
    angular_info.Build(light, surface);

    float original_roughness       = surface.roughness;
    float original_roughness_alpha = surface.roughness_alpha;
    if (light.is_area())
    {
        surface.roughness_alpha = light.compute_area_roughness_modification(surface.roughness_alpha, light.distance_to_pixel);
        surface.roughness       = sqrt(surface.roughness_alpha);
    }

    float3 L_specular = surface.anisotropic > 0.0f
        ? BRDF_Specular_Anisotropic(surface, angular_info)
        : BRDF_Specular_Isotropic(surface, angular_info);

    if (surface.clearcoat > 0.0f)
    {
        L_specular *= coat_transmission(surface.clearcoat, angular_info.n_dot_v, angular_info.n_dot_l);
        L_specular += BRDF_Specular_Clearcoat(surface, angular_info);
    }

    out_specular += L_specular * light.radiance;

    surface.roughness       = original_roughness;
    surface.roughness_alpha = original_roughness_alpha;

    if (!is_glass)
    {
        out_diffuse += BRDF_Diffuse(surface, angular_info) * light.radiance * surface.diffuse_energy;
    }
}

#if !defined(API_WEBGPU)
[earlydepthstencil]
#endif
transparent_output main_ps(gbuffer_vertex vertex, bool is_front_face : SV_IsFrontFace)
{
    pass_load_draw_data_from_vertex(vertex.material_index);

    MaterialParameters material = GetMaterial();
    Surface surface             = (Surface)0;
    surface.flags               = material.flags;

    // keep the unflipped outward geometric normal for sky exposure and vehicle rain atlas lookups
    const float  face_sign       = is_front_face ? 1.0f : -1.0f;
    const float3 exterior_normal = normalize(vertex.normal);

    // flip normal and tangent on backfaces so interior views of thin panes always face the camera
    if (!is_front_face)
    {
        vertex.normal  = -vertex.normal;
        vertex.tangent = -vertex.tangent;
    }

    float2 render_res      = get_render_resolution_active();
    float2 screen_uv       = vertex.position.xy / render_res;
    float2 render_uv       = screen_uv_to_render_uv(screen_uv);
    // On close glass a pixel can be smaller than a world-space float step several
    // kilometres from the origin. Keep the reflection normal and footprint relative
    // to the eye. The inverse projection is captured before temporal jitter.
    float2 ndc             = uv_to_ndc(screen_uv) - buffer_frame.taa_jitter_current;
    matrix inv_projection  = is_right_eye_for_view(vertex.view_id) ? buffer_frame.projection_inverted_right : buffer_frame.projection_inverted;
    float4 view_position   = mul(float4(ndc, vertex.position.z, 1.0f), inv_projection);
    float3 camera_to_pixel = mul(view_position.xyz / view_position.w, (float3x3)get_view_inverted_for_view(vertex.view_id));
    float3 position_world  = get_camera_position_for_view(vertex.view_id) + camera_to_pixel;
    float  distance        = fast_sqrt(max(dot(camera_to_pixel, camera_to_pixel), 1e-8f));
    float3 view_dir_in     = camera_to_pixel / distance; // camera -> surface
    float3 view_dir        = -view_dir_in;               // surface -> camera

    float3 dpdx_world     = ddx(camera_to_pixel);
    float3 dpdy_world     = ddy(camera_to_pixel);
    float3 face_normal    = cross(dpdx_world, dpdy_world);
    float  face_len_sq    = dot(face_normal, face_normal);
    face_normal           = face_len_sq > 0.0f ? face_normal * rsqrt(face_len_sq) : normalize(vertex.normal);
    face_normal          *= dot(face_normal, camera_to_pixel) > 0.0f ? -1.0f : 1.0f;

    float4 albedo    = material.color;
    float3 normal    = normalize(vertex.normal);
    float  roughness = material.roughness;
    float  metalness = material.metalness;
    float  occlusion = 1.0f;
    float3 emission  = 0.0f;

    if (surface.has_texture_albedo())
    {
        float4 albedo_sample = sample_material_texture(vertex, material_texture_index_albedo);
        if (material.is_albedo_srgb())
        {
            albedo_sample.rgb = srgb_to_linear(albedo_sample.rgb);
        }
        albedo *= albedo_sample;
    }

    if (surface.has_texture_emissive())
    {
        float3 emissive_sample = sample_material_texture(vertex, material_texture_index_emission).rgb;
        if (material.is_emissive_srgb())
        {
            emissive_sample = srgb_to_linear(emissive_sample);
        }
        emission = emissive_sample * material.emissive_color.rgb;
    }
    else if (material.has_emissive_color())
    {
        emission = material.emissive_color.rgb;
    }
    if (material.emissive_from_albedo())
    {
        emission = material.emissive_strength;
    }

    if (surface.has_texture_normal())
    {
        float3 normal_sample  = sample_material_texture(vertex, material_texture_index_normal).xyz;
        float3 tangent_normal = normalize(unpack(normal_sample));
        if (material.is_normal_green_up())
        {
            tangent_normal.y *= -uv_handedness(vertex.normal, vertex.tangent, dpdx_world, dpdy_world, ddx(vertex.uv_misc.xy), ddy(vertex.uv_misc.xy));
        }
        tangent_normal.z          = fast_sqrt(max(0.0f, 1.0f - dot(tangent_normal.xy, tangent_normal.xy)));
        tangent_normal.xy        *= saturate(max(0.01f, material.normal));
        float3x3 tangent_to_world = make_tangent_to_world_matrix(vertex.normal, vertex.tangent);
        normal                    = normalize(mul(tangent_normal, tangent_to_world).xyz);
    }

    if ((material.has_texture_occlusion() || material.has_texture_roughness() || material.has_texture_metalness()) && get_material_texture_index(pass_get_material_index(), material_texture_index_packed) > 0u)
    {
        float4 packed = sample_material_texture(vertex, material_texture_index_packed);
        occlusion     = lerp(occlusion, packed.r, (float)material.has_texture_occlusion());
        roughness    *= lerp(1.0f, packed.g, (float)material.has_texture_roughness());
        metalness    *= lerp(1.0f, packed.b, (float)material.has_texture_metalness());
    }

    // rain beads and rivulets on car windshields and exposed glass (evaluated with the outward exterior normal)
    const bool rain_vehicle = (vertex.draw_flags & (1u << 7)) != 0u;
    float rain_exposed      = rain_weather_wetness() > 0.0f ? rain_exposure(position_world, exterior_normal) : 0.0f;
    float2 rain_detail      = 0.0f;
    float3 pane_normal      = normal;
    if ((rain_exposed > 0.0f && (rain_vehicle || material.alpha_blend <= 0.0f)) || (rain_vehicle && (buffer_frame.rain_vehicle.x > 0.0f || rain_car_active())))
    {
        float4x4 object_transform = draw_data[buffer_pass.draw_index].transform;
        RainSurface rain_surface;
        rain_surface.vehicle          = rain_vehicle;
        rain_surface.position         = position_world;
        rain_surface.geometric_normal = exterior_normal;
        float3 pivot                  = rain_vehicle && rain_car_active() ? buffer_frame.rain_car_origin.xyz : object_transform[3].xyz;
        rain_surface.offset           = (get_camera_position_for_view(vertex.view_id) - pivot) + camera_to_pixel;
        rain_surface.object_rotation  = float3x3(normalize(object_transform[0].xyz), normalize(object_transform[1].xyz), normalize(object_transform[2].xyz));
        rain_surface.porosity         = saturate((roughness - 0.3f) * 1.8f) * (1.0f - metalness);
        rain_surface.water            = 0.0f;
        rain_surface.footprint        = max(length(dpdx_world), length(dpdy_world));
        rain_surface.exposure         = rain_exposed;
        rain_surface.macro_height     = -1.0f;
        rain_surface.detail           = true;
        float3 rain_normal            = normal * face_sign;
        rain_detail                   = rain_apply(rain_surface, albedo.rgb, rain_normal, roughness, metalness, true);
        normal                        = rain_normal * face_sign;
    }

    // The dashboard reflects in the dry inner surface. Only transmitted
    // light crosses the exterior droplets when seen from the driver's seat.
    const float3 cap_normal = normal;
    const bool thin_glass = material.is_thin_walled() && material.alpha_blend <= 0.0f;
    if (thin_glass && !is_front_face)
        normal = pane_normal;

    // A hit on a transparent part also blocks transmission through that pane.
    float coating = 0.0f;
    bool dirty_part = ((vertex.draw_flags >> 16u) & 16383u) != 0u;
    bool washing = rain_vehicle && buffer_frame.rain_car_micro.w > 0.0f;
    [branch]
    if ((dirty_part || washing) && car_dirt_active())
    {
        float3 exterior = normal * face_sign;
        float width = max(length(dpdx_world), length(dpdy_world));
        if (dirty_part)
            coating = car_part_dirt(vertex.draw_flags, draw_data[buffer_pass.draw_index].transform, position_world, exterior_normal,
                view_dir, width, albedo.rgb, exterior, roughness, metalness, occlusion, emission);
        if (washing)
        {
            float soap = car_dirt_apply(position_world, exterior_normal, view_dir, width, albedo.rgb, exterior, roughness, metalness, occlusion, emission, true);
            coating = lerp(coating, 1.0f, soap);
        }
        normal = exterior * face_sign;
    }

    // Normal variance broadens specular highlights. It must not turn a clear
    // pane into frosted glass at every high-curvature droplet edge.
    const float transmission_roughness = roughness;
    {
        const float SPECULAR_AA_SIGMA2 = 0.25f;
        const float SPECULAR_AA_KAPPA  = 0.18f;
        float3 dndu                    = ddx(normal);
        float3 dndv                    = ddy(normal);
        float variance                 = SPECULAR_AA_SIGMA2 * (dot(dndu, dndu) + dot(dndv, dndv));
        float kernel                   = min(2.0f * variance, SPECULAR_AA_KAPPA);
        roughness                      = fast_sqrt(saturate(roughness * roughness + kernel));
    }

#if defined(API_D3D12) && !defined(API_METAL) && defined(RAY_TRACING_ENABLED)
    // All material samples and derivatives are complete. Helper lanes no
    // longer contribute and can skip the inline rays and light loops.
    if (IsHelperLane())
        return (transparent_output)0;
#endif

    // keep shading normal in the viewer's hemisphere so grazing glass never goes black
    if (dot(normal, view_dir) < 0.0f)
    {
        normal = normalize(normal - view_dir * (dot(normal, view_dir) - 0.001f));
    }

    const bool  coated        = coating > 0.005f;
    const float alpha         = coated ? lerp(material.alpha_blend > 0.0f ? saturate(albedo.a) : 0.0f, 1.0f, coating) : saturate(albedo.a);
    const bool  alpha_blended = material.alpha_blend > 0.0f || coated;
    const bool  is_glass      = !alpha_blended;

    float ior_material  = max(material.ior, 1.0001f);
    float f0_dielectric = pow((glass_ior_air - ior_material) / (glass_ior_air + ior_material), 2.0f);

    surface.albedo                 = albedo.rgb;
    surface.alpha                  = alpha;
    surface.roughness              = saturate(roughness);
    surface.roughness_alpha        = max(surface.roughness * surface.roughness, 0.001f);
    surface.metallic               = is_glass ? 0.0f : saturate(metalness);
    surface.clearcoat              = material.clearcoat;
    surface.clearcoat_roughness    = material.clearcoat_roughness;
    surface.anisotropic            = material.anisotropic;
    surface.anisotropic_rotation   = material.anisotropic_rotation;
    surface.sheen                  = material.sheen;
    surface.sheen_color            = material.sheen_color.rgb;
    surface.sheen_roughness        = material.sheen_color.w;
    surface.alpha_blend            = material.alpha_blend;
    surface.ior                    = ior_material;
    surface.absorption             = material.absorption;
    surface.thickness              = material.thickness;
    surface.thin_walled            = material.is_thin_walled();
    surface.occlusion              = occlusion;
    surface.emissive               = material.emissive_from_albedo()
        ? emission * albedo.rgb * photometric_to_radiometric(lighting_emissive_nits_from_albedo)
        : emission * photometric_to_radiometric(lighting_emissive_nits_texture);
    surface.F0                     = is_glass ? float3(f0_dielectric, f0_dielectric, f0_dielectric) : lerp(float3(f0_dielectric, f0_dielectric, f0_dielectric), surface.albedo, surface.metallic);
    surface.pos                    = uint2(vertex.position.xy);
    surface.uv                     = render_uv;
    surface.depth                  = vertex.position.z;
    surface.position               = position_world;
    surface.normal                 = normal;
    surface.bent_normal            = normal;
    surface.camera_to_pixel        = camera_to_pixel;
    surface.camera_to_pixel_length = distance;
    surface.diffuse_energy         = 1.0f;

    // direct lighting: directional sun + clustered local lights
    float3 direct_diffuse  = 0.0f;
    float3 direct_specular = 0.0f;
    uint   total_lights    = buffer_frame.cluster_light_count;
    if (total_lights > 0u)
    {
        evaluate_forward_light(0u, surface, is_glass, is_front_face, direct_diffuse, direct_specular);
    }
    if (total_lights > 1u)
    {
        float4 hp_left   = mul(float4(surface.position, 1.0f), buffer_frame.view_projection);
        float3 ndc_left  = hp_left.xyz / hp_left.w;
        float2 uv_lookup = float2(ndc_left.x * 0.5f + 0.5f, 0.5f - ndc_left.y * 0.5f);
        float  view_z    = mul(float4(surface.position, 1.0f), buffer_frame.view).z;
        uint3  cid       = cluster_id_from_screen(uv_lookup, view_z);
        uint2  range     = cluster_light_grid[cluster_flat(cid)];

        for (uint k = 0u; k < range.y; k++)
        {
            uint light_idx = cluster_light_indices[range.x + k];
            evaluate_forward_light(light_idx, surface, is_glass, is_front_face, direct_diffuse, direct_specular);
        }
    }

    // reflections: prefiltered sky panorama upgraded with an inline RT ray when RT reflections are active
    float  n_dot_v      = saturate(dot(surface.normal, view_dir));
    float  mip_count    = pass_float(pass_transparent::mip_count);
    float  mip_level    = surface.roughness * surface.roughness * max(mip_count - 1.0f, 0.0f);
    float  rt_weight    = 0.0f;
#ifdef RAY_TRACING_ENABLED
    bool trace_reflection = pass_bool(pass_transparent::ray_traced_reflections) && surface.roughness < 0.35f && distance < 40.0f;
    if (trace_reflection)
        rt_weight = (1.0f - smoothstep(0.20f, 0.35f, surface.roughness)) * (1.0f - smoothstep(28.0f, 40.0f, distance));
#endif
    float3 reflection = 0.0f;
    [branch]
    if (rt_weight != 1.0f)
    {
        float3 reflect_dir = get_dominant_specular_direction(surface.normal, view_dir, surface.roughness);
        float horizon      = saturate(1.0f + dot(reflect_dir, face_normal));
        reflection         = tex5.SampleLevel(samplers[sampler_trilinear_clamp], direction_sphere_uv(reflect_dir), mip_level).rgb * (horizon * horizon);
    }

    float surf_sky_openness = 1.0f;
#ifdef RAY_TRACING_ENABLED
    // Close, smooth glass uses the traced result even on a miss. Only the
    // fallback reflection and non-glass diffuse lighting need surface openness.
    [branch]
    if (pass_bool(pass_transparent::ray_traced_reflections) && (!is_glass || rt_weight < 1.0f))
    {
        float  surf_conf;
        float  surf_open;
        float3 surf_direct;
        radiance_cache_lookup_filtered(surface.position, surface.normal, 0.0f, surf_conf, surf_open, surf_direct);
        surf_sky_openness = lerp(1.0f, surf_open, saturate(surf_conf * 4.0f));
        // prevent raw outdoor skybox fallback from blowing out rough or distant indoor glass
        reflection *= surf_sky_openness;
    }

    if (trace_reflection)
    {
        float3 mirror_dir = reflect(-view_dir, surface.normal);
        if (dot(mirror_dir, face_normal) <= 0.0f)
        {
            mirror_dir = reflect(-view_dir, face_normal);
        }
        mirror_dir = normalize(mirror_dir);

        float base_offset   = 0.002f + distance * 0.0002f;
        float grazing       = 1.0f - n_dot_v;
        float pixel_angle   = 2.0f * tan(buffer_frame.camera_fov * 0.5f) / max(render_res.x, 1.0f);
        // float glass is flat, up to the roughness of a polished pane the ray stays as narrow as its pixel
        float lobe          = max(surface.roughness_alpha - k_polished_glass_alpha, 0.0f);
        float2 cone         = float2(distance * pixel_angle, pixel_angle + lobe);
        // the blas holds the full detail mesh while this pane may be drawn at a lod, step out past the lod error
        float normal_offset = max(base_offset, rt_lod_offset(distance));

        RayDesc refl_ray;
        refl_ray.Origin    = position_world + face_normal * normal_offset + mirror_dir * base_offset * grazing * 2.0f;
        refl_ray.Direction = mirror_dir;
        refl_ray.TMin      = 0.001f;
        refl_ray.TMax      = 40.0f;

        // Opaque solids, including no-shadow and hidden-primary instances.
        RaySurface hit = ray_surface_trace(refl_ray, cone, 0x19);

        // Refresh direct and indirect lighting independently on glass reflection hits.
        float3 traced;
        if (hit.hit)
        {
            float3 diffuse, specular;
            ray_surface_energy(hit, -mirror_dir, diffuse, specular);
            float3 radiance = hit.emission;

            float confidence;
            float cell_openness;
            float3 cell_direct;
            float direct_confidence;
            float3 cached;
            // Hands, the wheel and the dashboard are smaller than a cell and no denoiser follows this
            // pass, so a hit in the cabin blends the faces and cells that a distant one can snap to.
            [branch]
            if (hit.hit_distance < 2.5f)
            {
                // A pane that travels with the camera reflects a cabin that does too. World cells slide
                // through that cabin at speed, so its light comes from the cells that travel along.
                float previous_w = max(vertex.position_previous.w, 1e-4f);
                bool  pane_rides = radiance_cache_surface_rides(position_world, vertex.position_previous.xy / previous_w, vertex.position_previous.w);
                bool  hit_rides  = radiance_cache_hit_rides(pane_rides, hit.position, hit.hit_distance);
                radiance_cache_ride(hit_rides);
                cached = radiance_cache_lookup_volume(hit.position, hit.normal, confidence, cell_openness, cell_direct, direct_confidence);
                radiance_cache_ride(false);

                // Travelling cells start empty when the car pulls away, the world cells cover for them.
                [branch]
                if (hit_rides && min(confidence, direct_confidence) < 1.0f)
                {
                    float  world_confidence, world_openness, world_direct_confidence;
                    float3 world_direct;
                    float3 world_cached = radiance_cache_lookup_volume(hit.position, hit.normal, world_confidence, world_openness, world_direct, world_direct_confidence);
                    cached              = lerp(world_cached, cached, confidence);
                    cell_openness       = lerp(world_openness, cell_openness, confidence);
                    cell_direct         = lerp(world_direct, cell_direct, direct_confidence);
                    confidence          = max(confidence, world_confidence);
                    direct_confidence   = max(direct_confidence, world_direct_confidence);
                }
            }
            else
            {
                cached = radiance_cache_lookup_filtered(hit.position, hit.normal, 0.0f, confidence, cell_openness, cell_direct, direct_confidence);

                // One bounce ray at a time fills a cell, next to neon each settles on its own tint. A window shows
                // whole walls of them without a denoiser, so it takes the bounce from the surface around the hit.
                [branch]
                if (!rain_vehicle && confidence > 0.0f)
                    cached = radiance_cache_lookup_bounced_wide(hit.position, hit.normal, cached);
            }

            if (any(diffuse > 0.0f))
            {
                uint   light_count = pass_uint(pass_transparent::light_count);
                float3 direct      = light_count > 0u ? cell_direct : 0.0f;
                [branch]
                if (direct_confidence < 0.25f && light_count > 0u)
                {
                    float3 fresh = ray_direct_light_diffuse(hit.position, hit.normal, vertex.position.xy, light_count);
                    direct       = lerp(fresh, cell_direct, saturate(direct_confidence * 4.0f));
                }
                radiance += diffuse * direct;

                float3 indirect = cached;
                if (confidence < 0.25f)
                {
                    float hit_open  = (is_split_rc_enabled() || confidence > 0.05f) ? cell_openness : ray_trace_sky_visibility(hit.position, hit.normal, hit.normal);
                    float3 open_sky = ray_sky_ambient(tex5, mip_count, hit.normal) * hit_open;
                    indirect        = lerp(open_sky, cached, saturate(confidence * 4.0f));
                }
                radiance += diffuse * indirect;
            }

            float3 hit_refl  = reflect(mirror_dir, hit.normal);
            float  hit_horiz = saturate(1.0f + dot(hit_refl, hit.geometric_normal));
            float3 sky_spec  = tex5.SampleLevel(GET_SAMPLER(sampler_trilinear_clamp), direction_sphere_uv(hit_refl), hit.roughness * hit.roughness * (mip_count - 1.0f)).rgb;
            radiance        += sky_spec * specular * hit_horiz * hit_horiz * (confidence * cell_openness);
            traced           = radiance;
        }
        else
        {
            traced = tex5.SampleLevel(samplers[sampler_trilinear_clamp], direction_sphere_uv(mirror_dir), mip_level).rgb;
        }
        if (any(isnan(traced)) || any(isinf(traced)))
        {
            traced = 0.0f;
        }

        reflection = rt_weight == 1.0f ? traced : lerp(reflection, traced, rt_weight);
    }
#endif

    float3 surface_radiance = 0.0f;
    float3 transmittance    = 1.0f;

    if (is_glass)
    {
        // Roll off bright sky detail smoothly before the original four-white
        // limit. Apply the same shoulder as the ray fades to the probe.
        float paper_white = rcp(max(LUMINOUS_EFFICACY_MAX * get_effective_exposure(), 1e-6f));
        float luma        = luminance(reflection);
        float excess      = max(luma - paper_white, 0.0f);
        reflection       *= 1.0f - (excess / max(luma, 1e-6f)) * (excess / (excess + 3.0f * paper_white));

        GlassResponse glass = glass_response(n_dot_v, surface.ior, surface.albedo, surface.absorption, surface.thickness, surface.thin_walled);
        float shell_thickness = max(surface.thickness, 0.001f);
        float3 kT = glass.transmission;

        float3 refracted_term = 0.0f;
        float  refract_weight = 0.0f;
        bool has_source = pass_bool(pass_transparent::has_refraction_source);
        if (has_source && surface.thin_walled && transmission_roughness <= 0.06f && rain_detail.x > 0.0f)
        {
            refract_weight = saturate(rain_detail.x);
            refracted_term = rain_transmission(view_dir_in, pane_normal, cap_normal, is_front_face, screen_uv,
                linearize_depth(surface.depth), rain_detail.y, vertex.view_id) * kT * refract_weight;
        }
        else if (has_source && (!surface.thin_walled || transmission_roughness > 0.06f))
        {
            refract_weight = surface.thin_walled ? smoothstep(0.06f, 0.20f, transmission_roughness) : 1.0f;
            float depth_transparent = linearize_depth(surface.depth);
            float3 refracted_dir    = compute_refracted_dir(view_dir_in, surface.normal, glass_ior_air, ior_material);
            float2 refracted_uv     = render_uv;

            if (!surface.thin_walled && dot(refracted_dir, refracted_dir) >= 0.001f)
            {
                float3 tangent     = view_dir_in - surface.normal * dot(view_dir_in, surface.normal);
                float2 fallback_uv = render_uv + tangent.xz * (glass.optical_path * glass_parallax_scale) * get_render_uv_scale();
                refracted_uv       = compute_refraction_uv(surface.position, refracted_dir, depth_transparent, is_valid_render_uv(fallback_uv) ? fallback_uv : render_uv);
            }

            float2 delta = refracted_uv - render_uv;
            float3 background = tex.SampleLevel(samplers[sampler_bilinear_clamp], render_uv, 0.0f).rgb;
            float3 refraction;
            refraction.r = tex.SampleLevel(samplers[sampler_bilinear_clamp], render_uv + delta * (1.0f - glass_dispersion), 0.0f).r;
            refraction.g = tex.SampleLevel(samplers[sampler_bilinear_clamp], refracted_uv, 0.0f).g;
            refraction.b = tex.SampleLevel(samplers[sampler_bilinear_clamp], render_uv + delta * (1.0f + glass_dispersion), 0.0f).b;

            float depth_background = linearize_depth(tex4.SampleLevel(samplers[sampler_point_clamp], render_uv_to_screen_uv(refracted_uv), 0.0f).r);
            float screen_thickness = clamp(depth_background - depth_transparent, 0.0f, 4.0f);
            float blur_metric      = min(max(shell_thickness * 40.0f, screen_thickness * 0.25f), screen_thickness + shell_thickness * 20.0f);
            float blur_radius      = min(surface.roughness_alpha * blur_metric / max(depth_transparent, 0.5f), 0.03f);
            if (blur_radius > 0.0002f)
            {
                float  rotation = noise_blue(vertex.position.xy) * PI2;
                float3 sum      = 0.0f;
                [unroll]
                for (uint t = 0u; t < glass_frost_taps; t++)
                {
                    float  angle  = (t + 0.5f) * 2.399963f + rotation;
                    float  radius = blur_radius * sqrt((t + 0.5f) / glass_frost_taps);
                    float2 tap_uv = refracted_uv + float2(cos(angle), sin(angle)) * radius * get_render_uv_scale();
                    sum          += tex.SampleLevel(samplers[sampler_bilinear_clamp], tap_uv, 0.0f).rgb;
                }
                refraction = sum / (float)glass_frost_taps;
            }

            refraction     = lerp(background, refraction, screen_fade(render_uv_to_screen_uv(refracted_uv)));
            refracted_term = refraction * kT * refract_weight;
        }

        surface_radiance = direct_specular + reflection * glass.reflection + surface.emissive + refracted_term;
        transmittance    = kT * (1.0f - refract_weight);
    }
    else
    {
        float2 env_brdf       = tex3.SampleLevel(samplers[sampler_bilinear_clamp], float2(n_dot_v, surface.roughness), 0.0f).xy;
        float  f90            = compute_f90(surface.F0);
        float3 spec_energy    = (surface.F0 * env_brdf.x + f90 * env_brdf.y) * compute_multiscatter_energy_split_sum(surface.F0, env_brdf);
        float3 F_rough        = surface.F0 + (max(1.0f - surface.roughness.xxx, surface.F0) - surface.F0) * f90 * pow5(saturate(1.0f - n_dot_v));
        float3 diffuse_energy = compute_diffuse_energy(F_rough, surface.metallic);

        float3 sky_sh[9];
        sh_load_l2(tex_transparent_sky_sh, sky_sh);
        float3 ibl_diffuse = sh_irradiance_l2(surface.normal, sky_sh, max(surface.occlusion, 0.1f)) * INV_PI * diffuse_energy * surf_sky_openness;

        // BRDF_Diffuse already includes albedo. Only the sky irradiance still needs it.
        surface_radiance = (direct_diffuse + ibl_diffuse * surface.albedo + direct_specular + reflection * spec_energy + surface.emissive) * surface.alpha;
        transmittance    = (1.0f - surface.alpha).xxx;
    }

    // apply camera-to-glass fog transmittance without double-adding scattering already on the background
    float3 final_radiance = surface_radiance;
    if (pass_bool(pass_transparent::apply_fog))
    {
        FogTransport glass_fog = sample_fog_volume(screen_uv, distance);
        final_radiance         = surface_radiance * glass_fog.transmittance + (1.0f - transmittance) * glass_fog.scattering;
    }

    transparent_output output;
    output.radiance      = validate_output(float4(final_radiance, surface.alpha));
    output.transmittance = float4(saturate(transmittance), 1.0f);
    return output;
}
