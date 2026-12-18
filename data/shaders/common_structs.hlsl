/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_STRUCT
#define SPARTAN_COMMON_STRUCT

// A water material with a finite column depth is a mesh-bounded pool.
// Zero depth retains the global water medium used by seas and rivers.
bool material_is_open_water(MaterialParameters material)
{
    return (material.flags & (1u << 13u)) != 0u && material.thickness <= 0.0f;
}

struct Surface
{
    // properties
    uint   flags;
    float3 albedo;
    float  alpha;
    float  roughness;
    float  roughness_alpha;
    float  metallic;
    float  clearcoat;
    float  clearcoat_roughness;
    float  anisotropic;
    float  anisotropic_rotation;
    float  sheen;
    float3 sheen_color;     // black derives the sheen from albedo * sheen
    float  sheen_roughness;
    float  alpha_blend;
    float  subsurface_scattering;
    float3 subsurface_radius; // burley diffusion distance per channel in meters, zero without a diffusion profile
    float  flake_strength;
    float  flake_scale;
    float  pearl_strength;
    float3 pearl_color;
    float3 coat_tint;
    float  coat_tint_strength;
    uint   flake_code;   // see gbuffer_pack_paint, 0 is the unresolved aggregate
    float  flake_weight; // flake_strength left after decals
    float3 flake_color;
    float  ior;
    float  absorption;
    float  thickness;
    bool   thin_walled;
    float  occlusion;
    float  foliage_sun_shadow;
    float  hair_tangent_packed;
    float  iris_radial_packed;
    float3 emissive;
    float3 F0;
    uint2  pos;
    float2 uv;
    float  depth;
    float3 position;
    float3 normal;
    float3 bent_normal;
    float3 camera_to_pixel;
    float  camera_to_pixel_length;
    float3 diffuse_energy;

    // easy access to certain properties
    bool has_texture_height()            { return flags & uint(1U << 0);  }
    bool has_texture_normal()            { return flags & uint(1U << 1);  }
    bool has_texture_albedo()            { return flags & uint(1U << 2);  }
    bool has_texture_roughness()         { return flags & uint(1U << 3);  }
    bool has_texture_metalness()         { return flags & uint(1U << 4);  }
    bool has_texture_alpha_mask()        { return flags & uint(1U << 5);  }
    bool has_texture_emissive()          { return flags & uint(1U << 6);  }
    bool has_texture_occlusion()         { return flags & uint(1U << 7);  }
    bool is_terrain()                    { return flags & uint(1U << 8);  }
    bool has_wind_animation()            { return flags & uint(1U << 9);  }
    bool color_variation_from_instance() { return flags & uint(1U << 10); }
    bool is_grass_blade()                { return flags & uint(1U << 11); }
    bool is_flower()                     { return flags & uint(1U << 12); }
    bool is_river()                      { return flags & uint(1U << 28); }
    bool is_water()                      { return flags & uint(1U << 13); }
    bool is_pool()                       { return is_water() && thickness > 0.0f; }
    bool is_tessellated()                { return flags & uint(1U << 14); }
    bool is_motion_blur_radial()         { return flags & uint(1U << 19); }
    bool is_skid_mark()                  { return flags & uint(1U << 20); }
    bool is_foliage()                    { return (flags & uint(1U << 21)) || is_grass_blade() || is_flower(); }
    bool is_hair()                       { return (flags & uint(1U << 26)) != 0u; }
    bool is_sky()                        { return alpha == 0.0f; }
    bool is_opaque()                     { return alpha == 1.0f; }
    bool is_eye()                        { return is_opaque() && !is_foliage() && !is_hair() && is_cornea(clearcoat, clearcoat_roughness, subsurface_scattering); }
    bool is_transparent()                { return alpha > 0.0f && alpha < 1.0f; }
    bool is_alpha_blended()              { return is_transparent() && alpha_blend > 0.0f; }
    bool is_glass()                      { return is_transparent() && alpha_blend <= 0.0f; }
    // Solids and plant sheets share lateral diffusion, but only solids have a second surface to trace.
    bool has_subsurface_profile()        { return is_subsurface_diffusion_enabled() && subsurface_scattering > 0.0f && max(max(subsurface_radius.x, subsurface_radius.y), subsurface_radius.z) > 0.0f && !is_hair(); }
    
    void Build(uint2 position_screen, float2 resolution_out, bool use_albedo, bool replace_color_with_one)
    {
        // initialize properties
        pos = position_screen;
        uv = (position_screen + 0.5f) / resolution_out;

        // access resources
        float4 sample_albedo        = !use_albedo ? 0.0f : tex_albedo.SampleLevel(samplers[sampler_point_clamp], uv, 0);
        uint2 texel                 = gbuffer_texel(uv);
        uint normal_packed          = tex_normal[texel].x;
        uint material_packed        = tex_material[texel];
        float4 sample_material      = gbuffer_unpack_material(material_packed);
        float sample_depth          = tex_depth.SampleLevel(samplers[sampler_point_clamp], uv, 0).r;
        MaterialParameters material = material_parameters[gbuffer_unpack_material_index(normal_packed, material_packed)];

        // initialize properties
        depth                 = sample_depth;
        normal                = gbuffer_unpack_normal(normal_packed);
        flags                 = material.flags;
        albedo                = replace_color_with_one ? 1.0f : sample_albedo.rgb;
        alpha                 = sample_albedo.a;
        roughness             = sample_material.r;
        metallic              = sample_material.g;
        emissive              = tex_emissive.SampleLevel(samplers[sampler_point_clamp], uv, 0).rgb;
        // glass is always dielectric, force metallic 0 so f0 stays at the 0.04 dielectric value
        bool alpha_transparent = (alpha > 0.0f && alpha < 1.0f);
        metallic               = alpha_transparent ? 0.0f : metallic;
        // the lit passes demodulate albedo out of diffuse only, a metal's reflectance is its albedo.
        // Honor authored dielectric IOR (e.g. skin IOR 1.40 -> F0 0.0278, eyes 1.38 -> 0.0255, fabric 1.35 -> 0.0222, default glass 1.5 -> 0.04)
        float ior_safe         = max(material.ior, 1.001f);
        float f0_from_ior      = (ior_safe - 1.0f) / (ior_safe + 1.0f);
        float f0_dielectric    = is_water() ? 0.02037f : clamp(f0_from_ior * f0_from_ior, 0.015f, 0.08f);
        F0                     = lerp(f0_dielectric, sample_albedo.rgb, metallic);
        foliage_sun_shadow     = is_foliage() ? sample_material.b : 0.0f;
        hair_tangent_packed    = is_hair() ? sample_material.b : 0.0f;
        iris_radial_packed     = material_is_eye(material) ? sample_material.b : 0.0f;
        float decal_coverage   = is_foliage() ? 0.0f : gbuffer_decal_coverage(sample_material.b, material);
        anisotropic           = material.anisotropic;
        anisotropic_rotation  = material.anisotropic_rotation;
        clearcoat             = material.clearcoat * (1.0f - decal_coverage);
        clearcoat_roughness   = material.clearcoat_roughness;
        sheen                 = material.sheen;
        sheen_color           = material.sheen_color.rgb;
        sheen_roughness       = material.sheen_color.w;
        alpha_blend           = material.alpha_blend;
        subsurface_scattering = material.subsurface_scattering;
        subsurface_radius     = material.subsurface_radius;
        flake_strength        = material.flake_strength;
        flake_scale           = material.flake_scale;
        pearl_strength        = material.pearl_strength;
        pearl_color           = material.pearl_color.rgb;
        coat_tint             = material.coat_tint.rgb;
        coat_tint_strength    = material.coat_tint.a;
        flake_code            = gbuffer_flake_code(sample_material.b, material);
        flake_weight          = saturate(material.flake_strength) * (1.0f - decal_coverage);
        flake_color           = paint_flake_color(sample_albedo.rgb);
        ior                   = material.ior;
        absorption            = material.absorption;
        thickness             = material.thickness;
        thin_walled           = material.is_thin_walled();
        diffuse_energy        = 1.0f;

        // roughness is authored as perceptual roughness, as is convention
        roughness_alpha = roughness * roughness;

        // ssao, bent normal defaults to geometric normal so ibl never samples world-up or zero
        bent_normal          = normal;
        occlusion            = sample_material.a;
        bool is_fully_opaque = sample_albedo.a >= 0.999f;
        if (is_ssao_enabled() && is_fully_opaque)
        {
            float4 ssao_sample = tex_ssao.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0);
            if (is_grass_blade() || is_flower())
            {
                // thin blades already carry analytical root-to-tip thatch ao; full screen-space depth ao turns blades into black noise
                occlusion = min(sample_material.a, lerp(1.0f, ssao_sample.a, 0.20f));
            }
            else
            {
                float3 ssao_bent = ssao_sample.rgb;
                if (!any(isnan(ssao_bent)) && dot(ssao_bent, ssao_bent) > 1e-6f)
                {
                    bent_normal = normalize(ssao_bent);
                }
                occlusion = min(sample_material.a, ssao_sample.a);
            }
        }

        if (!is_fully_opaque)
        {
            occlusion   = 1.0f;
            bent_normal = normal;
        }

        position               = get_position(depth, render_uv_to_screen_uv(uv));
        camera_to_pixel        = position - get_camera_position();
        camera_to_pixel_length = length(camera_to_pixel);
        camera_to_pixel        = normalize(camera_to_pixel);

        float n_dot_v        = saturate(dot(normal, -camera_to_pixel));
        float edge           = 1.0f - n_dot_v;
        float edge5          = edge * edge * edge * edge * edge;
        float pearl_blend    = saturate(pearl_strength * edge5);
        float coat_blend     = saturate(coat_tint_strength * lerp(0.35f, 1.0f, edge5));
        float3 paint_albedo  = lerp(albedo, pearl_color, pearl_blend);
        paint_albedo        *= lerp(float3(1.0f, 1.0f, 1.0f), coat_tint, coat_blend);
        if (!replace_color_with_one)
        {
            albedo = paint_albedo;
        }
        F0                   = lerp(F0, pearl_color, pearl_blend * 0.35f);
        paint_iridescence(saturate(material.iridescence) * (1.0f - decal_coverage), material.iridescence_thickness, clearcoat, n_dot_v, F0, flake_color);
    }
};

// flags bits 16 to 23 hold the 1 based ies atlas tile of a spot, 0 means the analytic cone
uint light_ies_slot(uint flags)
{
    return (flags >> 16u) & 0xFFu;
}

// a tile spans the spot's shadow frustum, u = x / z and v = y / z over tan(angle) in the light's right/up/forward frame
float light_ies_attenuation(uint slot, float3 dir_from_light, float3 forward, float3 right, float angle)
{
    float z = dot(dir_from_light, forward);
    if (z <= 1e-4f)
        return 0.0f;

    float3 up   = cross(forward, right);
    float2 p    = float2(dot(dir_from_light, right), dot(dir_from_light, up)) / (z * tan(angle));
    float  edge = max(abs(p.x), abs(p.y));
    if (edge >= 1.0f)
        return 0.0f;

    uint width, height;
    tex_ies.GetDimensions(width, height);
    float tiles = max(float(height) / float(max(width, 1u)), 1.0f);
    float inset = 0.5f / float(max(width, 1u));
    float2 uv   = clamp(float2(0.5f + 0.5f * p.x, 0.5f - 0.5f * p.y), inset, 1.0f - inset);
    uv.y        = (float(slot - 1u) + uv.y) / tiles;

    // the tile border would otherwise print a hard square where a profile still carries light
    return tex_ies.SampleLevel(samplers[sampler_bilinear_clamp], uv, 0.0f) * lighting_ies_border(edge);
}

// angular emission of a spot, the measured profile when one is attached, otherwise the soft cone
float light_spot_factor(uint flags, float3 dir_from_light, float3 forward, float3 right, float angle)
{
    uint slot = light_ies_slot(flags);
    if (slot != 0u)
        return light_ies_attenuation(slot, dir_from_light, forward, right, angle);

    return lighting_spot_attenuation(dot(dir_from_light, forward), angle);
}

// exposed luminance below which a light's energy cannot be told apart from none, headlights at noon fall under it a few
// tens of meters out while their range runs to hundreds, so anything a light costs per pixel is gated on it
static const float light_contribution_cull = 1e-3f;

bool light_energy_is_visible(float3 radiance)
{
    return luminance(radiometric_to_photometric(radiance)) * get_effective_exposure() > light_contribution_cull;
}

struct Light
{
    // properties
    uint   index;
    uint   flags;
    float3 color;
    float3 position;
    float  intensity;
    float3 to_pixel;
    float3 forward;
    float3 right;
    float3 up;
    float  distance_to_pixel;
    float  angle;
    float  near;
    float  far;
    float  area_width;
    float  area_height;
    float3 radiance;
    float  n_dot_l;
    float  attenuation;
    float  cos_outer;
    float  angle_scale;
 
    bool is_directional()           { return flags & uint(1U << 0); }
    bool is_point()                 { return flags & uint(1U << 1); }
    bool is_spot()                  { return flags & uint(1U << 2); }
    bool is_area()                  { return flags & uint(1U << 6); }
    bool has_shadows()              { return flags & uint(1U << 3); }
    bool has_shadows_screen_space() { return flags & uint(1U << 4); }
    bool is_volumetric()            { return flags & uint(1U << 5); }
    // 0 means inline fallback, 1-4 maps to array slice 0-3
    uint nrd_local_shadow_slot()    { return (flags >> 8u) & 7u; }

    float compute_attenuation_range(const float distance_to_light)
    {
        return lighting_range_window(distance_to_light, far);
    }

    float compute_attenuation_angle()
    {
        uint ies_slot = light_ies_slot(flags);
        if (ies_slot != 0u)
            return light_ies_attenuation(ies_slot, to_pixel, forward, right, angle);

        float cd          = dot(to_pixel, forward);
        float attenuation = saturate((cd - cos_outer) * angle_scale);
        return attenuation * attenuation;
    }

    // Renderer::UpdateLights builds the orthonormal frame once per panel.
    void compute_area_light_basis(out float3 light_right, out float3 light_up)
    {
        light_right = right;
        light_up    = up;
    }

    // finds the closest point on the rectangular area light to the surface position
    float3 compute_closest_point_on_area(const float3 surface_position)
    {
        float3 light_right, light_up;
        compute_area_light_basis(light_right, light_up);
        
        float3 to_surface = surface_position - position;
        
        // project onto light plane and clamp to rectangle bounds
        float half_width  = area_width  * 0.5f;
        float half_height = area_height * 0.5f;
        
        float right_proj = clamp(dot(to_surface, light_right), -half_width, half_width);
        float up_proj    = clamp(dot(to_surface, light_up), -half_height, half_height);
        
        return position + light_right * right_proj + light_up * up_proj;
    }

    // finds the representative point on the area light for specular calculations
    // this is the point that contributes most to the specular highlight based on the reflected view ray
    float3 compute_representative_point_on_area(const float3 surface_position, const float3 surface_normal, const float3 view_direction)
    {
        float3 light_right, light_up;
        compute_area_light_basis(light_right, light_up);
        
        // compute reflection vector
        float3 reflection = reflect(-view_direction, surface_normal);
        
        // find where the reflection ray intersects the light plane
        // plane equation: dot(p - position, forward) = 0
        float3 to_light  = position - surface_position;
        float denom      = dot(reflection, -forward);
        
        float3 representative_point;
        
        if (abs(denom) > 0.0001f)
        {
            // ray intersects the plane
            float t            = dot(to_light, -forward) / denom;
            float3 plane_point = surface_position + reflection * max(t, 0.0f);
            
            // project intersection point onto light rectangle and clamp
            float3 point_on_plane = plane_point - position;
            float half_width      = area_width  * 0.5f;
            float half_height     = area_height * 0.5f;
            
            float right_proj = clamp(dot(point_on_plane, light_right), -half_width, half_width);
            float up_proj    = clamp(dot(point_on_plane, light_up), -half_height, half_height);
            
            representative_point = position + light_right * right_proj + light_up * up_proj;
        }
        else
        {
            // reflection is parallel to light plane, fall back to closest point
            representative_point = compute_closest_point_on_area(surface_position);
        }
        
        return representative_point;
    }

    // Integrate the directions from the rectangle to the receiver. The first
    // moment of its solid angle is half the sum of each spherical edge's
    // angle times its unit rotation axis. Projecting this onto the receiving
    // normal gives the exact diffuse cosine integral for a fully visible panel.
    float compute_attenuation_area(float3 offset, float3 normal, bool front_only)
    {
        float z = dot(offset, forward);
        if (z <= 0.0f)
            return 0.0f;

        float3 u, v;
        compute_area_light_basis(u, v);
        float2 size = float2(area_width, area_height);
        if (front_only)
        {
            // Reject only when all four corners lie below the receiver's horizon.
            // The moment subtracts opposite edges. Keep the full integral
            // when the projected width is tiny or the receiver is grazing.
            float2 projected = abs(float2(dot(normal, u), dot(normal, v)));
            float extent = 0.5f * dot(size, projected);
            float below = dot(normal, offset) - extent;
            float scale = distance_to_pixel + size.x + size.y;
            if (below * z * min(size.x, size.y) > 1e-6f * scale * scale * scale)
                return 0.0f;
        }

        float2 center = float2(dot(offset, u), dot(offset, v));
        float2 outside = max(abs(center) - 0.5f * size, 0.0f);
        float window = compute_attenuation_range(sqrt(dot(outside, outside) + z * z));
        if (window <= 0.0f)
            return 0.0f;

        // In the far field the opposite edges cancel to float precision.
        float d2 = dot(offset, offset);
        if (d2 > 1024.0f * dot(size, size))
            return window * area_width * area_height * z * rsqrt(d2) / d2;

        // Bottom, right, top and left. Work in the emitter frame to avoid
        // subtracting almost parallel world-space directions for thin strips.
        float2 lo = center - 0.5f * size;
        float2 hi = center + 0.5f * size;
        float4 edge = float4(lo.y, hi.x, hi.y, lo.x);
        float4 radius_sq = z * z + edge * edge;
        float4 radius = sqrt(radius_sq);
        float4 y = size.xyxy * radius;
        float4 x = radius_sq + (lo * hi).xyxy;
    #ifdef API_D3D12
        // DXIL (including Metal) expands atan2 into all four quadrants.
        // Positive edge lengths and z > 0 guarantee angles in [0, pi].
        float4 angle = atan(y / select(x == 0.0f, 1.0f, x));
        angle = select(x < 0.0f, angle + PI, angle);
        angle = select(x == 0.0f, PI_HALF, angle);
    #else
        float4 angle = atan2(y, x);
    #endif
        // Apply the common half factor once after normalizing the moment.
        float4 k = angle / radius;
        float3 moment = u * (z * (k.w - k.y)) + v * (z * (k.x - k.z))
                      + forward * dot(k, float4(-lo.y, hi.x, hi.y, -lo.x));
        float projected_area = length(moment);
        if (projected_area > 0.0f)
            to_pixel = moment / projected_area;
        return 0.5f * window * projected_area;
    }

    // karis 2013 area light roughness widening, spreads the specular lobe to match the light's angular extent
    float compute_area_roughness_modification(float roughness_alpha, float distance)
    {
        float area_size   = max(area_width, area_height) * 0.5f;
        float solid_angle = saturate(area_size / (2.0f * max(distance, 0.01f)));
        return saturate(roughness_alpha + solid_angle / (2.0f * roughness_alpha + solid_angle));
    }

    // Volume samples have their own angular integral and no surface normal.
    void Load(uint light_index)
    {
        LightParameters light            = light_parameters[light_index];
        index                            = light_index;
        flags                            = light.flags;
        color                            = light.color.rgb;
        position                         = light.position.xyz;
        intensity                        = light.intensity;
        near                             = 0.01f;
        far                              = light.range;
        angle                            = lighting_spot_half_angle(light.angle);
        area_width                       = light.area_width;
        area_height                      = light.area_height;
        forward                          = (is_point() && !is_area()) ? float3(0.0f, 0.0f, 1.0f) : light.direction.xyz;
        right                            = light.direction_right.xyz;
        up                               = light.area_up;
        cos_outer                        = light.spot_cos_outer;
        angle_scale                      = light.spot_angle_scale;
    }

    void Build(uint light_index, Surface surface, bool front_only = false)
    {
        Load(light_index);
        float3 delta = surface.position - position;
        distance_to_pixel = length(delta);
        to_pixel = is_directional() || distance_to_pixel == 0.0f ? forward : delta / distance_to_pixel;
        attenuation = 1.0f;
        if (is_area())
        {
            attenuation = compute_attenuation_area(delta, surface.normal, front_only);
        }
        else if (!is_directional())
        {
            attenuation = lighting_inverse_square(dot(delta, delta)) * compute_attenuation_range(distance_to_pixel);
            if (is_spot())
                attenuation *= compute_attenuation_angle();
        }

        n_dot_l = saturate(dot(surface.normal, -to_pixel));

        radiance = color * intensity * attenuation * n_dot_l;
    }

    // raw energy at the surface without n_dot_l, scattering needs it too, the inverse square tail reaches far past where it can be seen
    // shading and the shadow rays share this gate, so a ray is never traced for a light the pixel will not be lit by
    bool can_contribute()
    {
        return light_energy_is_visible(color * intensity * attenuation);
    }
};

struct AngularInfo
{
    float3 n;
    float3 l;
    float3 v;
    float3 h;
    float l_dot_h;
    float v_dot_h;
    float n_dot_v;
    float n_dot_h;
    float n_dot_l;

    void Build(Light light, Surface surface)
    {
        // surface.normal, surface.camera_to_pixel and light.to_pixel are already unit length
        n = surface.normal;            // outward direction of surface point
        v = -surface.camera_to_pixel;  // direction from surface point to view
        l = -light.to_pixel;           // direction from surface point to light
        h = normalize(l + v);          // half vector still needs normalization

        n_dot_l = saturate(dot(n, l));
        n_dot_v = saturate(dot(n, v));
        n_dot_h = saturate(dot(n, h));
        l_dot_h = saturate(dot(l, h));
        v_dot_h = saturate(dot(v, h));
    }
};

#endif // SPARTAN_COMMON_STRUCT
