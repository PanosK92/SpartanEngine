/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "CarState.h"

namespace car
{
    // Each of three tread zones shares its heat capacity among equal sectors.
    // Shares sum to one; powers are W. Evaluate every flux from the old state so
    // surface/core exchange conserves energy independently of zone order.
    inline void integrate_tire_thermal(tire_thermal& thermal, const car_preset& preset,
        const float shares[3], float rotation, const float* sector_power, float rolling_power, float airspeed, float dt, float ambient = NAN, float road = NAN, float contact = 0, float wet = 0)
    {
        if (!std::isfinite(ambient)) ambient = preset.tire_ambient_temp;
        if (!std::isfinite(road)) road = ambient;
        // a water film sits near the wet bulb temperature, conducts far better than air and the spray
        // off the tread evaporates, which is why wet tires struggle to reach their window
        const float water = PxClamp(wet, 0.0f, 1.0f);
        road += (ambient - 2.0f - road) * water;
        const float minimum = PxMin(preset.tire_min_temp, PxMin(ambient, road));
        const float surface_capacity = PxMax(preset.tire_surface_heat_capacity / 3.0f, 1.0f);
        const float core_capacity = PxMax(preset.tire_core_heat_capacity, 1.0f);
        const float conductance = preset.tire_surface_core_conductance / 3.0f;
        const float cooling = (preset.tire_heat_transfer_static + preset.tire_heat_transfer_airflow * fabsf(airspeed)) * (1.0f + 1.5f * water);
        float core_power = PxMax(rolling_power, 0.0f) - 0.1f * cooling * (thermal.core - ambient);
        constexpr int count = tire_thermal::sectors;
        const tire_thermal::footprint patch(rotation);
        const float road_transfer = 40.0f * (1.0f + 3.0f * water) * PxClamp(contact, 0.0f, 1.0f);
        for (int zone = 0; zone < 3; ++zone)
        {
            // Heat exchange and air cooling act on the full circumference. Only
            // contacting sectors exchange heat with the road and receive slip work.
            core_power += conductance * (thermal.surface[zone] - thermal.core);
            float sum = 0.0f;
            for (int i = 0; i < count; ++i)
            {
                const float t = thermal.surface[zone] + thermal.offset[i][zone];
                const float local = 0.9f * (sector_power ? sector_power[i] : 0.0f)
                    + road_transfer * patch.weight(i) * (road - t);
                const float power = local * shares[zone] * count - conductance * (t - thermal.core)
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
