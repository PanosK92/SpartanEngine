/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_BRDF
#define SPARTAN_BRDF

//= INCLUDES =========
#include "common.hlsl"
//====================

/*------------------------------------------------------------------------------
    FRESNEL
------------------------------------------------------------------------------*/

// schlick 1994 - attempt to provide energy conserving f90
float compute_f90(float3 f0) { return saturate(50.0 * dot(f0, 0.33333)); }
float3 get_f90()              { return 1.0; } // for legacy/external use

float3 F_Schlick(float3 f0, float3 f90, float v_dot_h)
{
    return f0 + (f90 - f0) * pow5(1.0 - v_dot_h);
}

float F_Schlick(float f0, float f90, float v_dot_h)
{
    return f0 + (f90 - f0) * pow5(1.0 - v_dot_h);
}

/*------------------------------------------------------------------------------
    DIFFUSE
------------------------------------------------------------------------------*/

// burley 2012 - attempt to provide energy retro-reflection
float3 Diffuse_Burley(float3 diffuse_color, float roughness, float n_dot_v, float n_dot_l, float v_dot_h)
{
    float f90           = 0.5 + 2.0 * v_dot_h * v_dot_h * roughness;
    float light_scatter = F_Schlick(1.0, f90, n_dot_l);
    float view_scatter  = F_Schlick(1.0, f90, n_dot_v);
    return diffuse_color * (light_scatter * view_scatter * INV_PI);
}

float3 BRDF_Diffuse(Surface surface, AngularInfo angular_info)
{
    return Diffuse_Burley(surface.albedo, surface.roughness, angular_info.n_dot_v, angular_info.n_dot_l, angular_info.v_dot_h);
}

/*------------------------------------------------------------------------------
    DISTRIBUTION
------------------------------------------------------------------------------*/

// The sampler and the BRDF must agree on the roughness to alpha mapping.
float D_GGX_Alpha(float roughness)
{
    float gloss = 1.0 - roughness;
    return sqrt(2.0 / (1.0 + exp2(18.0 * gloss)));
}

// walter et al. 2007 - attempt to provide ggx/trowbridge-reitz ndf, takes alpha^2
float D_GGX(float n_dot_h, float a2)
{
    float d = n_dot_h * n_dot_h * (a2 - 1.0) + 1.0;
    return a2 / (PI * d * d + FLT_MIN);
}

// burley 2012 - attempt to provide anisotropic ggx ndf
float D_GGX_Anisotropic(float n_dot_h, float t_dot_h, float b_dot_h, float at, float ab)
{
    float d = (t_dot_h * t_dot_h) / (at * at) + (b_dot_h * b_dot_h) / (ab * ab) + n_dot_h * n_dot_h;
    return INV_PI / (at * ab * d * d + FLT_MIN);
}

// estevez and kulla 2017 - attempt to provide cloth/sheen ndf
float D_Charlie(float roughness, float n_dot_h)
{
    float inv_r = 1.0 / max(roughness, 0.001);
    float sin2h = max(1.0 - n_dot_h * n_dot_h, 0.0078125);
    return (2.0 + inv_r) * pow(sin2h, inv_r * 0.5) / PI2;
}

/*------------------------------------------------------------------------------
    VISIBILITY
------------------------------------------------------------------------------*/

// heitz 2014 - attempt to provide height-correlated smith ggx, takes alpha^2
float V_SmithGGX(float n_dot_v, float n_dot_l, float a2)
{
    float ggxv = n_dot_l * sqrt(n_dot_v * n_dot_v * (1.0 - a2) + a2);
    float ggxl = n_dot_v * sqrt(n_dot_l * n_dot_l * (1.0 - a2) + a2);
    return 0.5 / max(ggxv + ggxl, FLT_MIN);
}

// Sunlight already includes N.L / pi and visibility. Resolve Frostbite
// diffuse and GGX towards the previous vertex before depositing a probe ray.
float3 probe_reflected_sun(float3 normal, float3 albedo, float metallic, float roughness, float3 diffuse,
    float3 light_dir, float3 view_dir, float3 sunlight, float min_alpha)
{
    float nl = saturate(dot(normal, light_dir));
    float nv = saturate(dot(normal, view_dir));
    if (nl <= 0.0f || nv <= 0.0f)
        return 0.0f;

    float3 h = normalize(light_dir + view_dir);
    float nh = saturate(dot(normal, h));
    float vh = saturate(dot(view_dir, h));
    float f90 = roughness * (0.5f + 2.0f * vh * vh);
    float scatter = F_Schlick(1.0f, f90, nl) * F_Schlick(1.0f, f90, nv) * lerp(1.0f, 1.0f / 1.51f, roughness);

    // A lobe narrower than a directional cell aliases into isolated bright probes.
    float alpha = max(D_GGX_Alpha(roughness), min_alpha);
    float a2 = alpha * alpha;
    float3 f = F_Schlick(lerp(0.04f, albedo, metallic), 1.0f, vh);
    float3 specular = f * (PI * D_GGX(nh, a2) * V_SmithGGX(nv, nl, a2));
    return sunlight * (diffuse * scatter + specular);
}

// kelemen 2001 - attempt to provide efficient visibility for clearcoat
float V_Kelemen(float v_dot_h)
{
    return 0.25 / (v_dot_h * v_dot_h + FLT_MIN);
}

// neubelt and pettineo 2013 - attempt to provide cloth visibility
float V_Neubelt(float n_dot_v, float n_dot_l)
{
    return saturate_16(1.0 / (4.0 * (n_dot_l + n_dot_v - n_dot_l * n_dot_v)));
}

/*------------------------------------------------------------------------------
    ENERGY
------------------------------------------------------------------------------*/

// attempt to provide diffuse energy conservation
float3 compute_diffuse_energy(float3 F, float metallic)
{
    return (1.0 - F) * (1.0 - metallic);
}

// fdez-aguera 2019 - attempt to provide multi-scattering energy compensation
float3 compute_multiscatter_energy(float3 f0, float n_dot_v, float roughness)
{
    // approximate directional-hemispherical reflectance
    float dhr         = lerp(1.0 - roughness * 0.7, 1.0, pow5(1.0 - n_dot_v));
    float3 energy_loss = (1.0 - dhr) * (1.0 - f0);
    return 1.0 + f0 * energy_loss / (1.0 - energy_loss + FLT_MIN);
}

// karis 2014 analytic split sum, same as reflections_shade, f90 is baked in as 1 so the bias
// term carries grazing fresnel, the gpu lut was built with compute_f90(0)=0 which wiped that term
float2 reflection_env_brdf(float roughness, float n_dot_v)
{
    const float4 c0 = float4(-1.0f, -0.0275f, -0.572f, 0.022f);
    const float4 c1 = float4(1.0f, 0.0425f, 1.04f, -0.04f);
    float4 r        = roughness * c0 + c1;
    float  a004     = min(r.x * r.x, exp2(-9.28f * n_dot_v)) * r.x + r.y;
    return float2(-1.04f, 1.04f) * a004 + r.zw;
}

// fdez-aguera 2019 from the split sum terms, a + b is the single scatter albedo of a white lobe,
// the energy it loses to microfacet shadowing comes back tinted by f0, rough metals stop going dark
float3 compute_multiscatter_energy_split_sum(float3 f0, float2 env_brdf)
{
    float single_scatter = max(env_brdf.x + env_brdf.y, 0.05f);
    return 1.0 + f0 * (1.0 / single_scatter - 1.0);
}

// The pigment is in contact with resin. Replace only the dielectric part of
// its air-interface F0 so the metal and pearl contributions keep their colour.
float3 coat_substrate_f0(float3 f0, float metallic, float ior)
{
    ior = max(ior, 1.001f);
    float air   = (ior - 1.0f) / (ior + 1.0f);
    float resin = (ior - paint_coat_ior) / (ior + paint_coat_ior);
    return saturate(f0 + (resin * resin - clamp(air * air, 0.015f, 0.08f)) * (1.0f - metallic));
}

float coat_inside_cosine(float cosine)
{
    return sqrt(1.0f - (1.0f - cosine * cosine) / (paint_coat_ior * paint_coat_ior));
}

// The light enters and exits through the same patch of clear coat.
float coat_transmission(float clearcoat, float n_dot_v, float n_dot_l)
{
    float through = (1.0f - F_Schlick(0.04f, 1.0f, n_dot_v)) * (1.0f - F_Schlick(0.04f, 1.0f, n_dot_l));
    return lerp(1.0f, through, clearcoat);
}

float3 base_fresnel(float3 f0, float metallic, float ior, float coat, float v_dot_h)
{
    float3 exposed = F_Schlick(f0, compute_f90(f0), v_dot_h);
    if (coat <= 0.0f)
        return exposed;

    float3 inside = coat_substrate_f0(f0, metallic, ior);
    return lerp(exposed, F_Schlick(inside, compute_f90(inside), coat_inside_cosine(v_dot_h)), coat);
}

// Share the reflected energy between sky lighting, traced reflections and
// surfaces seen in reflections. The split-sum fit expects perceptual roughness.
float coat_environment(float3 f0, float metallic, float ior, float roughness, float n_dot_v,
                       float coat, float coat_alpha, inout float3 base_energy)
{
    float3 inside_f0   = coat_substrate_f0(f0, metallic, ior);
    float2 inside_brdf = reflection_env_brdf(roughness, coat_inside_cosine(n_dot_v));
    float3 inside      = saturate(inside_f0 * inside_brdf.x + inside_brdf.y * compute_f90(inside_f0));
    inside            *= compute_multiscatter_energy_split_sum(inside_f0, inside_brdf);
    float2 coat_brdf   = reflection_env_brdf(sqrt(saturate(coat_alpha)), n_dot_v);
    float  coat_f      = saturate(0.04f * coat_brdf.x + coat_brdf.y);
    base_energy        = lerp(base_energy, inside * (1.0f - coat_f) * (1.0f - coat_f), coat);
    return coat * coat_f;
}

float3 coat_diffuse_energy(float3 energy, float3 f0, float metallic, float ior, float coat, float n_dot_v)
{
    // Mean incident cosine under diffuse irradiance is 2/3.
    float3 inside = compute_diffuse_energy(coat_substrate_f0(f0, metallic, ior), metallic);
    return lerp(energy, inside * coat_transmission(1.0f, n_dot_v, 2.0f / 3.0f), coat);
}

/*------------------------------------------------------------------------------
    SPECULAR - ISOTROPIC
------------------------------------------------------------------------------*/

float3 BRDF_Specular_Isotropic(inout Surface surface, AngularInfo angular_info)
{
    // roughness
    float a  = D_GGX_Alpha(surface.roughness);
    float a2 = a * a;
    
    // specular
    float  D   = D_GGX(angular_info.n_dot_h, a2);
    float  V   = V_SmithGGX(angular_info.n_dot_v, angular_info.n_dot_l, a2);
    float3 F   = base_fresnel(surface.F0, surface.metallic, surface.ior, surface.clearcoat, angular_info.v_dot_h);
    float3 Fr  = D * V * F;
    
    // energy
    Fr                     *= compute_multiscatter_energy(surface.F0, angular_info.n_dot_v, surface.roughness);
    surface.diffuse_energy *= compute_diffuse_energy(F, surface.metallic);
    
    return Fr;
}

/*------------------------------------------------------------------------------
    SPECULAR - DUAL-LOBE SKIN (Unreal Engine 5 DualSpecularGGX)
------------------------------------------------------------------------------*/

// Human skin exhibits two specular micro-lobes sharing one lipid Fresnel (F0 ~= 0.028) plus microscopic
// translucent vellus ("peach fuzz") hairs that catch grazing rim light along cheekbones, jaw, and ears:
// Evaluate masking separately for the broad epidermal and narrower oil lobes.
// A roughness floor on the oil lobe keeps individual pores from flashing under a rim light.
float3 BRDF_Specular_DualLobe_Skin(inout Surface surface, AngularInfo angular_info, float material_roughness)
{
    // glTF perceptual roughness maps to GGX slope width via r squared.
    // Preserve the emitter variance in both lobes, including the narrower
    // lipid layer. Scaling the combined width would shrink the light too.
    float base_alpha = material_roughness * material_roughness;
    float emitter_variance = max(0.0f, surface.roughness_alpha * surface.roughness_alpha - base_alpha * base_alpha);
    float oil_alpha = max(0.065f, base_alpha * 0.26f);
    float a02 = max(0.0081f, surface.roughness_alpha * surface.roughness_alpha);
    float a12 = saturate(oil_alpha * oil_alpha + emitter_variance);
    float lobe_mix = lerp(0.32f, 0.10f, smoothstep(0.45f, 0.86f, material_roughness));
    const float broad = D_GGX(angular_info.n_dot_h, a02) * V_SmithGGX(angular_info.n_dot_v, angular_info.n_dot_l, a02);
    const float oil   = D_GGX(angular_info.n_dot_h, a12) * V_SmithGGX(angular_info.n_dot_v, angular_info.n_dot_l, a12);
    const float3 F  = F_Schlick(surface.F0, compute_f90(surface.F0), angular_info.v_dot_h);
    float3       Fr = lerp(broad, oil, lobe_mix) * F;

    Fr                     *= compute_multiscatter_energy(surface.F0, angular_info.n_dot_v, surface.roughness);
    surface.diffuse_energy *= compute_diffuse_energy(F, surface.metallic);

    // Translucent vellus peach-fuzz grazing rim sheen (strongest on cheeks, jaw, ears under rim/key wrap)
    const float vellus_edge = pow(1.0f - saturate(angular_info.n_dot_v), 3.6f);
    const float vellus_wrap = saturate(angular_info.n_dot_l * 1.15f + 0.25f);
    Fr += float3(1.0f, 0.91f, 0.83f) * (vellus_edge * vellus_wrap * 0.024f);

    return Fr;
}

/*------------------------------------------------------------------------------
    RETROREFLECTION
------------------------------------------------------------------------------*/

// Fraction of the 0.2 degree value left at a wider angle between the light and the eye. One curve follows
// the EN 12899-1 tables, 250 / 180 / 5 at 0.2 / 0.33 / 2 degrees, so a headlamp under the driver lights the sign
// far more than one seen from a camera high above the car.
float retro_observation(float3 l, float3 v)
{
    if (dot(l, v) <= 0.0f)
        return 0.0f;

    float degrees_apart = asin(saturate(length(cross(l, v)))) * 57.29578f;
    float x             = degrees_apart / 0.37f;
    return 1.38f / (1.0f + x * x) * exp(-degrees_apart / 3.0f);
}

// Prismatic sheeting and lenses. The coefficient is luminous intensity per lux on a plane facing the light and
// per square metre, so the luminance needs the light without its cosine. Multiply by the light and the colour.
float retro_sheeting(float coefficient, float3 n, float3 l, float3 v)
{
    float entrance = saturate(dot(n, l));
    float exitance = saturate(dot(n, v));
    if (entrance <= 0.0f || exitance <= 0.0f)
        return 0.0f;

    // 1 / 0.6 / 0.4 at 5 / 30 / 40 degrees of entrance
    return coefficient * retro_observation(l, v) * pow(entrance, 3.5f) / max(exitance, 0.2f);
}

// The light crosses the coloured film on the way in and out, which deepens the colour. Black ink is opaque and returns nothing.
float3 retro_film(float3 albedo)
{
    float strongest = max(max(albedo.r, albedo.g), albedo.b);
    return albedo * sqrt(albedo / max(strongest, 0.001f)) * smoothstep(0.04f, 0.12f, strongest);
}

// Glass beads in road paint, EN 1436. Beads work at grazing light where a flat sheet does not, and they
// drown under a film of water, which leaves the raised studs to mark the lane in the rain.
float retro_road_paint(float3 albedo, float roughness, float3 l, float3 v)
{
    const float luminance_dry = 0.20f; // cd/m2/lx at 30 m
    float paint = smoothstep(0.20f, 0.42f, luminance(albedo));
    float dry   = smoothstep(0.22f, 0.42f, roughness);
    if (paint * dry <= 0.0f || dot(l, v) <= 0.0f)
        return 0.0f;

    float degrees_apart = asin(saturate(length(cross(l, v)))) * 57.29578f;
    float x             = degrees_apart / 2.0f;
    return luminance_dry * paint * dry * 1.28f / (1.0f + x * x);
}

/*------------------------------------------------------------------------------
    EYE - CONCAVE REFRACTIVE IRIS CAUSTIC
------------------------------------------------------------------------------*/

float BRDF_Eye_Iris_Caustic(Surface surface, AngularInfo angular_info)
{
    bool iris;
    float3 radial = gbuffer_unpack_tangent(surface.normal, surface.iris_radial_packed, iris);
    if (!iris)
        return 1.0f;

    // The incoming radiance already includes the convex surface cosine.
    // Replace it with the cupped iris response, bounding grazing amplification.
    float3 through_cornea = -refract(-angular_info.l, surface.normal, 1.0f / 1.336f);
    float3 iris_normal = normalize(surface.normal - 0.95f * radial);
    float incidence = saturate(dot(iris_normal, through_cornea));
    return lerp(1.0f, min(2.8f, 1.38f * incidence / max(angular_info.n_dot_l, 0.22f)), 0.85f);
}

/*------------------------------------------------------------------------------
    SPECULAR - ANISOTROPIC
------------------------------------------------------------------------------*/

float3 BRDF_Specular_Anisotropic(inout Surface surface, AngularInfo angular_info)
{
    // tangent frame, find_best_axis_vectors yields orthonormal axes and the cross of unit
    // vectors stays unit, so the trailing normalizes are redundant
    float3 t, b;
    find_best_axis_vectors(surface.normal, t, b);
    float3x3 TBN   = float3x3(t, b, surface.normal);
    float rotation = max(surface.anisotropic_rotation * PI2, FLT_MIN);
    float cos_r, sin_r;
    sincos(rotation, sin_r, cos_r);
    t = mul(float3(cos_r, sin_r, 0.0), TBN);
    b = cross(surface.normal, t);
    
    // roughness
    float a      = D_GGX_Alpha(surface.roughness);
    float aspect = sqrt(1.0 - surface.anisotropic * 0.9);
    float at     = a / aspect;
    float ab     = a * aspect;
    float at2    = at * at;
    float ab2    = ab * ab;
    
    // dot products
    float t_dot_v = dot(t, angular_info.v);
    float b_dot_v = dot(b, angular_info.v);
    float t_dot_l = dot(t, angular_info.l);
    float b_dot_l = dot(b, angular_info.l);
    float t_dot_h = dot(t, angular_info.h);
    float b_dot_h = dot(b, angular_info.h);
    
    // specular
    float  D     = D_GGX_Anisotropic(angular_info.n_dot_h, t_dot_h, b_dot_h, at, ab);
    float  ggxv  = angular_info.n_dot_l * sqrt(at2 * t_dot_v * t_dot_v + ab2 * b_dot_v * b_dot_v + angular_info.n_dot_v * angular_info.n_dot_v);
    float  ggxl  = angular_info.n_dot_v * sqrt(at2 * t_dot_l * t_dot_l + ab2 * b_dot_l * b_dot_l + angular_info.n_dot_l * angular_info.n_dot_l);
    float  V     = 0.5 / max(ggxv + ggxl, FLT_MIN);
    float3 F     = base_fresnel(surface.F0, surface.metallic, surface.ior, surface.clearcoat, angular_info.v_dot_h);
    float3 Fr    = D * V * F;
    
    // energy
    Fr                     *= compute_multiscatter_energy(surface.F0, angular_info.n_dot_v, surface.roughness);
    surface.diffuse_energy *= compute_diffuse_energy(F, surface.metallic);
    
    return Fr;
}

/*------------------------------------------------------------------------------
    SPECULAR - CLEARCOAT
------------------------------------------------------------------------------*/

float3 BRDF_Specular_Clearcoat(inout Surface surface, AngularInfo angular_info)
{
    // The authored clearcoat roughness is already a GGX slope width.
    float a2 = max(surface.clearcoat_roughness * surface.clearcoat_roughness, 1e-6f);

    // specular - fixed ior 1.5 gives f0 = 0.04
    float  D  = D_GGX(angular_info.n_dot_h, a2);
    float  V  = V_SmithGGX(angular_info.n_dot_v, angular_info.n_dot_l, a2);
    float  F  = F_Schlick(0.04, 1.0, angular_info.v_dot_h) * surface.clearcoat;
    float3 Fr = D * V * F;
    Fr *= lerp(float3(1.0f, 1.0f, 1.0f), surface.coat_tint, saturate(surface.coat_tint_strength));
    
    // energy - attenuate base layer
    surface.diffuse_energy *= coat_transmission(surface.clearcoat, angular_info.n_dot_v, angular_info.n_dot_l);
    
    return Fr;
}

/*------------------------------------------------------------------------------
    SPECULAR - METALLIC FLAKES
------------------------------------------------------------------------------*/

// aluminium platelets suspended in the base coat, each one a small tilted mirror, light and view
// refract into the coat first which pulls them towards the normal, so the glints spread wider
// around the coat highlight than the platelet tilt alone would, the way real metallic paint does
float3 BRDF_Specular_Flakes(inout Surface surface, AngularInfo angular_info, Light light)
{
    float3 n = surface.normal;
    if (dot(angular_info.v, n) <= 1e-4f || angular_info.n_dot_l <= 1e-4f)
        return 0.0f;

    const float eta = 1.0f / paint_coat_ior;
    float3 l_coat   = -refract(-angular_info.l, n, eta);
    float3 v_coat   = -refract(-angular_info.v, n, eta);
    float3 h_coat   = normalize(l_coat + v_coat);

    float3 flake_normal;
    float  flake_alpha;
    paint_flake_lobe(surface.flake_code, n, flake_normal, flake_alpha);

    // an area light mirrored in a platelet is as wide as the light
    if (light.is_area())
    {
        flake_alpha = light.compute_area_roughness_modification(flake_alpha, light.distance_to_pixel);
    }

    float  D  = D_GGX(saturate(dot(flake_normal, h_coat)), flake_alpha * flake_alpha);
    float  V  = V_Kelemen(saturate(dot(l_coat, h_coat)));
    float3 F  = F_Schlick(surface.flake_color, 1.0f, saturate(dot(v_coat, h_coat)));
    float3 Fr = D * V * F * surface.flake_weight * coat_transmission(surface.clearcoat, angular_info.n_dot_v, angular_info.n_dot_l);

    // the pigment is only seen between the platelets
    surface.diffuse_energy *= 1.0f - surface.flake_weight * 0.6f;

    return Fr;
}

/*------------------------------------------------------------------------------
    SPECULAR - SHEEN
------------------------------------------------------------------------------*/

float3 BRDF_Specular_Sheen(inout Surface surface, AngularInfo angular_info)
{
    // an explicit sheen color is the gltf sheen layer with its own roughness and no fresnel,
    // otherwise the sheen is derived from the base color and needs a minimum roughness to read as cloth
    bool   explicit_color  = any(surface.sheen_color > 0.0);
    float  sheen_roughness = explicit_color ? max(surface.sheen_roughness, 0.07) : max(surface.roughness, 0.3);
    float3 sheen_color     = explicit_color ? surface.sheen_color : surface.albedo * surface.sheen;
    
    // specular
    float  D    = D_Charlie(sheen_roughness, angular_info.n_dot_h);
    float  V    = V_Neubelt(angular_info.n_dot_v, angular_info.n_dot_l);
    float  edge = pow5(1.0 - angular_info.n_dot_v);
    float3 F    = explicit_color ? sheen_color : lerp(sheen_color * 0.2, sheen_color, edge);
    float3 Fr   = D * V * F;
    
    // energy - sheen absorbs some diffuse
    float sheen_weight      = explicit_color ? max(max(sheen_color.r, sheen_color.g), sheen_color.b) : surface.sheen;
    surface.diffuse_energy *= 1.0 - sheen_weight * 0.5;
    
    return Fr;
}

/*------------------------------------------------------------------------------
    HAIR - ENERGY-CONSERVING MARSCHNER / KARIS 2016 + ZINKE DUAL SCATTERING
------------------------------------------------------------------------------*/

// Physically energy-conserving cylindrical keratin fiber BSDF (Marschner 2003 / Karis 2016 / Zinke 2008):
// - R:   dielectric cuticle reflection (IOR = 1.55 -> F0 = 0.0465), shifted toward root
// - TT:  melanin-absorbed forward transmission (1 - F)^2 * T, narrow azimuthal forward peak
// - TRT: internal reflection (1 - F)^2 * F * T^2, shifted toward tip (strictly energy-bounded!)
// - MS:  Zinke dual-scattering cylindrical multiple scattering, strictly bounded by remaining (1 - F) budget
void BRDF_Hair(Surface surface, AngularInfo angular_info, float3 hair_albedo, out float3 out_diffuse, out float3 out_specular)
{
    float3 n = surface.normal;
    float3 v = angular_info.v;
    float3 l = angular_info.l;

    // Use true 3D per-strand root-to-tip tangent when packed by strand hair grooms; fall back to scalp flow for cards/brows/lashes
    bool   has_strand_tangent = false;
    float3 t                  = gbuffer_unpack_tangent(n, surface.hair_tangent_packed, has_strand_tangent);
    if (!has_strand_tangent)
    {
        float3 ref_a    = normalize(float3(0.0f, -1.0f, -0.15f));
        float3 ref_b    = float3(0.0f, 0.0f, 1.0f);
        float  pole     = smoothstep(0.85f, 0.98f, abs(dot(n, ref_a)));
        float3 flow_ref = normalize(lerp(ref_a, ref_b, pole));
        t               = normalize(flow_ref - n * dot(flow_ref, n));
    }

    const float sin_theta_l = clamp(dot(t, l), -0.999f, 0.999f);
    const float sin_theta_v = clamp(dot(t, v), -0.999f, 0.999f);
    const float theta_l     = asin(sin_theta_l);
    const float theta_v     = asin(sin_theta_v);
    const float cos_theta_l = sqrt(saturate(1.0f - sin_theta_l * sin_theta_l));
    const float theta_h     = 0.5f * (theta_l + theta_v);
    const float theta_d     = 0.5f * abs(theta_v - theta_l);
    const float cos_theta_d = max(cos(theta_d), 0.15f);

    // Azimuthal cosine between view and light projected onto the fiber cross-section
    const float3 l_perp   = l - t * sin_theta_l;
    const float3 v_perp   = v - t * sin_theta_v;
    const float  perp_len = sqrt(max(dot(l_perp, l_perp) * dot(v_perp, v_perp), 1e-6f));
    const float  cos_phi  = clamp(dot(l_perp, v_perp) / perp_len, -1.0f, 1.0f);
    const float  cos_half_phi = sqrt(saturate(0.5f + 0.5f * cos_phi));

    // Perceptual roughness -> normalized longitudinal widths (Karis 2016)
    const float rough    = clamp(surface.roughness, 0.32f, 0.88f);
    const float beta_r   = max(rough * rough, 0.105f);
    const float beta_tt  = max(beta_r * 0.55f, 0.072f);
    const float beta_trt = min(beta_r * 2.0f, 0.74f);

    // Cuticle tilt (~2.5 deg = 0.044 rad): with root-to-tip tangent t, +shift shifts R toward root, -shift shifts TT/TRT toward tip.
    // Note the 0.5 Jacobian factor (d(theta_l) = 2 d(theta_h)) so M_p integrates strictly to 1 over incident elevation!
    const float shift = 0.044f;
    const float m_r   = 0.5f * exp(-0.5f * pow(theta_h + shift, 2.0f) / (beta_r * beta_r))       / (sqrt(PI2) * beta_r);
    const float m_tt  = 0.5f * exp(-0.5f * pow(theta_h - 0.5f * shift, 2.0f) / (beta_tt * beta_tt)) / (sqrt(PI2) * beta_tt);
    const float m_trt = 0.5f * exp(-0.5f * pow(theta_h - 1.5f * shift, 2.0f) / (beta_trt * beta_trt)) / (sqrt(PI2) * beta_trt);

    // Physical dielectric keratin Fresnel (IOR = 1.55 -> F0 = 0.0465) with restrained grazing cap (0.36) so rim lights never turn hair chrome/white,
    // and physical Beer-Lambert melanin absorption (exponent ~0.95 keeps warm brown depth without turning dark brows orange)
    const float  f_r    = F_Schlick(0.0465f, 0.36f, saturate(cos_theta_d * cos_half_phi));
    const float  one_mf = 1.0f - f_r;
    const float3 base_c = clamp(hair_albedo, 0.004f, 0.92f);
    const float3 trans  = pow(base_c, 0.95f / max(cos_theta_d, 0.38f));

    // Strictly energy-conserving Marschner lobe attenuations: A_R + A_TT + A_TRT <= 1 for every albedo!
    const float3 a_r   = float3(f_r, f_r, f_r);
    const float3 a_tt  = (one_mf * one_mf) * trans;
    const float3 a_trt = (one_mf * one_mf * f_r) * (trans * trans);

    // Normalized azimuthal distributions (each integrates <= 1 over [-pi, pi])
    const float n_r   = 0.25f * cos_half_phi;
    const float n_tt  = exp(-3.65f * cos_phi - 3.98f);
    const float n_trt = lerp(0.5f * INV_PI, 0.25f * cos_half_phi, 0.45f);

    // Zinke dual-scattering cylindrical energy budget:
    // - Single scattering (R, TRT) obeys macro front-facing illumination with clean shadow-terminator falloff
    // - TT only appears on true backlit silhouette rims proportional to real melanin transmission
    const float ndotl       = dot(n, l);
    const float ndotv       = saturate(dot(n, v));
    // Projected area is already in cos_theta_l for cylindrical fibers.
    // Use the scalp normal for visibility only, retaining the grazing highlight.
    const float macro_front = has_strand_tangent
        ? smoothstep(-0.30f, 0.26f, ndotl)
        : smoothstep(-0.04f, 0.22f, ndotl) * saturate(ndotl + 0.04f);
    const float volume_vis  = lerp(0.24f, 1.0f, saturate(surface.occlusion));
    const float card_scale  = has_strand_tangent ? 1.0f : 0.70f;
    const float inv_cos2_d  = 1.0f / max(cos_theta_d * cos_theta_d, 0.36f);
    const float cyl_irrad   = cos_theta_l * min(inv_cos2_d, 1.35f) * volume_vis * card_scale;

    const float3 lobe_r   = (m_r   * n_r   * a_r)   * (macro_front * cyl_irrad * (has_strand_tangent ? 1.0f : 0.58f));
    const float3 lobe_trt = (m_trt * n_trt * a_trt) * (macro_front * cyl_irrad * 0.90f);
    // Camera-facing ribbons have high N.V even at the silhouette. Optical
    // depth distinguishes the exposed strands that can transmit backlight.
    const float  exposed  = has_strand_tangent ? 0.25f * pow(saturate(surface.occlusion), 3.0f) : 0.0f;
    const float  rim_graz = lerp(exposed, 1.0f, pow(1.0f - ndotv, 2.2f));
    const float  back_rim = smoothstep(-0.25f, 0.35f, -ndotl) * rim_graz * pow(saturate(dot(-v, l)), 3.0f);
    const float3 lobe_tt  = (m_tt  * n_tt  * a_tt)  * (back_rim * cos_theta_l * min(inv_cos2_d, 1.35f) * card_scale * 0.42f);

    // Zinke / UE5 MetaHuman dual-scattering multiple scattering (demodulated: light_composition multiplies out_diffuse by hair_albedo once).
    // Smooth cylindrical wrap keeps curved temple & side hair rich warm brown instead of crushing to black near grazing angles.
    const float ndotl_wrap = saturate((ndotl + 0.24f) / 1.24f);
    const float ms_energy  = one_mf * lerp(0.36f, 0.94f, volume_vis) * ndotl_wrap * lerp(0.72f, 1.0f, cos_theta_l);

    out_diffuse  = float3(ms_energy, ms_energy, ms_energy) * INV_PI;
    out_specular = lobe_r + lobe_trt + lobe_tt;
}

/*------------------------------------------------------------------------------
    SPECULAR OCCLUSION
------------------------------------------------------------------------------*/

float3 get_dominant_specular_direction(float3 normal, float3 view_dir, float roughness)
{
    // frostbite/epic dominant direction - biases toward normal as roughness increases
    // this better represents where most specular energy comes from for rough surfaces
    float3 reflection = reflect(-view_dir, normal);
    float smoothness  = 1.0f - roughness;
    float factor      = smoothness * (sqrt(smoothness) + roughness);
    return normalize(lerp(normal, reflection, factor));
}

// solid angle shared by two spherical caps over 2pi, oat and sander 2007 with the jimenez 2016 smoothstep fit
float spherical_caps_intersection(float cos_cap1, float cos_cap2, float cos_distance)
{
    float r1 = fast_acos(cos_cap1);
    float r2 = fast_acos(cos_cap2);
    float d  = fast_acos(cos_distance);

    if (min(r1, r2) <= max(r1, r2) - d)
        return 1.0f - max(cos_cap1, cos_cap2);

    if (r1 + r2 <= d)
        return 0.0f;

    float delta = abs(r1 - r2);
    float x     = 1.0f - saturate((d - delta) / max(r1 + r2 - delta, 1e-4f));
    return x * x * (3.0f - 2.0f * x) * (1.0f - max(cos_cap1, cos_cap2));
}

// jimenez 2016 gtso, the fraction of the reflection lobe cone that falls inside the bent normal visibility cone
float specular_occlusion_cones(float3 bent_normal, float visibility, float3 reflection, float roughness_alpha)
{
    float cos_visibility = sqrt(saturate(1.0f - visibility));
    float cos_specular   = exp2(-3.321928f * roughness_alpha * roughness_alpha);
    float cos_distance   = dot(bent_normal, reflection);
    return saturate(spherical_caps_intersection(cos_visibility, cos_specular, cos_distance) / max(1.0f - cos_specular, 1e-4f));
}

// a near mirror lobe is thinner than the visibility cone is accurate, the cone test turns binary
// and aliases there, so it hands over to lagarde 2014 which only needs the ao
float specular_occlusion_bent(float3 bent_normal, float visibility, float3 reflection, float n_dot_v, float roughness, float roughness_alpha)
{
    float specular_occlusion_cone = specular_occlusion_cones(bent_normal, visibility, reflection, roughness_alpha);
    float specular_occlusion_ao   = saturate(pow(n_dot_v + visibility, exp2(-16.0f * roughness - 1.0f)) - 1.0f + visibility);
    return lerp(specular_occlusion_ao, specular_occlusion_cone, smoothstep(0.01f, 0.09f, roughness_alpha));
}

#endif
