#pragma once

// Standalone validation builds only. The low-speed solver, relaxed slips,
// aligning torque, camber, condition and chassis remain Spartan's.
namespace car
{
    inline tire_force_result comparison_contact(const car_preset& preset, const brush_tire_params& brush,
        float slip, float angle, float camber, float load, float peak_long, float peak_lat, float camber_sign,
        float& saturation, float direction, float slide_long, float slide_lat, float shift, float speed)
    {
        static_assert(SPARTAN_VALIDATION_CONTACT == 1 || SPARTAN_VALIDATION_CONTACT == 2);
        auto force = evaluate_brush_model(preset, brush, slip, angle, camber, load, peak_long, peak_lat,
            camber_sign, saturation, direction, slide_long, slide_lat, shift);
        if constexpr (SPARTAN_VALIDATION_CONTACT == 1)
            return force;

        // Steady directional law from Project Chrono 9.0.1, ChTMsimpleTire::TMcombinedForces.
        // Convert the relaxed, max-speed-normalized slip to tread-relative components.
        if (speed <= 1 || peak_long <= 0 || peak_lat <= 0) return force;
        const float travel = slip * direction;
        const float tread = travel < 0 ? speed * PxMax(0.0f, 1.0f + travel) : speed / PxMax(0.0001f, 1.0f - travel);
        const float sx = (tread - speed) * direction / (tread + 0.01f);
        const float sy = -speed * tanf(PxClamp(angle, -1.4f, 1.4f)) / (tread + 0.01f);
        const float length = hypotf(sx, sy);
        if (length <= 1e-7f) return force;
        const float dx = sx / length, dy = sy / length;
        const float peak = hypotf(peak_long * dx, peak_lat * dy);
        const float slope = hypotf(brush.stiffness_long * dx, brush.stiffness_lat * dy);
        const float shape = PxPi - asinf(PxClamp(preset.tire_slide_friction_ratio, 0.2f, 1.0f));
        const float magnitude = peak * sinf(shape * (1 - expf(-length * slope / (peak * shape))));
        const float blend = PxClamp(0.5f * (speed - 1), 0.0f, 1.0f);
        force.longitudinal += blend * (magnitude * dx - force.longitudinal);
        force.lateral += blend * (magnitude * dy + force.camber - force.lateral);
        return force;
    }
}
