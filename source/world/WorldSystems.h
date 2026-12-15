/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include <string>
#include <unordered_map>
#include <vector>
namespace spartan::math { class Vector3; }
namespace spartan { class Entity; }
namespace spartan::world_systems
{
    struct WildlifePopulation
    {
        int count = 0;
        float radius = 0;
        std::vector<std::string> habitat_tags;
    };

    // Optional world systems, enabled by the world or its companion script.
    // Reset before every load so one world's setup never leaks into the next.
    struct Config
    {
        bool ambient_wildlife   = false;
        std::unordered_map<std::string, WildlifePopulation> wildlife;
        bool ambient_atmosphere = false;
        bool road_details       = false;
        std::string map_title; // nonempty enables the terrain map and navigation HUD
        std::string player_model; // optional compatible player rig, selected before play
        std::string layered_roads_parent;       // splines under this entity get the layered asphalt/paint/shoulder finish
        std::string layered_roads_material_dir; // holds asphalt_track_* and gravel_road_* textures
        std::string layered_roads_material_prefix = "road"; // materials are <prefix>_asphalt, <prefix>_road_paint, <prefix>_road_shoulder
    };

    const Config& GetConfig();
    Config& GetMutableConfig();
    bool ControlWildlife(Entity* entity, float respawn_delay);
    bool GetPlayerEyes(math::Vector3& eyes, math::Vector3& forward);
    void Initialize();
}
