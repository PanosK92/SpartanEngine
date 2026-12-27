/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "visual/visual_api_reflection.h"
#include "../world/world_systems.h"
#include <algorithm>
#include <cmath>

namespace spartan::scripting
{
    // Companion scripts supply plain data before world preparation. Workers never call into Lua.
    inline void register_environment_rules(visual::table& table)
    {
        table["SetTreeWood"] = [](const std::string& fragment, float strength, float stiffness, float density, float anchorage)
        {
            for (float value : {strength, stiffness, density, anchorage})
                if (!std::isfinite(value) || value <= 0.0f) return;
            auto& rules = world_systems::GetMutableConfig().tree_wood_rules;
            for (auto& rule : rules)
            {
                if (rule.name_fragment != fragment) continue;
                rule.wood = {strength, stiffness, density, anchorage};
                return;
            }
            rules.push_back({fragment, {strength, stiffness, density, anchorage}});
        };

        table["SetMarinePopulation"] = [](const std::string& species, luau::Table settings)
        {
            world_systems::MarinePopulation rule;
            rule.asset = settings.get_or("asset", std::string(species));
            if (rule.asset.empty() || rule.asset.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
                return;
            rule.coastal_groups = std::clamp(settings.get_or("coastal", 0), 0, 12);
            rule.ocean_groups = std::clamp(settings.get_or("ocean", 0), 0, 12);
            rule.max_depth = std::max(0.0f, settings.get_or("max_depth", 0.0f));
            rule.radius = std::max(0.0f, settings.get_or("radius", 0.0f));
            rule.habitat_tag = settings.get_or("tag", std::string{});
            world_systems::GetMutableConfig().marine_populations[species] = std::move(rule);
        };

        table["SetTrafficRules"] = [](luau::Table settings)
        {
            world_systems::TrafficRules rules;
            rules.directory = settings.get_or("directory", std::string{});
            if (!rules.directory.empty() && rules.directory.back() != '/') rules.directory += '/';
            auto number = [&](const char* name, float fallback, float maximum)
            {
                const float value = settings.get_or(name, float(fallback));
                return std::isfinite(value) && value > 0 ? std::min(value, maximum) : fallback;
            };
            rules.arterial_width = number("arterial_width", rules.arterial_width, 50);
            rules.minimum_arm = number("minimum_arm", rules.minimum_arm, 200);
            rules.green = number("green", rules.green, 180);
            rules.amber = number("amber", rules.amber, 10);
            rules.clearance = number("all_red", rules.clearance, 10);
            rules.stop_hold = number("stop_hold", rules.stop_hold, 5);
            rules.signal_t = std::clamp(settings.get_or("signal_t", 3), 0, 4);
            rules.signal_cross = std::clamp(settings.get_or("signal_cross", 1), 0, 5);
            rules.car_spacing = number("car_spacing", rules.car_spacing, 100000);
            rules.bodies = std::clamp(settings.get_or("bodies", 0), 0, 256);
            world_systems::GetMutableConfig().traffic_rules = std::move(rules);
        };

        table["SetStreetLamps"] = [](luau::Table settings)
        {
            world_systems::StreetLamps rules;
            rules.prefab = settings.get_or("prefab", std::string{});
            auto number = [&](const char* name, float fallback, float minimum, float maximum)
            {
                const float value = settings.get_or(name, float(fallback));
                return std::isfinite(value) ? std::clamp(value, minimum, maximum) : fallback;
            };
            rules.spacing = number("spacing", rules.spacing, 10, 200);
            rules.both_sides_width = number("both_sides_width", rules.both_sides_width, 0, 100);
            rules.country_spacing = number("country_spacing", rules.country_spacing, 0, 400);
            rules.country_width = number("country_width", rules.country_width, 0, 100);
            rules.lights = std::clamp(settings.get_or("lights", 256), 0, 4096);
            world_systems::GetMutableConfig().street_lamps = std::move(rules);
        };

        table["SetTrafficFleet"] = [](luau::Table entries)
        {
            auto& fleet = world_systems::GetMutableConfig().traffic_fleet;
            fleet.clear();
            // Preserve numeric slot order, including repeats used to weight the traffic mix.
            const size_t count = std::min<size_t>(entries.size(), 64);
            for (size_t i = 1; i <= count; ++i)
            {
                const auto entry = entries.get<std::optional<luau::Table>>(i);
                if (!entry) continue;
                const std::string file = entry->get_or("file", std::string{});
                if (!file.ends_with(".car")) continue;
                const auto channel = [&](const char* key) { return std::clamp(entry->get_or(key, 1.0f), 0.0f, 1.0f); };
                fleet.push_back({file, channel("r"), channel("g"), channel("b"), entry->get_or("metallic", false), {}});
                if (const auto indicators = entry->get<std::optional<luau::Table>>("indicators"))
                {
                    const auto lens = [&](const char* name) -> world_systems::TrafficLens
                    {
                        const auto values = indicators->get<std::optional<luau::Table>>(name);
                        if (!values || values->size() != 5) return {};
                        const float x = values->get_or(1, 0.0f), y = values->get_or(2, 0.0f), z = values->get_or(3, 0.0f);
                        const float w = values->get_or(4, 0.0f), h = values->get_or(5, 0.0f);
                        if (!(x > 0 && x < 5 && std::abs(y) < 5 && std::abs(z) < 20 && w > 0 && w < 2 && h > 0 && h < 2)) return {};
                        return {x, y, z, w, h};
                    };
                    fleet.back().indicators = {lens("front"), lens("rear"), lens("side")};
                }
            }
        };

        table["SetBakedRoadTextures"] = [](const std::string& directory)
        {
            world_systems::GetMutableConfig().layered_roads_baked_dir = directory;
        };
    }
}
