/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "visual/VisualApiReflection.h"
#include "../world/WorldSystems.h"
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

        table["SetMarinePopulation"] = [](const std::string& species, sol::table settings)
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

        table["SetTrafficFleet"] = [](sol::table entries)
        {
            auto& fleet = world_systems::GetMutableConfig().traffic_fleet;
            fleet.clear();
            // Preserve numeric slot order, including repeats used to weight the traffic mix.
            const size_t count = std::min<size_t>(entries.size(), 64);
            for (size_t i = 1; i <= count; ++i)
            {
                const sol::optional<sol::table> entry = entries[i];
                if (!entry) continue;
                const std::string file = entry->get_or("file", std::string{});
                if (!file.ends_with(".car")) continue;
                const auto channel = [&](const char* key) { return std::clamp(entry->get_or(key, 1.0f), 0.0f, 1.0f); };
                fleet.push_back({file, channel("r"), channel("g"), channel("b"), entry->get_or("metallic", false)});
            }
        };

        table["SetBakedRoadTextures"] = [](const std::string& directory)
        {
            world_systems::GetMutableConfig().layered_roads_baked_dir = directory;
        };
    }
}
