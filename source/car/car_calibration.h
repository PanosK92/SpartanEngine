/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "car_state.h"
#include "car_tire_deformation.h"
namespace car
{
    // Four-stroke work per cycle is mean effective pressure times swept
    // volume. One cycle spans two turns of the crank.
    inline float pressure_torque(const car_preset& engine, float pressure_pa)
    {
        return pressure_pa * engine.engine_displacement_l * 0.001f / (4.0f * physx::PxPi);
    }

    inline float mechanical_loss(const car_preset& engine, float omega)
    {
        if (!engine.engine_torque_is_net) return engine.engine_friction * omega;
        // Warm rubbing and auxiliary FMEP. Approximate the published
        // 82 mm stroke test by mean piston speed (m/s), not peak torque.
        const float piston = omega * engine.engine_stroke_mm * 0.001f / physx::PxPi;
        const float fmep = 55000.0f + piston * (4500.0f + 150.0f * piston);
        // Preserve the friction adjustment relative to the preset generator's
        // standard viscous coefficient. Fade at cranking speed.
        const float idle = engine.engine_idle_rpm * physx::PxTwoPi / 60.0f;
        return pressure_torque(engine, fmep) * (engine.engine_friction / 0.022f) * physx::PxClamp(omega / idle, 0.0f, 1.0f);
    }

    inline float pumping_torque(const car_preset& engine, float omega, float atmosphere_pa)
    {
        // Warm closed throttle manifold pressure is about 1/4 atmosphere
        // on overrun. The idle bypass progressively relieves vacuum.
        const float idle = engine.engine_idle_rpm * physx::PxTwoPi / 60.0f;
        const float vacuum = 0.75f * physx::PxClamp((omega - idle) / idle, 0.0f, 1.0f);
        return pressure_torque(engine, atmosphere_pa * vacuum);
    }

    // Air density relative to the map inlet at standard pressure. Gauge
    // pressure alone overstates trapped mass when the compressor heats air.
    inline float charge_density_ratio(const car_preset& engine, float boost_bar)
    {
        if (engine.compressor_efficiency <= 0)
            return 1.0f + boost_bar * engine.boost_torque_mult;
        if (boost_bar <= 0) return 1.0f;

        const float pressure_ratio = 1.0f + boost_bar / 1.01325f;
        const float rise = (powf(pressure_ratio, 2.0f / 7.0f) - 1.0f) / engine.compressor_efficiency;
        return pressure_ratio / (1.0f + rise * (1.0f - engine.intercooler_effectiveness));
    }

    // Reaction to dH/dt in world space for coaxial powertrain rotors.
    // The body carries their axis around even when their RPM is constant.
    inline physx::PxVec3 rotor_reaction(const physx::PxVec3& axis, const physx::PxVec3& body_rate,
        float acceleration_torque, float spin_momentum)
    {
        return -axis * acceleration_torque - body_rate.cross(axis) * spin_momentum;
    }

    // Locked driveline, level road. Wheel torque supplies the contact patches
    // and accelerates the wheels. Crank-side inertia is upstream of gear losses.
    inline float traction_crank_torque(float contact_torque, float wheel_inertia, float wheel_acceleration,
        float input_inertia, float ratio, float efficiency)
    {
        return (contact_torque + wheel_inertia * wheel_acceleration) / (ratio * efficiency)
            + input_inertia * ratio * wheel_acceleration;
    }

    inline float sample_curve(const float* x, const float* y, int count, float value, float fallback)
    {
        if (count < 2 || count > 16 || !std::isfinite(value)) return fallback;
        if (value <= x[0]) return y[0];
        for (int i = 1; i < count; ++i)
            if (value < x[i]) return y[i-1] + (y[i] - y[i-1]) * (value - x[i-1]) / (x[i] - x[i-1]);
        return y[count-1];
    }
    // Shape-preserving cubic Hermite interpolation for full-load torque.
    // The map is ordered by rpm at preset validation. Flat torque shelves
    // and local maxima have zero slope, including on unevenly spaced maps.
    inline float sample_engine_map(const float* rpm, const float* torque, int count, float speed)
    {
        if (count < 3 || count > 16 || !std::isfinite(speed))
            return sample_curve(rpm, torque, count, speed, 0);
        if (speed <= rpm[0]) return torque[0];
        if (speed >= rpm[count - 1]) return torque[count - 1];
        int i = 0;
        while (speed > rpm[i + 1]) ++i;
        auto slope = [&](int j)
        {
            return (torque[j + 1] - torque[j]) / (rpm[j + 1] - rpm[j]);
        };
        auto tangent = [&](int j)
        {
            if (j == 0 || j == count - 1)
            {
                const int a = j == 0 ? 0 : count - 2;
                const int b = j == 0 ? 1 : count - 3;
                const float h = rpm[a + 1] - rpm[a], k = rpm[b + 1] - rpm[b];
                const float u = slope(a), v = slope(b);
                const float m = ((2 * h + k) * u - h * v) / (h + k);
                if (m * u <= 0) return 0.0f;
                return u * v < 0 && fabsf(m) > 3 * fabsf(u) ? 3 * u : m;
            }
            const float u = slope(j - 1), v = slope(j);
            if (u * v <= 0) return 0.0f;
            const float h = rpm[j] - rpm[j - 1], k = rpm[j + 1] - rpm[j];
            return 3 * (h + k) / ((h + 2 * k) / u + (2 * h + k) / v);
        };
        const float width = rpm[i + 1] - rpm[i];
        const float t = (speed - rpm[i]) / width;
        const float blend = t * t * (3 - 2 * t);
        return torque[i] + blend * (torque[i + 1] - torque[i]) +
            width * t * (1 - t) * ((1 - t) * tangent(i) - t * tangent(i + 1));
    }

    inline float reference_tire_pressure(const car_preset& s, int wheel)
    {
        return wheel >= rear_left && s.rear_tire_pressure > 0 ? s.rear_tire_pressure : s.tire_pressure;
    }

    inline float hot_tire_pressure(const car_preset& s, int wheel, float core, float damage, float ambient_pressure_bar = 1.01325f)
    {
        // Gauge bar -> absolute bar -> Kelvin gas law -> gauge bar.
        float pressure = (reference_tire_pressure(s, wheel) + 1.01325f) * (core + 273.15f) / (s.tire_pressure_reference_temp + 273.15f) - ambient_pressure_bar;
        return PxMax(pressure * (1.0f - PxClamp(damage, 0.0f, 1.0f) * 0.9f), 0.05f);
    }
    // Equivalent loss time d/k from Besselink et al. (2024), Table 1.
    // Use ratios to carry the measured dissipation to the loaded radial
    // stiffness. Hold the edge values outside the drum test envelope.
    inline float tire_vertical_loss_time(float forward_ms, float slip_angle)
    {
        auto lerp = [](float a, float b, float t) { return a + (b - a) * t; };
        const float speed = fabsf(forward_ms) * 3.6f;
        const float corner = PxMin(fabsf(slip_angle) / (2.0f * PxPi / 180.0f), 1.0f);
        const float at30 = lerp(109.0f / 207000, 147.0f / 200300, corner);
        const float at45 = lerp(53.0f / 211200, 165.0f / 207000, corner);
        return speed <= 30 ? lerp(163.0f / 231500, at30, speed / 30) :
            lerp(at30, at45, PxMin((speed - 30) / 15, 1.0f));
    }

    inline float loaded_tire_stiffness(const car_preset& s, float pressure)
    {
        return tire_radial_stiffness(s.tire_vertical_stiffness, pressure,
            s.tire_pressure_optimal, s.tire_carcass_stiffness_fraction);
    }

    inline float front_mass_fraction(float local_z, float wheelbase)
    {
        return wheelbase < 0.01f ? 0.5f : PxClamp(0.5f + local_z / wheelbase, 0.0f, 1.0f);
    }

    // At design ride the spring preload supports the chassis. The tire
    // carries the entire corner, including the unsprung mass.
    inline float loaded_axle_height(const car_preset& s, float radius, float hub_y, float corner_mass, float pressure)
    {
        const float compression = tire_spring_deflection(corner_mass * 9.81f,
            loaded_tire_stiffness(s, pressure), s.tire_vertical_stiffness, radius, s.tire_rim_radius);
        return radius - compression - hub_y;
    }

    struct ride_pose
    {
        float height, pitch;

        static ride_pose from_axles(float front, float rear, float wheelbase)
        {
            return {0.5f * (front + rear), atan2f(rear - front, PxMax(wheelbase, 0.5f))};
        }

        // The chassis pitches about +X, with +Z pointing forward.
        float ground_height(float local_y, float local_z) const
        {
            return height + cosf(pitch) * local_y - sinf(pitch) * local_z;
        }

        float local_height(float ground_y, float local_z) const
        {
            return (ground_y - height + sinf(pitch) * local_z) / cosf(pitch);
        }
    };

    inline ride_pose nominal_ride_pose(const car_preset& s)
    {
        const float front = front_mass_fraction(s.center_of_mass_z, s.wheelbase);
        return ride_pose::from_axles(
            loaded_axle_height(s, s.front_wheel_radius, -s.suspension_height - s.ride_offset_front,
                s.mass * 0.5f * front, reference_tire_pressure(s, front_left)),
            loaded_axle_height(s, s.rear_wheel_radius, -s.suspension_height - s.ride_offset_rear,
                s.mass * 0.5f * (1.0f - front), reference_tire_pressure(s, rear_left)), s.wheelbase);
    }

    // metres of tread left, 8 mm new down to the 1.6 mm legal limit when fully worn
    inline float tread_depth(float wear)
    {
        return 0.008f - 0.0064f * PxClamp(wear, 0.0f, 1.0f);
    }

    inline float tread_loss(float wear)
    {
        return tread_depth(0.0f) - tread_depth(wear);
    }

    // share of the patch the water wedge lifts off the road, horne's dynamic hydroplaning
    // the critical speed grows with the root of inflation pressure, tread that can still pump the water out of
    // the patch holds it off longer and the lift itself rises with dynamic pressure, so with speed squared
    // calibration speed is at optimal pressure in water deeper than the tread, where the grooves no longer help
    inline float hydroplaning_lift(const car_preset& s, float speed, float pressure, float water_depth, float wear)
    {
        float flooded = PxClamp((water_depth - 0.0005f) / 0.0025f, 0.0f, 1.0f);
        if (flooded <= 0.0f)
            return 0.0f;

        float drainage = PxClamp(tread_depth(wear) / 0.008f, 0.0f, 1.0f);
        float channels = 1.0f + 0.5f * drainage * PxClamp(1.0f - water_depth / 0.008f, 0.0f, 1.0f);
        float critical = s.tire_hydroplaning_speed * channels * sqrtf(PxMax(pressure, 0.05f) / PxMax(s.tire_pressure_optimal, 0.1f));
        float ratio    = fabsf(speed) / PxMax(critical, 1.0f);
        return flooded * PxClamp((ratio * ratio - 0.35f) / 0.65f, 0.0f, 1.0f);
    }

    // Peak lateral friction relative to 60 km/h. Pooled endpoint slope
    // from de Hoogh (2005), Figs. E.12-13. Hold at the measured bounds.
    // Apply to the force limit only, leaving tread stiffness unchanged.
    inline float lateral_speed_factor(float road_speed_mps)
    {
        const float offset = PxClamp(fabsf(road_speed_mps) * 3.6f - 60.0f, -30.0f, 30.0f);
        return 1.0f - 0.0013f * offset;
    }

    // Peak longitudinal friction relative to 60 km/h. Same source, method
    // and bounds, from Figs. 4.18 and E.16-17.
    inline float longitudinal_speed_factor(float road_speed_mps)
    {
        const float offset = PxClamp(fabsf(road_speed_mps) * 3.6f - 60.0f, -30.0f, 30.0f);
        return 1.0f - 0.0010f * offset;
    }

    // Radial tire rolling resistance, speed in km/h (see the road-load
    // tests). Keep the preset as the low-speed intercept. Rolling losses
    // continue rising above the coastdown test range. Bound the radial
    // approximation at 210 km/h pending high-speed construction data.
    inline float rolling_coefficient(float base, float rolling_speed_mps, float pressure_ratio)
    {
        if (!(base > 0.0f)) return 0.0f;
        const float speed = physx::PxMin(fabsf(rolling_speed_mps) * 3.6f, 210.0f);
        const float coefficient = base + speed * (5e-7f + 2e-7f * speed);
        // Michelin passenger radial, constant load. Use gauge pressure as
        // in their 1.1 / 2.1 bar example. Bound the multiplier at that
        // example and at the 3 / 2 bar test pair (see road_load.md).
        const float pressure = physx::PxClamp(pressure_ratio, 1.1f / 2.1f, 3.0f / 2.0f);
        return coefficient * powf(pressure, -0.4f);
    }

    // TRL PPR496, Figs. 6-7, dry hot rolled asphalt. At lock, sliding
    // speed is road speed. The lock/peak ratio fell from 0.818 to 0.675
    // between 32 and 100 km/h. Give equal weight to de Hoogh (2005),
    // pp. 37-38, where the trailer measured nearly constant locked grip.
    inline float longitudinal_slide_factor(float slip_speed_mps, surface_type surface, float water_depth)
    {
        if (surface != surface_asphalt || fabsf(slip_speed_mps) <= 32.0f / 3.6f)
            return 1.0f;
        const float speed_kmh = PxMin(fabsf(slip_speed_mps) * 3.6f, 100.0f);
        const float dry = 1.0f - 0.0013f * (speed_kmh - 32.0f);
        // Fade with the lubricated fraction used by water_grip below.
        return water_depth > 0 ? 1.0f + (dry - 1.0f) * expf(-water_depth / 0.00025f) : dry;
    }

    // wet grip over dry grip at the same load, dry contact is exactly unchanged
    // a film lubricates rubber and road texture, most of it within the first quarter millimetre,
    // viscous squeeze film pressure then erodes the rest with speed (the piarc friction speed gradient),
    // sooner on worn tread and in deeper water, and past the hydroplaning onset only viscous drag is left
    inline float water_grip(const car_preset& s, float speed, float pressure, float water_depth, float wear = 0.0f)
    {
        if (!(water_depth > 0.0f))
            return 1.0f;

        float film           = 1.0f - expf(-water_depth / 0.00025f);
        float lubricated     = 1.0f - 0.2f * film;
        float drainage       = PxClamp(tread_depth(wear) / 0.008f, 0.0f, 1.0f);
        float gradient_speed = (40.0f + 60.0f * drainage) / (1.0f + water_depth / 0.003f);
        float viscous        = 1.0f - 0.85f * film * (1.0f - expf(-fabsf(speed) / gradient_speed));
        float lift           = hydroplaning_lift(s, speed, pressure, water_depth, wear);
        return lubricated * viscous * (1.0f - lift) + 0.05f * lift;
    }
    struct hybrid_state
    {
        float energy_j = 0, temperature = 20, electrical_power_w = 0, loss_power_w = 0;
    };
    // Mechanical power is positive when motoring. Energy is a usable-energy
    // state, not a voltage/chemistry model; its SOC is energy based.
    inline float integrate_hybrid(const car_preset& s, hybrid_state& b, float requested_power, float dt, float ambient, float motor_efficiency = 0)
    {
        const float capacity = s.battery_capacity_kwh * 3600000.0f;
        const float eta = (motor_efficiency > 0 ? motor_efficiency : s.motor_efficiency) * s.battery_efficiency;
        float power = requested_power >= 0 ? PxMin(requested_power, b.energy_j * eta / dt)
            : PxMax(requested_power, -(capacity - b.energy_j) / (eta * dt));
        b.electrical_power_w = power >= 0 ? power / eta : power * eta;
        b.loss_power_w = fabsf(b.electrical_power_w - power);
        b.energy_j = PxClamp(b.energy_j - b.electrical_power_w * dt, 0.0f, capacity);
        b.temperature = (b.temperature + dt * (b.loss_power_w + s.battery_cooling * ambient) / s.battery_heat_capacity)
            / (1.0f + dt * s.battery_cooling / s.battery_heat_capacity);
        return power;
    }
}
