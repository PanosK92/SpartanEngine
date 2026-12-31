/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===============================
#pragma once
//==========================================

// tire math: pacejka magic formula curves, load-sensitive grip, temperature factors,
// per-surface friction scalars, brake efficiency. all pure functions, no state mutation.

#include "car_state.h"
#include "car_calibration.h"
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
        float aligning_moment = 0.0f; // Nm, forward rolling brush, before steering gain
        float longitudinal_fraction = 0.0f; // squared direction cosine of normalized brush slip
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

    inline tire_force_result evaluate_magic_formula(const car_preset& preset, float slip_ratio, float slip_angle, float camber, float tire_load, float peak_force_longitudinal, float peak_force_lateral, float stiffness_scale, float camber_thrust_sign, float rolling_direction = 1.0f, float lateral_speed_scale = 1.0f)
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
        // Keep the initial B*C*D slope when speed changes D.
        float lateral_stiffness = preset.lat_B * load_stiffness * stiffness_scale / lateral_speed_scale;
        float longitudinal_curvature = preset.long_E * PxMin(stiffness_scale, 1.0f);
        float lateral_curvature = preset.lat_E * PxMin(stiffness_scale, 1.0f);
        float pure_longitudinal = magic_formula(slip_ratio, longitudinal_stiffness, preset.long_C, peak_force_longitudinal, longitudinal_curvature);
        float pure_lateral = -magic_formula(slip_angle, lateral_stiffness, preset.lat_C, peak_force_lateral, lateral_curvature);
        float camber_thrust = camber_thrust_sign * (camber * 180.0f / PxPi) * tire_load * preset.camber_thrust_coeff;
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
        float carcass_length    = 0.0f; // longitudinal slip stiffness / carcass stiffness, m
        float stiffness_lat     = 0.0f; // n per unit practical slip
        float patch_width       = 0.0f; // m
        float lateral_length    = 0.0f; // zero-speed patch plus carcass, m
    };

    // Below this speed we regularize the slip angle denominator. Use
    // the same speed to reconstruct the lateral velocity for sliding.
    constexpr float slip_angle_speed_floor = 0.5f;

    inline void brush_slide_velocity(float vx, float vy, float tread, float denominator, float ratio,
        float angle, float angle_limit, float& longitudinal, float& lateral)
    {
        // Normally the brush can recover both components from practical
        // slip. Near standstill the angle is regularized, and with opposing
        // wheel and road directions the stored ratio clips at +/-1.
        longitudinal = lateral = 0;
        const float blend = PxClamp((fabsf(angle) / angle_limit - 0.8f) * 5.0f, 0.0f, 1.0f);
        if (blend == 0 && fabsf(vx) >= slip_angle_speed_floor && tread * vx >= 0) return;

        const float relative = tread - vx;
        const float relaxed_long = ratio * PxMax(fabsf(relative), denominator);
        const float relaxed_lat = tanf(PxClamp(angle, -angle_limit, angle_limit)) * PxMax(fabsf(vx), slip_angle_speed_floor);
        // Once the angle saturates only the velocities retain direction.
        longitudinal = relaxed_long + (relative - relaxed_long) * blend;
        lateral = relaxed_lat + (vy - relaxed_lat) * blend;
    }

    struct tire_relaxation_lengths
    {
        float longitudinal, lateral;
        float xy = 0, yx = 0; // off-diagonal lengths in slip coordinates, metres

        // Exact step for a frozen length matrix L. On each eigenvector the
        // residual decays by exp(-distance / eigenvalue). Interpolate that
        // scalar function on the two eigenvalues without forming eigenvectors.
        void advance(float distance, float dx, float dy, float& x, float& y) const
        {
            if (xy == 0 && yx == 0)
            {
                x += dx * (1.0f - expf(-distance / longitudinal));
                y += dy * (1.0f - expf(-distance / lateral));
                return;
            }
            const float center = 0.5f * (longitudinal + lateral);
            const float offset = 0.5f * (longitudinal - lateral);
            const float half_gap = sqrtf(offset * offset + xy * yx);
            const float fast = PxMax(center - half_gap, 1e-6f);
            const float slow = center + half_gap;
            const float a = expf(-distance / fast);
            const float b = expf(-distance / slow);
            const float blend = 1.0f - 0.5f * (a + b);
            const float slope = half_gap > 0.001f * center ? (b - a) / (2.0f * half_gap)
                : 0.5f * (a + b) * distance / (center * center);
            x += blend * dx - slope * (offset * dx + xy * dy);
            y += blend * dy - slope * (yx * dx - offset * dy);
        }
    };

    inline tire_relaxation_lengths brush_relaxation(const brush_tire_params& brush, float linear_lateral,
        float saturation, float longitudinal_fraction, float direction_sign = 1.0f, float scale_ratio = 1.0f, float speed_length = 0.0f)
    {
        // Linearize the ideal normalized brush force f(s) = 1 - (1-s)^3.
        // A change along the slip vector sees f'(s)/3. Rotating it sees
        // f(s)/(3s), which remains positive in a fully sliding turn.
        const float adhesion = PxClamp(1.0f - saturation, 0.0f, 1.0f);
        const float radial = adhesion * adhesion;
        // Rill eq. 14 separates rolling-speed delay from the force slope.
        // Approximate the damping contribution by the load still sticking
        // to the road (integral of the parabolic pressure over this region).
        const float adhered_load = radial * (3.0f - 2.0f * adhesion);
        const float transverse = (1.0f + adhesion + radial) / (3.0f * PxMax(1.0f, saturation));
        // J = transverse I + (radial - transverse) n nᵀ in normalized
        // brush coordinates. Transform J back to slip with S⁻¹ J S,
        // S = diag(Cx / Fx_peak, Cy / Fy_peak), before multiplying each
        // row by the corresponding small-slip carcass length.
        const float x = PxClamp(longitudinal_fraction, 0.0f, 1.0f);
        const float patch = brush.patch_half_length;
        const float lat = PxMax(linear_lateral - patch, 0.0f);
        const float cross = (radial - transverse) * copysignf(sqrtf(x * (1.0f - x)), direction_sign);
        return {
            patch + brush.carcass_length * (transverse + x * (radial - transverse)),
            patch + lat * (radial + x * (transverse - radial)) + speed_length * adhered_load,
            brush.carcass_length * cross * scale_ratio,
            lat * cross / scale_ratio
        };
    }

    // Turn torque from twist of the footprint about the road normal.
    // Bünte et al., TMeasy Tyre Model for Extreme Parking Manoeuvres,
    // Eqs. 1-2, elastic limit (d=0). Use the mean linear slip slope for
    // the equivalent ring, and the available friction for the slip limit.
    struct turn_response
    {
        float moment; // Nm about the road normal
        float sliding_power; // W lost to local scrubbing
    };
    // Contribution of one radian at the wheel bearing to road-normal
    // patch rotation. Use the transpose of this same map for reaction torque.
    inline float camber_spin_projection(float axis_dot_normal, float reduction)
    {
        return (1.0f - reduction) * axis_dot_normal;
    }

    inline turn_response tire_turn_moment(float previous, float rate, float speed, float dt, float length, float width,
        float cx, float cy, float peak, float friction_use)
    {
        if (dt <= 0 || length <= 0 || width <= 0 || cx <= 0 || cy <= 0 || peak <= 0) return {};
        const float radius = (length + width) / 6.0f;
        // Uniform bristles: C = k * width * length^2 / 2. Integrate
        // kx*y^2 + ky*x^2 over the rectangle for torque per radian.
        const float stiffness = (cx * width * width + cy * length * length) / (6.0f * length);
        const float transport = radius * radius * 0.5f * (cx + cy);
        // Backward Euler retains static windup when both speeds vanish.
        // A sliding or rolling patch continuously replaces loaded tread.
        const float divisor = 1.0f + dt * stiffness * fabsf(speed) / transport;
        const float moment = (previous - dt * stiffness * rate) / divisor;
        const float limit = radius * peak * sqrtf(PxMax(0.0f, 1.0f - friction_use * friction_use));
        const float applied = PxClamp(moment, -limit, limit);
        // Only the return to the friction limit is tread sliding. The
        // elastic angle and the replacement of rolling tread are separate.
        const float scrub_rate = (moment - applied) * divisor / (dt * stiffness);
        return {applied, applied * scrub_rate};
    }

    // the aligning moment twists the carcass against the rim, which steers the patch out of the slip angle,
    // the moment is cornering stiffness times trail so it grows with the cube of the patch length while the
    // stiffness itself only grows with the square, and that is why a real tire stops gaining cornering
    // stiffness with load. twist is the share of the slip angle the carcass gives up at the reference
    // load, normalised there so the authored stiffness still holds at that load
    inline float carcass_twist_factor(float twist, float moment_ratio)
    {
        float share = PxClamp(twist, 0.0f, 2.0f);
        return (1.0f + share) / (1.0f + share * PxMax(moment_ratio, 0.0f));
    }

    inline float patch_half_length(const car_preset& preset, float radius, float tire_load, float radial)
    {
        float deflection = tire_spring_deflection(tire_load, radial, preset.tire_vertical_stiffness, radius, preset.tire_rim_radius);
        // the chord of a circle cut this deep is sqrt of two r d, a real belt lifts off before the
        // chord ends so the length that actually carries tread force is root two shorter
        return PxMax(sqrtf(radius * deflection), 0.005f);
    }

    // Static passenger tire footprint, Virginia Tech (2016), tables
    // 5.1, 5.3, 5.5. Scale load by section width squared for geometric
    // similarity. Outside the pressure sweep the measured trend is uncertain.
    inline float tire_patch_width(const car_preset& preset, float section_width, float load, float pressure_bar)
    {
        if (section_width <= 0 || load <= 0) return 0;
        const float relative_load = (load / 4000.0f) * PxSqr(0.205f / section_width);
        const float pressure = PxClamp(pressure_bar / 2.41317f, 30.0f / 35.0f, 40.0f / 35.0f);
        const float fraction = 0.707f * sqrtf(sqrtf(relative_load)) * powf(pressure, -0.1f);
        // Once both shoulders are loaded, further deflection lengthens
        // the patch up to the limit of the radial spring.
        return section_width * PxMin(fraction, preset.tire_tread_width_ratio);
    }

    // Lateral tread strips act in parallel, then in series with the belt.
    // At nominal width the two compliances sum to one. Only the tread
    // compliance scales inversely with the fraction of width in contact.
    // This is distinct from the twist excited by the aligning moment.
    inline float lateral_width_factor(float width_ratio, float belt_share)
    {
        if (width_ratio <= 0) return 0;
        return width_ratio / ((1.0f - belt_share) + belt_share * width_ratio);
    }

    inline brush_tire_params evaluate_brush_params(const car_preset& preset, float wheel_radius, float tread_width, float tire_load, float stiffness_scale, float pressure_bar = -1.0f)
    {
        brush_tire_params params;
        float radius = PxMax(wheel_radius, 0.05f);
        const float pressure = pressure_bar >= 0 ? pressure_bar : preset.tire_pressure_optimal;
        const float radial = loaded_tire_stiffness(preset, pressure);
        params.patch_half_length = patch_half_length(preset, radius, tire_load, radial);
        // Preset shear stiffness is specified with the nominal section
        // width. Preserve its reference-load slope as the shoulders engage.
        const float section = PxMax(tread_width, 0.05f);
        params.patch_width = tire_patch_width(preset, section, tire_load, pressure);
        const float reference_width = tire_patch_width(preset, section, preset.load_reference, preset.tire_pressure_optimal);
        const float width_ratio = params.patch_width / PxMax(reference_width, 1e-5f);
        const float section_area = 2.0f * PxSqr(params.patch_half_length) * section;
        const float lateral_width = lateral_width_factor(width_ratio, preset.tire_belt_compliance_share);
        float scale = PxMax(stiffness_scale, 0.05f);
        float reference_deflection = tire_spring_deflection(preset.load_reference, PxMax(preset.tire_vertical_stiffness, 1.0f), preset.tire_vertical_stiffness, radius, preset.tire_rim_radius);
        float patch_ratio = params.patch_half_length / PxMax(sqrtf(radius * reference_deflection), 0.005f);
        params.stiffness_long = PxMax(preset.tread_stiffness_long * (section_area * width_ratio) * scale, 1.0f);
        const float twist = carcass_twist_factor(preset.tire_carcass_twist, lateral_width * patch_ratio * patch_ratio * patch_ratio);
        params.stiffness_lat = PxMax(preset.tread_stiffness_lat * (section_area * lateral_width) * scale * twist, 1.0f);
        // Estimated from the nominal Toyo flat-plank fit (185 vs 213 kN/m).
        // Scale with inflation and construction through radial stiffness.
        params.carcass_length = params.stiffness_long / (radial * (185.0f / 213.0f));
        // Lateral relaxation is the tread transport distance plus
        // cornering stiffness divided by lateral carcass stiffness.
        // Infer the latter from the nominal length, then scale it with
        // inflation through radial stiffness as for the longitudinal axis.
        const float reference_patch = sqrtf(radius * reference_deflection);
        const float reference_slope = 2.0f * section * PxSqr(reference_patch) * preset.tread_stiffness_lat;
        const float compliance = PxMax(preset.tire_relaxation_length - reference_patch, 0.0f)
            / PxMax(reference_slope, 1.0f) * (preset.tire_vertical_stiffness / radial);
        params.lateral_length = params.patch_half_length + params.stiffness_lat * compliance;
        return params;
    }

    // tread elements enter the patch undeflected, bend as they travel and break away once local friction
    // runs out, so the curve and the friction ellipse come out of stiffness and mu, not shape factors
    inline tire_force_result evaluate_brush_model(const car_preset& preset, const brush_tire_params& params, float slip_ratio, float slip_angle, float camber, float tire_load, float peak_force_longitudinal, float peak_force_lateral, float camber_thrust_sign, float& saturation, float rolling_direction = 1.0f, float slide_long = 0.0f, float slide_lat = 0.0f, float pressure_shift = 0.0f, float kinetic_scale = 1.0f)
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
        const float tangent = tanf(PxClamp(slip_angle, -1.4f, 1.4f));
        const float practical_lat = tangent * lateral_scale;

        // each axis is normalised by its own peak so a tire with different longitudinal and lateral
        // mu still produces one consistent ellipse instead of two independent curves
        float normalized_long = params.stiffness_long * practical_long / PxMax(3.0f * peak_force_longitudinal, 1.0f);
        float normalized_lat  = params.stiffness_lat  * practical_lat  / PxMax(3.0f * peak_force_lateral, 1.0f);
        float combined = sqrtf(normalized_long * normalized_long + normalized_lat * normalized_lat);
        saturation = combined;

        float camber_thrust = camber_thrust_sign * (camber * 180.0f / PxPi) * tire_load * preset.camber_thrust_coeff;
        if (combined < 1e-6f)
        {
            result.lateral = camber_thrust;
            result.camber = camber_thrust;
            return result;
        }

        // The adhesive part of the patch still has its full shear stiffness.
        // Only sliding tread transitions toward the kinetic friction ratio.
        const float slide = PxClamp(preset.tire_slide_friction_ratio, 0.2f, 1.0f);

        // Integrate the two regions of a parabolic brush separately. For
        // sliding length x, the sliding load is integral(6t(1-t), 0..x).
        // Adhering tread carries the remaining triangular shear distribution.
        // Before kinetic scaling their sum in pure slip is 1 - (1-x)^3.
        result.longitudinal_fraction = PxSqr(normalized_long / combined);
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
        // Maximum dissipation on an anisotropic friction ellipse. The
        // slip velocity is normal to the ellipse at the sliding force:
        // F = D² v / |D v| with D = diag(Fx_max, Fy_max). The second
        // factor of D is applied below when converting back to newtons.
        // Lateral scrub reduces the longitudinal capacity of sliding
        // rubber. Use the ideal pure lateral brush demand, independent
        // of wheel spin so a near-locked tire has no singularity here.
        // Only the sliding region sees the narrower friction ellipse.
        const float transverse = PxMin(1.0f, params.stiffness_lat * fabsf(tangent) / PxMax(3.0f * peak_force_lateral, 1.0f));
        const float sticking = 1.0f - transverse;
        const float demand = 1.0f - sticking * sticking * sticking;
        // Weight by the squared longitudinal direction cosine in normalized slip.
        // This leaves the incremental drive stiffness intact in a pure turn.
        // Speed measurements are longitudinal. Narrow only the sliding
        // ellipse's longitudinal axis, retaining the lateral speed law.
        const float sliding_width = kinetic_scale * (1.0f - preset.tire_cross_scrub_loss * demand * result.longitudinal_fraction);
        slide_long *= peak_force_longitudinal * sliding_width;
        slide_lat  *= peak_force_lateral;
        const float slide_length = sqrtf(slide_long * slide_long + slide_lat * slide_lat);
        // A sliding bristle unloads as pressure falls toward the trailing
        // edge. In units of critical slip its local slip is combined + 1 - 2t
        // for parabolic pressure 6t(1-t), t measured from the trailing edge.
        // Average over the sliding load, not just the leading edge.
        const float twice_centroid = x * (4.0f - 3.0f * x) / (3.0f - 2.0f * x);
        const float mean_slip = combined + 1.0f - twice_centroid;
        const float sliding_mu = slide + (1.0f - slide) / (1.0f + PxSqr(0.5f * mean_slip));
        const float sliding_scale = slide_length > 1e-9f ? sliding_mu * sliding_force / slide_length : 0.0f;
        const float adhering_scale = adhering_force / combined;
        result.longitudinal =  peak_force_longitudinal * (normalized_long * adhering_scale + sliding_width * slide_long * sliding_scale);
        const float stick_y = -peak_force_lateral * normalized_lat * adhering_scale;
        const float slide_y = -peak_force_lateral * slide_lat * sliding_scale;
        result.lateral = stick_y + slide_y;
        // Integrate the first moment of the same shear field as the force.
        // The sticking triangle spans the leading (1-x) of the contact.
        // The sliding region carries the truncated parabolic pressure.
        // Their lateral components can differ in both magnitude and direction.
        const float stick_arm = (1.0f - 4.0f * x) / 3.0f;
        // Tilt the sliding pressure toward the leading edge, retaining
        // the sliding load used by the friction law. For u = 2t-1 the
        // normalized first moment of p(t)*(1+k*u) moves by
        // k*Var(u)/(1+k*E(u)). Across the whole patch Var(u) = 1/5,
        // so a fully sliding force follows the rolling pressure centre.
        const float tilt = PxClamp(5.0f * pressure_shift / PxMax(params.patch_half_length, 1e-5f), -1.0f, 1.0f);
        const float variance = x * x * (2.0f - 2.4f * x + 0.6f * x * x) / PxSqr(3.0f - 2.0f * x);
        const float shift = tilt * variance / PxMax(1.0f + tilt * (twice_centroid - 1.0f), 1e-6f);
        const float slide_arm = 1.0f - twice_centroid - shift;
        result.aligning_moment = -params.patch_half_length * (stick_y * stick_arm + slide_y * slide_arm);
        // camber thrust has to come out of the same friction budget, it cannot survive a full slide
        result.camber = camber_thrust * (1.0f - x);
        result.lateral += result.camber;
        return result;
    }

    // Ideal equal-friction brush, used for the zero lateral force limit.
    // Lateral force builds from the leading edge backwards, so its centroid sits behind the patch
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
