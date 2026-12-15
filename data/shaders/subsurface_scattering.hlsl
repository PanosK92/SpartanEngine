#ifndef SPARTAN_SUBSURFACE_SCATTERING
#define SPARTAN_SUBSURFACE_SCATTERING

// A local diffuse approximation, not a volumetric thickness simulation. The wrap
// integrates to one over incident directions: the (1 + wrap)^2 denominator keeps
// broadening the lobe from manufacturing light. The caller blends this with the
// ordinary diffuse lobe using the material's scattering fraction.
float subsurface_wrapped_diffuse(float n_dot_l)
{
    const float wrap = 0.35f;
    return max(n_dot_l + wrap, 0.0f) / ((1.0f + wrap) * (1.0f + wrap) * 3.14159265359f);
}

float subsurface_diffuse_response(float n_dot_l)
{
    return subsurface_wrapped_diffuse(n_dot_l);
}

// Burley 2015 normalized diffusion, the fit to brute force scattering that skin, wax and marble
// use. d is the shape distance per channel in meters, the mean distance light travels is 2.5 d.
// This is the radial profile times r, the 1 / r of the area measure cancels against the sampling.
float3 subsurface_burley_profile(float r, float3 d)
{
    float3 s      = 1.0f / max(d, 1e-7f);
    float3 exp_13 = exp(-r * s / 3.0f);
    return s * (exp_13 + exp_13 * exp_13 * exp_13) / (8.0f * 3.14159265359f);
}

// fraction of the light entering at a point that leaves within r of it
float3 subsurface_burley_cdf(float r, float3 d)
{
    float3 exp_13 = exp(-r / (3.0f * max(d, 1e-7f)));
    return 1.0f - 0.25f * exp_13 * exp_13 * exp_13 - 0.75f * exp_13;
}

// analytic inverse of the cdf above (golubev 2018), u in [0, 1) maps to a radius, rcp_pdf is one
// over the density of that radius in the same r weighted form as subsurface_burley_profile
void subsurface_burley_sample(float u, float d, out float r, out float rcp_pdf)
{
    u = 1.0f - u;

    float g = 1.0f + (4.0f * u) * (2.0f * u + sqrt(1.0f + (4.0f * u) * u));
    float n = pow(g, -1.0f / 3.0f);
    float p = (g * n) * n;
    float c = 1.0f + p + n;
    float x = 3.0f * log(c / (4.0f * u));

    // exp(-x / 3) is 4u / c, so the sum of both exponentials needs no further exp
    float rcp_exp = (c * c * c) / ((4.0f * u) * (c * c + (4.0f * u) * (4.0f * u)));

    r       = x * d;
    rcp_pdf = (8.0f * 3.14159265359f * d) * rcp_exp;
}

// the same profile integrated through a slab, how much light arriving on the far side of a
// solid t meters thick comes out of this one
float3 subsurface_burley_transmittance(float t, float3 d)
{
    float3 exp_13 = exp(-t / (3.0f * max(d, 1e-7f)));
    return 0.25f * (exp_13 * exp_13 * exp_13 + 3.0f * exp_13);
}

// A leaf has no second mesh face to intersect. Snell's law gives the path through its
// thickness, then the same Burley profile as solid transmission gives the surviving light.
// Composition multiplies diffuse light by albedo A, so reserve at most (1-A)/A for the
// opposite hemisphere. This also bounds bright flowers and the indirect lighting path.
float3 foliage_transmittance(float3 albedo, float3 radius, float thickness, float ior, float cosine)
{
    float3 budget = saturate((1.0f - albedo) / max(albedo, 1e-4f));
    if (!is_subsurface_diffusion_enabled() || !any(radius > 0.0f))
        return min(budget, 0.5f);

    float eta = rcp(max(ior, 1.001f));
    float path = thickness * rsqrt(1.0f - eta * eta * (1.0f - cosine * cosine));
    return min(budget, subsurface_burley_transmittance(path, radius));
}

// Preserve 68% of GTAO/contact shadows in grass thatch so roots stay grounded without turning grey-black.
float grass_canopy_visibility(float visibility)
{
    return lerp(1.0f, visibility, 0.68f);
}

// Preserve 78-100% of crown cavity & GTAO occlusion so tree interiors hold deep sculpted volumetric shadow pockets.
float foliage_canopy_visibility(float visibility, float scattering)
{
    return lerp(visibility, lerp(1.0f, visibility, 0.78f), saturate(scattering));
}
#endif
