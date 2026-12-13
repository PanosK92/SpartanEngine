/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============================
#pragma once
//==========================================

// tire math: pacejka magic formula curves, load-sensitive grip, temperature factors,
// per-surface friction scalars, brake efficiency. all pure functions, no state mutation.

#include "CarState.h"
#include "CarCalibration.h"
namespace car
{

    // peak grip scales force stiffness shapes pacejka and relaxation controls slip lag
    struct tire_condition_modifiers
    {
        float peak_grip = 1.0f;
        float stiffness = 1.0f;
        float relaxation = 1.0f;
        float temperature_grip = 1.0f;
        float wear_grip = 1.0f;
    };

    struct tire_force_result
    {
        float longitudinal = 0.0f;
        float lateral = 0.0f;
        float camber = 0.0f; // camber thrust share of lateral, it acts at the patch centre and has no trail
    };

    inline float magic_formula(float slip, float stiffness, float shape, float peak, float curvature)
    {
        float stiffness_slip = stiffness * slip;
        return peak * sinf(shape * atanf(stiffness_slip - curvature * (stiffness_slip - atanf(stiffness_slip))));
    }

    inline float combined_slip_weight(float slip, float stiffness, float shape, float curvature)
    {
        // a shape above one swings the cosine negative and would erase the other axis during wheelspin,
        // measured tires keep a fraction of their grip even at full combined slip
        float stiffness_slip = stiffness * slip;
        float weight = cosf(PxMin(shape, 1.0f) * atanf(stiffness_slip - curvature * (stiffness_slip - atanf(stiffness_slip))));
        return PxClamp(weight, 0.1f, 1.0f);
    }

    inline tire_force_result evaluate_magic_formula(const car_preset& preset, float slip_ratio, float slip_angle, float camber, float tire_load, float peak_force_longitudinal, float peak_force_lateral, float stiffness_scale, float camber_thrust_sign, float rolling_direction = 1.0f)
    {
        tire_force_result result;
        // the simulation divides traction slip by wheel speed, pacejka coefficients are fitted to the sae
        // slip ratio which divides by road speed, so convert the traction side back
        if (slip_ratio * rolling_direction > 0.0f)
        {
            slip_ratio = slip_ratio / PxMax(1.0f - fabsf(slip_ratio), 0.1f);
        }
        float load_ratio = PxClamp(tire_load / PxMax(preset.load_reference, 1.0f), 0.25f, 3.0f);
        float load_stiffness = powf(1.0f / PxMax(load_ratio, preset.load_B_scale_min), 0.4f);
        float longitudinal_stiffness = preset.long_B * load_stiffness * stiffness_scale;
        float lateral_stiffness = preset.lat_B * load_stiffness * stiffness_scale;
        float longitudinal_curvature = preset.long_E * PxMin(stiffness_scale, 1.0f);
        float lateral_curvature = preset.lat_E * PxMin(stiffness_scale, 1.0f);
        float pure_longitudinal = magic_formula(slip_ratio, longitudinal_stiffness, preset.long_C, peak_force_longitudinal, longitudinal_curvature);
        float pure_lateral = -magic_formula(slip_angle, lateral_stiffness, preset.lat_C, peak_force_lateral, lateral_curvature);
        float camber_thrust = camber_thrust_sign * camber * tire_load * preset.camber_thrust_coeff;
        float longitudinal_weight = combined_slip_weight(slip_angle, preset.combined_long_B, preset.combined_long_C, preset.combined_long_E);
        float lateral_weight = combined_slip_weight(slip_ratio, preset.combined_lat_B, preset.combined_lat_C, preset.combined_lat_E);
        result.longitudinal = pure_longitudinal * longitudinal_weight;
        result.camber = camber_thrust * lateral_weight;
        result.lateral = pure_lateral * lateral_weight + result.camber;
        float normalized_longitudinal = result.longitudinal / PxMax(peak_force_longitudinal, 1.0f);
        float normalized_lateral = result.lateral / PxMax(peak_force_lateral, 1.0f);
        float normalized_force = sqrtf(normalized_longitudinal * normalized_longitudinal + normalized_lateral * normalized_lateral);
        if (normalized_force > 1.0f)
        {
            result.longitudinal /= normalized_force;
            result.lateral /= normalized_force;
            result.camber /= normalized_force;
        }
        return result;
    }

    // the deflected carcass presses a chord of the tread flat against the road, so the patch length
    // follows the deflection and the tread stiffness acting over that area is the slip stiffness
    struct brush_tire_params
    {
        float patch_half_length = 0.0f; // m
        float stiffness_long    = 0.0f; // n per unit practical slip
        float stiffness_lat     = 0.0f; // n per unit practical slip
    };

    // the aligning moment twists the carcass against the rim, which steers the patch out of the slip angle,
    // the moment is cornering stiffness times trail so it grows with the cube of the patch length while the
    // stiffness itself only grows with the square, and that is why a real tire stops gaining cornering
    // stiffness with load. twist is the share of the slip angle the carcass gives up at the reference
    // load, normalised there so the authored stiffness still holds at that load
    inline float carcass_twist_factor(float twist, float patch_ratio_cubed)
    {
        float share = PxClamp(twist, 0.0f, 2.0f);
        return (1.0f + share) / (1.0f + share * PxMax(patch_ratio_cubed, 0.0f));
    }

    inline brush_tire_params evaluate_brush_params(const car_preset& preset, float wheel_radius, float tread_width, float tire_load, float stiffness_scale, float pressure_bar = -1.0f)
    {
        brush_tire_params params;
        float radius = PxMax(wheel_radius, 0.05f);
        float deflection = tire_spring_deflection(tire_load, loaded_tire_stiffness(preset, pressure_bar >= 0 ? pressure_bar : preset.tire_pressure_optimal), preset.tire_vertical_stiffness, radius);
        // the chord of a circle cut this deep is sqrt of two r d, a real belt lifts off before the
        // chord ends so the length that actually carries tread force is root two shorter
        params.patch_half_length = PxMax(sqrtf(radius * deflection), 0.005f);
        float area = params.patch_half_length * params.patch_half_length * PxMax(tread_width, 0.05f) * 2.0f;
        float scale = PxMax(stiffness_scale, 0.05f);
        float reference_deflection = tire_spring_deflection(preset.load_reference, PxMax(preset.tire_vertical_stiffness, 1.0f), preset.tire_vertical_stiffness, radius);
        float patch_ratio = params.patch_half_length / PxMax(sqrtf(radius * reference_deflection), 0.005f);
        params.stiffness_long = PxMax(preset.tread_stiffness_long * area * scale, 1.0f);
        params.stiffness_lat  = PxMax(preset.tread_stiffness_lat  * area * scale * carcass_twist_factor(preset.tire_carcass_twist, patch_ratio * patch_ratio * patch_ratio), 1.0f);
        return params;
    }

    // tread elements enter the patch undeflected, bend as they travel and break away once local friction
    // runs out, so the curve and the friction ellipse come out of stiffness and mu, not shape factors
    inline tire_force_result evaluate_brush_model(const car_preset& preset, const brush_tire_params& params, float slip_ratio, float slip_angle, float camber, float tire_load, float peak_force_longitudinal, float peak_force_lateral, float camber_thrust_sign, float& saturation, float rolling_direction = 1.0f, float slide_long = 0.0f, float slide_lat = 0.0f)
    {
        tire_force_result result;
        saturation = 0.0f;

        // the brush measures deflection per unit distance the tread travels, so both axes have to be
        // referenced to the wheel surface speed rather than to the road speed the slip ratio used
        float practical_long = slip_ratio;
        // The stored slip is signed in the wheel's forward axis. Braking versus
        // traction depends on travel direction, including when driving backwards.
        float travel_slip = slip_ratio * rolling_direction;
        float lateral_scale = PxMax(1.0f - travel_slip, 0.0f);
        if (travel_slip < 0.0f)
        {
            // braking, the slip ratio is already referenced to the road so it converts across
            float rolling = PxMax(1.0f + travel_slip, 0.05f);
            practical_long = slip_ratio / rolling;
            lateral_scale  = 1.0f / rolling;
        }
        float practical_lat = tanf(PxClamp(slip_angle, -1.4f, 1.4f)) * lateral_scale;

        // each axis is normalised by its own peak so a tire with different longitudinal and lateral
        // mu still produces one consistent ellipse instead of two independent curves
        float normalized_long = params.stiffness_long * practical_long / PxMax(3.0f * peak_force_longitudinal, 1.0f);
        float normalized_lat  = params.stiffness_lat  * practical_lat  / PxMax(3.0f * peak_force_lateral, 1.0f);
        float combined = sqrtf(normalized_long * normalized_long + normalized_lat * normalized_lat);
        saturation = combined;

        float camber_thrust = camber_thrust_sign * camber * tire_load * preset.camber_thrust_coeff;
        if (combined < 1e-6f)
        {
            result.lateral = camber_thrust;
            result.camber = camber_thrust;
            return result;
        }

        // The adhesive part of the patch still has its full shear stiffness.
        // Below saturation the brush already models progressive breakaway.
        // Applying a second friction penalty there lowered the configured peak
        // and made unloaded tires lose grip disproportionately early.
        const float slide = PxClamp(preset.tire_slide_friction_ratio, 0.2f, 1.0f);
        const float excess = PxMax(combined - 1.0f, 0.0f);
        const float sliding_mu = slide + (1.0f - slide) / (1.0f + 0.25f * excess * excess);

        // Integrate the two regions of a parabolic brush separately. For
        // sliding length x, the sliding load is integral(6t(1-t), 0..x).
        // Adhering tread carries the remaining triangular shear distribution.
        // Their sum in pure slip is 1 - (1-x)^3.
        const float x = PxMin(combined, 1.0f);
        const float adhering_force = 3.0f * x * (1.0f - x) * (1.0f - x);
        const float sliding_force = x * x * (3.0f - 2.0f * x);

        // In normal rolling use the relaxed slip vector for both regions.
        // Instantaneous wheel speed can cross zero slip within a substep and
        // reversing the sliding force there would excite the driveline.
        if (slide_long == 0.0f && slide_lat == 0.0f)
        {
            slide_long = practical_long;
            slide_lat = practical_lat;
        }
        slide_long /= PxMax(peak_force_longitudinal, 1.0f);
        slide_lat  /= PxMax(peak_force_lateral, 1.0f);
        const float slide_length = sqrtf(slide_long * slide_long + slide_lat * slide_lat);
        const float sliding_scale = slide_length > 1e-9f ? sliding_mu * sliding_force / slide_length : 0.0f;
        const float adhering_scale = adhering_force / combined;
        result.longitudinal =  peak_force_longitudinal * (normalized_long * adhering_scale + slide_long * sliding_scale);
        result.lateral      = -peak_force_lateral      * (normalized_lat  * adhering_scale + slide_lat  * sliding_scale);
        // camber thrust has to come out of the same friction budget, it cannot survive a full slide
        result.camber = camber_thrust * (1.0f - x);
        result.lateral += result.camber;
        return result;
    }

    // lateral force builds from the leading edge backwards, so its centroid sits behind the patch
    // centre by a third of the half length. integrating the parabolic pressure brush gives a moment of
    // x (1 - x)^3 over a force of 3x - 3x^2 + x^3, so the trail collapses well before the force peaks
    // and the steering goes light while there is still grip left, which is the warning a driver feels
    inline float evaluate_brush_trail(float patch_half_length, float saturation)
    {
        float adhesion = PxClamp(1.0f - saturation, 0.0f, 1.0f);
        float sliding = 1.0f - adhesion;
        return patch_half_length * adhesion * adhesion * adhesion / (3.0f - 3.0f * sliding + sliding * sliding);
    }

    inline float evaluate_pneumatic_trail(const car_preset& preset, float slip_angle, float tire_load, float stiffness_scale, float pressure_bar = -1.0f)
    {
        float normalized_angle = fabsf(slip_angle) / PxMax(preset.pneumatic_trail_peak, 0.01f);
        float trail_shape = PxMax(cosf(1.1f * atanf(normalized_angle)), 0.0f);
        float load_scale = powf(PxClamp(tire_load / PxMax(preset.load_reference, 1.0f), 0.25f, 3.0f), 0.1f);
        return preset.pneumatic_trail_max * trail_shape * load_scale * stiffness_scale;
    }

}
