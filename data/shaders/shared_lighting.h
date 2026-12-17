// Scene RGB is linear Rec.709 photometric light divided by 683 for storage.
// This is a consistent RGB scale, not a spectral conversion to electrical watts.
#ifndef SPARTAN_SHARED_LIGHTING
#define SPARTAN_SHARED_LIGHTING

#ifdef __cplusplus
#include <algorithm>
#include <cmath>
namespace spartan::lighting
{
using std::clamp;
using std::cos;
using std::exp2;
using std::log2;
using std::max;
#define LIGHTING_INLINE inline
#else
#define LIGHTING_INLINE
#endif

static const float lighting_luminous_efficacy = 683.0f;
static const float lighting_emissive_nits_from_albedo = 100000.0f;
static const float lighting_emissive_nits_texture = 10000.0f;

// Reflected light meter calibration K = 12.5 at ISO 100. A uniform 128 cd/m²
// field meters at EV100 10, equivalent to f/4, 1/64 s, ISO 100.
LIGHTING_INLINE float lighting_meter_ev100(float luminance_nits)
{
    return log2(luminance_nits * (100.0f / 12.5f));
}

// Saturation-based exposure with lens attenuation q = 0.65 (78 / (100 * q) = 1.2).
// Multiply scene luminance in cd/m² by this scale before the display transform.
LIGHTING_INLINE float lighting_exposure_from_ev100(float ev100)
{
    return 1.0f / (1.2f * exp2(ev100));
}

LIGHTING_INLINE float lighting_spot_half_angle(float angle)
{
    // Keep the cone nonzero and its shadow projection below a 180 degree FOV.
    return clamp(angle, 0.01f, 1.57079632679f - 0.001f);
}

LIGHTING_INLINE float lighting_spot_solid_angle(float angle)
{
    angle = lighting_spot_half_angle(angle);
    float cos_outer = cos(angle);
    float cos_inner = cos(angle * 0.9f);
    // Integral of the shader's squared linear falloff in cos(theta): the
    // inner cone has weight one, and the penumbra has average weight 1/3.
    return 6.28318530718f * ((1.0f - cos_inner) + (cos_inner - cos_outer) / 3.0f);
}

LIGHTING_INLINE float lighting_spot_attenuation(float cos_theta, float angle)
{
    angle = lighting_spot_half_angle(angle);
    float cos_outer = cos(angle);
    float cos_inner = cos(angle * 0.9f);
    float falloff = clamp((cos_theta - cos_outer) / max(cos_inner - cos_outer, 0.000001f), 0.0f, 1.0f);
    return falloff * falloff;
}

// Include the atlas border fade in the flux integral, even for a wide beam.
LIGHTING_INLINE float lighting_ies_border(float edge)
{
    return clamp((1.0f - edge) * 50.0f, 0.0f, 1.0f);
}

// Point and spot intensities are per steradian. Resolve the point singularity
// inside one centimetre only, preserving the inverse-square law outside it.
LIGHTING_INLINE float lighting_inverse_square(float distance_sq)
{
    return 1.0f / max(distance_sq, 0.0001f);
}

LIGHTING_INLINE float lighting_range_window(float distance_to_light, float range)
{
    if (range <= 0.0f)
        return 0.0f;

    float ratio = distance_to_light / range;
    float ratio2 = ratio * ratio;
    float window = max(1.0f - ratio2 * ratio2, 0.0f);
    return window * window;
}

#ifdef __cplusplus
}
#endif
#undef LIGHTING_INLINE
#endif
