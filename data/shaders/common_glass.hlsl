/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_GLASS
#define SPARTAN_COMMON_GLASS

struct GlassResponse
{
    float3 reflection;
    float3 transmission;
    float optical_path;
};

// Incoherent parallel pane. Each round trip through the dye contributes
// (F * tint)^2. The first internal reflection crosses the dye twice.
void glass_pane_response(float f, float3 tint, out float3 reflection, out float3 transmission)
{
    float3 bounce = f * tint;
    transmission  = (1.0f - f) * (1.0f - f) * tint / max(1.0f - bounce * bounce, 1e-7f);
    reflection    = f + transmission * bounce;
}

// Unpolarised light entering glass from air. Average the two polarisations
// after summing their internal reflections, especially important near Brewster's angle.
GlassResponse glass_response(float cosine, float ior, float3 color, float absorption, float thickness, bool thin_walled)
{
    float eta   = rcp(max(ior, 1.0001f));
    float cos_i = saturate(cosine);
    float cos_t = sqrt(max(1.0f - eta * eta * (1.0f - cos_i * cos_i), 1e-8f));
    float rs    = (eta * cos_i - cos_t) / (eta * cos_i + cos_t);
    float rp    = (cos_i - eta * cos_t) / (cos_i + eta * cos_t);

    GlassResponse result;
    result.optical_path = max(thickness, 0.0f) / cos_t;
    // Spartan authors absorption over 2 cm. The path follows the refracted ray.
    float exponent = max(absorption, 0.0f) * result.optical_path * 50.0f;
    float3 tint = exponent > 0.0f ? pow(saturate(color), exponent) : 1.0f;
    if (thin_walled)
    {
        float3 rs_total, ts_total, rp_total, tp_total;
        glass_pane_response(rs * rs, tint, rs_total, ts_total);
        glass_pane_response(rp * rp, tint, rp_total, tp_total);
        result.reflection   = 0.5f * (rs_total + rp_total);
        result.transmission = 0.5f * (ts_total + tp_total);
    }
    else
    {
        // A resolved volume has a separate surface at its exit.
        result.reflection   = 0.5f * (rs * rs + rp * rp);
        result.transmission = (1.0f - result.reflection) * tint;
    }
    return result;
}

#endif
