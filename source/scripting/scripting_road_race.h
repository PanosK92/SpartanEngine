/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "visual/visual_api_reflection.h"
#include "../world/roads/road_race.h"
#include "../world/world_systems.h"
#include "../world/entity.h"

namespace spartan::scripting
{
    inline void register_road_race(visual::table& race)
    {
        race["SetCourseMargins"] = &road_race::SetCourseMargins;
        race["AddEditorOption"]  = [](const std::string& tag, const std::string& label, bool circuits_only)
        {
            if (!tag.empty() && !label.empty())
                world_systems::GetMutableConfig().course_options.push_back({tag, label, circuits_only});
        };
        race["GetStartCar"]      = &road_race::GetStartCar;
        race["HoldInput"]        = &road_race::HoldInput;
        race["GetEventInfo"]     = &road_race::GetEventInfo;
        race["CreateMarker"]     = &road_race::CreateMarker;
        race["GetGate"]          = &road_race::GetGate;
        race["Sample"]           = &road_race::Sample;
        race["Recover"]          = &road_race::Recover;
        race["Leave"]            = &road_race::Leave;
        race["GetCourse"] = [](lua_State* state, Entity* course) -> luau::Value
        {
            std::vector<math::Vector3> centers;
            bool closed = false;
            const float length = road_race::GetCourse(course, 160, centers, closed);
            if (length <= 0) return luau::Value{};
            auto points = luau::create_table(state, static_cast<int>(centers.size()), 0);
            for (size_t i = 0; i < centers.size(); ++i) points.set(static_cast<int>(i + 1), centers[i]);
            return luau::create_table_with(state, "length", length, "closed", closed, "points", points);
        };
        race["Begin"] = [](Entity* course, const luau::Table& options, const luau::Table& grid)
        {
            road_race::Settings settings;
            settings.laps                = options.get_or("laps", 1);
            settings.countdown           = options.get_or("countdown", 0.f);
            settings.min_length          = options.get_or("min_length", 0.f);
            settings.gate_spacing        = options.get_or("gate_spacing", 0.f);
            settings.min_grid_half_width = options.get_or("min_grid_half_width", 0.f);
            settings.closure_radius      = options.get_or("closure_radius", 0.f);
            settings.closure_length      = options.get_or("closure_length", 0.f);
            settings.closure_seconds     = options.get_or("closure_seconds", 0.f);
            settings.rain                = options.get_or("rain", -1.f);
            settings.wetness             = options.get_or("wetness", 0.f);
            settings.puddles             = options.get_or("puddles", 0.f);
            for (size_t i = 1; i <= grid.size(); ++i)
            {
                const auto row = grid.get<std::optional<luau::Table>>(i);
                if (!row) return false;
                auto& entry    = settings.grid.emplace_back();
                entry.setback  = row->get_or("setback", 0.f);
                entry.lateral  = row->get_or("lateral", 0.f);
                entry.model    = row->get_or("model", std::string{});
                entry.paint    = row->get<std::optional<math::Vector3>>("paint").value_or(math::Vector3(1.f, 1.f, 1.f));
                auto& ai       = entry.driver;
                const std::string difficulty = row->get_or("difficulty", std::string{});
                if (!difficulty.empty() && !AiDifficultyFromString(difficulty, ai.difficulty))
                    return false;
                ai.skill        = row->get_or("skill", AiDifficultyDefaultSkill(ai.difficulty));
                ai.aggression   = row->get_or("aggression", AiDifficultyDefaultAggression(ai.difficulty));
                ai.max_speed    = row->get_or("max_speed", AiDriverSettings{}.max_speed);
                ai.launch_delay = row->get_or("launch_delay", 0.f);
                ai.learning     = row->get_or("learning", true);
            }
            return road_race::Begin(course, settings);
        };
        race["GetStatus"] = [](lua_State* state) -> luau::Value
        {
            road_race::Status status;
            if (!road_race::GetStatus(status)) return luau::Value{};
            return luau::create_table_with(state,
                "phase", status.phase, "name", status.name, "detail", status.detail,
                "clock", status.clock, "time", status.time, "start", status.start, "finish", status.finish,
                "place", status.place, "drivers", status.drivers, "lap", status.lap, "laps", status.laps,
                "gate", status.gate, "gates", status.gates, "bearing", status.bearing, "distance", status.distance);
        };
    }
}
