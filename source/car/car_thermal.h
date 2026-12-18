/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "car_state.h"

namespace car
{
    // Both exposed annular faces. The hat and the shielded internal
    // surfaces of a vented disc are excluded from radiative exchange.
    inline float brake_temperature_after_cooling(const car_preset& preset, float radius, float temperature,
        float ambient, float airspeed, float dt)
    {
        if (temperature == ambient) return temperature;
        const float area = PxTwoPi * radius * radius * (1.0f - PxSqr(car_preset::disc_inner_fraction));
        const float t = temperature + 273.15f, a = ambient + 273.15f;
        // Factor (T^4 - A^4)/(T - A). Remove the small-signal term
        // already included in the preset's still-air conductance.
        constexpr float sigma = 5.6703744e-8f;
        const float radiation = preset.brake_emissivity * sigma * area *
            ((t + a) * (t * t + a * a) - 4.0f * a * a * a);
        const float conductance = PxMax(preset.brake_cooling_base + radiation, 0.0f)
            + preset.brake_cooling_airflow * airspeed;
        const float capacity = PxMax(preset.brake_thermal_mass * preset.brake_specific_heat, 1.0f);
        return temperature + (temperature - ambient) * expm1f(-conductance * dt / capacity);
    }

    constexpr float tread_depth_active = 0.004f;
    constexpr float tread_density = 1100.0f;
    constexpr float tread_specific_heat = 1600.0f;

    // Lumped active tread layer. The effective depth includes the voids
    // between blocks. A 0.29 m wide belt with a 2 m circumference gives
    // 2.55 kg, close to the 2.54 kg reference in Appl. Mech. 3 (2022),
    // doi:10.3390/applmech3030050, Table 1. An authored J/K takes priority.
    inline float tread_heat_capacity(const car_preset& preset, float radius, float width)
    {
        if (preset.tire_surface_heat_capacity > 0) return preset.tire_surface_heat_capacity;
        return PxTwoPi * radius * width * tread_depth_active * tread_density * tread_specific_heat;
    }

    // Preserve the preset's wear per metre at the reference load and
    // unit friction. A sector holds 1/N of the available rubber. Use the
    // same midpoint work distribution as heating, including a locked patch.
    inline void integrate_tread_wear(wheel& w, const car_preset& preset, const float shares[3],
        const float* sector_power, float dt)
    {
        constexpr int count = tire_thermal::sectors;
        const float scale = count * dt * preset.tire_wear_rate / PxMax(preset.load_reference, 1.0f);
        const float sensitivity = preset.tire_wear_heat_mult / PxMax(preset.tire_temp_range, 1.0f);
        float total = 0;
        for (int i = 0; i < count; ++i)
        {
            if (sector_power[i] > 0)
            {
                float excess = 0;
                for (int zone = 0; zone < 3; ++zone)
                {
                    const float temperature = w.thermal.surface[zone] + w.thermal.offset[i][zone];
                    excess += shares[zone] * PxMax(temperature - preset.tire_optimal_temp, 0.0f);
                }
                const float amount = scale * sector_power[i] * (1.0f + sensitivity * excess);
                w.sector_wear[i] = PxMin(w.sector_wear[i] + PxMax(amount, 0.0f), 1.0f);
            }
            total += w.sector_wear[i];
        }
        w.wear = total / count;
    }

    // Each of three tread zones shares its heat capacity among equal sectors.
    // Shares sum to one; powers are W. Evaluate every flux from the old state so
    // surface/core exchange conserves energy independently of zone order.
    inline void integrate_tire_thermal(tire_thermal& thermal, const car_preset& preset, float capacity,
        const float shares[3], float rotation, const float* sector_power, float rolling_power, float airspeed, float dt, float ambient = NAN, float road = NAN, float patch_area = 0, float wet = 0)
    {
        if (!std::isfinite(ambient)) ambient = preset.tire_ambient_temp;
        if (!std::isfinite(road)) road = ambient;
        // a water film sits near the wet bulb temperature, conducts far better than air and the spray
        // off the tread evaporates, which is why wet tires struggle to reach their window
        const float water = PxClamp(wet, 0.0f, 1.0f);
        road += (ambient - 2.0f - road) * water;
        const float minimum = PxMin(preset.tire_min_temp, PxMin(ambient, road));
        // 0.4 mm skin (roughly one second of thermal diffusion) over
        // 3.6 mm of slower rubber. Both layers are divided into three ribs.
        const float surface_capacity = capacity * 0.1f / 3.0f;
        const float belt_capacity = capacity * 0.9f / 3.0f;
        // Effective area inferred from the thermal mass, with half the
        // total depth separating the two nodes. Conductivity in W/(m K).
        const float area = capacity / (tread_depth_active * tread_density * tread_specific_heat);
        const float belt_conductance = 0.25f * area / (0.5f * tread_depth_active) / 3.0f;
        // Empirical fractions from the sustained lateral-slip heating
        // comparison in car_validation. The rest leaves at the interface.
        constexpr float surface_fraction = 0.30f, belt_fraction = 0.28f;
        float slip_power = 0;
        if (sector_power) for (int i = 0; i < tire_thermal::sectors; ++i) slip_power += sector_power[i];
        const float core_capacity = PxMax(preset.tire_core_heat_capacity, 1.0f);
        const float conductance = preset.tire_surface_core_conductance / 3.0f;
        const float cooling = (preset.tire_heat_transfer_static + preset.tire_heat_transfer_airflow * fabsf(airspeed)) * (1.0f + 1.5f * water);
        float core_power = PxMax(rolling_power, 0.0f) - 0.1f * cooling * (thermal.core - ambient);
        constexpr int count = tire_thermal::sectors;
        const tire_thermal::footprint patch(rotation);
        // Table 1 gives a dry interface coefficient in W/(m^2 K).
        const float road_transfer = 450.0f * PxMax(patch_area, 0.0f) * (1.0f + 3.0f * water);
        for (int zone = 0; zone < 3; ++zone)
        {
            // Heat exchange and air cooling act on the full circumference. Only
            // contacting sectors exchange heat with the road and receive slip work.
            const float belt = thermal.belt[zone];
            const float to_core = conductance * (belt - thermal.core);
            const float to_belt = belt_conductance * (thermal.surface[zone] - belt);
            core_power += to_core;
            const float belt_power = belt_fraction * slip_power * shares[zone] + to_belt - to_core;
            thermal.belt[zone] = PxClamp(belt + belt_power * dt / belt_capacity, minimum, preset.tire_max_temp);
            float sum = 0.0f;
            for (int i = 0; i < count; ++i)
            {
                const float t = thermal.surface[zone] + thermal.offset[i][zone];
                const float local = surface_fraction * (sector_power ? sector_power[i] : 0.0f)
                    + road_transfer * patch.weight(i) * (road - t);
                const float power = local * shares[zone] * count - belt_conductance * (t - belt)
                    - cooling / 3.0f * (t - ambient);
                thermal.offset[i][zone] = PxClamp(t + power * dt / surface_capacity, minimum, preset.tire_max_temp);
                sum += thermal.offset[i][zone];
            }
            thermal.surface[zone] = sum / count;
            for (auto& sector : thermal.offset) sector[zone] -= thermal.surface[zone];
        }
        thermal.core = PxClamp(thermal.core + core_power * dt / core_capacity, minimum, preset.tire_max_temp);
    }
}
