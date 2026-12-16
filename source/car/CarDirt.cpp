/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "CarDirt.h"
#include "CarRain.h"
#include "../world/Entity.h"
#include "../commands/console/ConsoleCommands.h"
#include <algorithm>

using namespace std;
using namespace spartan::math;

namespace spartan
{
    namespace
    {
        float soil_target     = 0.0f;
        float scrape_amount   = 0.0f;
        bool soil_requested   = false;
        bool scrape_requested = false;

        TConsoleVar<float> cvar_dirt("car.dirt", 0.0f, "soils the occupied car in place as if driven off road, 0 washes it, 1 a long session, -1 shows the shelter and -2 the edges the dirt reads",
            [](const CVarVariant& value)
            {
                soil_target    = std::get<float>(value);
                soil_requested = true;
            });
        TConsoleVar<float> cvar_dirt_moisture("car.dirt_moisture", 0.5f, "what car.dirt soils with, 0 dry dust to 1 wet slurry");
        TConsoleVar<float> cvar_scratch("car.scratch", 0.0f, "sideswipes the right flank of the occupied car in place, 0 repairs the paint, 1 a hard scrape along a wall with a gouge to the steel",
            [](const CVarVariant& value)
            {
                scrape_amount    = std::get<float>(value);
                scrape_requested = true;
            });

        // Keep the previous packet alive while the render thread consumes it.
        array<array<SurfaceDirtCommand, SurfaceWater::dirt_commands_max>, 2> dirt_packets;
        uint32_t packet_index  = 0;
        uint32_t command_count = 0;
        uint32_t rain_version  = ~0u;
        uint32_t dirt_version  = 0;
        uint32_t wear_version  = 0;
        float dirt_clock       = 0.0f;
        bool has_dirt          = false;
        bool has_wear          = false;

        // Matches the command selector in car_dirt.hlsl.
        enum class Action { Dust = 1, Scrape = 2, Soil = 3, Sideswipe = 4, Spray = 5 };

        bool affects_wear(Action kind)
        {
            return kind == Action::Scrape || kind == Action::Sideswipe;
        }

        // The car wash UI and telemetry only need whole-car values. Estimate the
        // fraction affected by each event without keeping a second surface map.
        struct Estimates
        {
            float texels = 1.0f;
            float area   = 1.0f;
            float dirt   = 0.0f;
            float cut    = 0.0f;
            float steel  = 0.0f;

            void deposit(float covered_texels)
            {
                dirt += min(1.0f, covered_texels / texels) * (1.0f - dirt);
            }

            void scratch(float length, float width, float depth)
            {
                const float fraction = min(1.0f, length * 2.0f * width / area);
                cut += (1.0f - cut) * fraction;
                // A groove tapers toward the edges, only its centre reaches steel.
                const float threshold = 0.85f / max(0.85f, depth);
                const float deep = sqrtf(max(0.0f, 1.0f - threshold * threshold));
                steel += (1.0f - steel) * fraction * deep;
            }
        };
        Estimates estimate;

        void submit(Action kind, const Vector3& origin, const Vector3& normal, float amount, const Vector3& velocity, float moisture, const Vector3& color, float grain)
        {
            SP_ASSERT(command_count < SurfaceWater::dirt_commands_max);
            if (command_count < SurfaceWater::dirt_commands_max)
            {
                dirt_packets[packet_index][command_count++] = {
                    Vector4(origin, static_cast<float>(kind)), Vector4(normal, amount), Vector4(velocity, moisture), Vector4(color, grain)
                };
                if (affects_wear(kind))
                    has_wear = true;
                else
                    has_dirt = true;
            }
        }

        // A repair and a wash may occur independently during a physics frame.
        // Only cancel earlier actions that would reapply the cleared layer.
        void clear_layer(bool wear)
        {
            auto& list = dirt_packets[packet_index];
            const auto end = remove_if(list.begin(), list.begin() + command_count, [wear](const SurfaceDirtCommand& command)
            {
                return wear == affects_wear(static_cast<Action>(command.position.w));
            });
            command_count = static_cast<uint32_t>(end - list.begin());
            if (wear)
            {
                estimate.cut = estimate.steel = 0.0f;
                has_wear = false;
                ++wear_version;
            }
            else
            {
                estimate.dirt = 0.0f;
                has_dirt = false;
                ++dirt_version;
            }
        }
    }

    void CarDirt::Spray(Entity* root, const Vector3& origin, const Vector3& normal, float width, const Vector3& velocity, const Deposit& d, float count)
    {
        if (!root || root != CarRain::GetBakedRoot() || !IsActive() || count <= 0.0f)
            return;

        const Quaternion local = root->GetRotation().Inverse();
        submit(Action::Spray, local * (origin - root->GetPosition()), local * normal * width, count, local * velocity, d.moisture, d.color, d.coarseness);
        // A fraction of the launches reach a panel. Wet clumps spread farther.
        estimate.deposit(count * 0.25f * (4.0f + 18.0f * d.moisture));
    }

    void CarDirt::Dust(Entity* root, const Vector3& contact, const Vector3& velocity, const Deposit& d, float grains)
    {
        if (!root || root != CarRain::GetBakedRoot() || !IsActive() || grains <= 0.0f)
            return;

        const Quaternion local = root->GetRotation().Inverse();
        const Vector3 travel = velocity.LengthSquared() > 1.0f ? (local * velocity).Normalized() : Vector3::Zero;
        submit(Action::Dust, local * (contact - root->GetPosition()), Vector3::Zero, grains, travel, d.moisture, d.color, d.coarseness);
        // Mirror the GPU sample budget, with the mean settling probability.
        estimate.deposit(0.1f * min(0.022f * grains, 0.15f * 1024.0f));
    }

    void CarDirt::Scrape(Entity* root, const Vector3& position, const Vector3& normal, const Vector3& slide, float severity, float length)
    {
        if (!root || root != CarRain::GetBakedRoot() || !IsActive() || severity <= 0.0f || length <= 0.0f)
            return;

        const Quaternion local = root->GetRotation().Inverse();
        const Vector3 n = local * normal;
        const Vector3 heading = slide.LengthSquared() < 1e-6f ? n.Cross(fabsf(n.y) < 0.9f ? Vector3::Up : Vector3::Right) : local * slide;
        const float width = 0.003f + 0.03f * severity;
        const float depth = 0.2f + 0.9f * severity;
        submit(Action::Scrape, local * (position - root->GetPosition()), n, depth, heading.Normalized(), length, Vector3::Zero, width);
        estimate.scratch(length, width, depth);
    }

    void CarDirt::FillSurfaceWater(SurfaceWater& water)
    {
        if (rain_version != water.version)
        {
            Release();
            rain_version = water.version;
        }
        if (!water.active || water.paint.empty())
        {
            command_count = 0;
            return;
        }

        estimate.texels = static_cast<float>(water.paint.size());
        estimate.area   = estimate.texels * water.texel_size * water.texel_size;
        dirt_clock     += water.delta_time;
        if (soil_requested)
        {
            soil_requested = false;
            Wash();
            if (soil_target != 0.0f)
            {
                water.soil_body = true;
                const float moisture = clamp(cvar_dirt_moisture.GetValue(), 0.0f, 1.0f);
                submit(Action::Soil, Vector3::Zero, Vector3::Zero, soil_target, Vector3::Zero, moisture, Deposit().color, 0.5f);
                estimate.dirt = (0.12f + 0.13f * moisture) * min(fabsf(soil_target), 1.0f);
            }
        }
        if (scrape_requested)
        {
            scrape_requested = false;
            if (scrape_amount <= 0.0f)
            {
                clear_layer(true);
            }
            else
            {
                const float amount = min(scrape_amount, 2.0f);
                submit(Action::Sideswipe, Vector3::Zero, Vector3::Right, amount, Vector3::Backward, 0.0f, Vector3::Zero, 0.0f);
                estimate.scratch(2.0f + floorf(5.0f * amount), 0.003f + 0.009f * amount, 0.15f + 0.3f * amount);
                if (amount >= 0.5f)
                    estimate.scratch(0.35f, 0.012f, 1.5f * amount);
            }
        }

        if (estimate.dirt > 0.0f && water.delta_time > 0.0f)
        {
            const float rain = water.rain * water.exposure;
            const float speed = water.air.Length();
            const float scour = 0.0012f * max(0.0f, speed * 0.6f - 5.0f);
            const float wash = 0.0004f * rain * (water_drops::rain_fall_speed + speed);
            estimate.dirt *= expf(-water.delta_time * (0.25f * scour * (1.0f - rain) + wash));
        }

        water.dirt_active   = true;
        water.dirt_dirty    = has_dirt || has_wear;
        water.dirt_version  = dirt_version;
        water.wear_version  = wear_version;
        water.dirt_clock    = dirt_clock;
        water.dirt_commands = { dirt_packets[packet_index].data(), command_count };
        packet_index ^= 1u;
        command_count = 0;
    }

    void CarDirt::Clear()
    {
        if (has_dirt || has_wear)
        {
            clear_layer(false);
            clear_layer(true);
        }
    }

    void CarDirt::Wash()
    {
        clear_layer(false);
    }

    void CarDirt::Release()
    {
        command_count = 0;
        rain_version = ~0u;
        dirt_clock = 0.0f;
        estimate = {};
        has_dirt = has_wear = false;
        ++dirt_version;
        ++wear_version;
    }

    bool CarDirt::IsActive()
    {
        return CarRain::IsActive() && rain_version == CarRain::GetVersion();
    }

    float CarDirt::GetCoverage()
    {
        return estimate.dirt;
    }

    float CarDirt::GetDamage(float depth)
    {
        return depth >= 0.85f ? estimate.steel : estimate.cut;
    }
}
