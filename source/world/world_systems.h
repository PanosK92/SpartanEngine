/*
Copyright(c) 2015-2027 Panos Karabelas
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

    struct MarinePopulation
    {
        std::string asset;
        int coastal_groups = 0;
        int ocean_groups = 0;
        float max_depth = 0;
        float radius = 0;
        std::string habitat_tag;
    };

    struct TrafficLens
    {
        float x = 0, y = 0, z = 0, width = 0, height = 0;
        bool operator==(const TrafficLens&) const = default;
    };

    struct TrafficIndicators
    {
        TrafficLens front, rear, side;
        bool operator==(const TrafficIndicators&) const = default;
    };

    struct TrafficVehicle
    {
        std::string file;
        float red, green, blue;
        bool metallic;
        TrafficIndicators indicators;
    };

    struct TrafficRules
    {
        std::string directory; // empty for worlds without roadside controls
        float arterial_width = 12.0f;
        float minimum_arm = 20.0f;
        float green = 16.0f;
        float amber = 3.0f;
        float clearance = 2.0f;
        float stop_hold = 1.0f;
        int signal_t = 3;
        int signal_cross = 1;
        float car_spacing = 120; // metres of lane for each car of the world, see traffic/traffic_population.h
        int bodies = 0; // models for the cars nearest to the viewer, 0 leaves it to the car count of the traffic component
    };

    // Lamps along every road, see roads/street_lamps.h.
    struct StreetLamps
    {
        std::string prefab; // empty for worlds without them
        float spacing          = 30.0f;
        float both_sides_width = 10.0f; // roads this wide have a row on each side, the rest alternate
        float country_spacing  = 0.0f;  // along the roads between towns, 0 leaves them dark
        float country_width    = 7.0f;  // a narrower road out of town is a lane or a track and stays dark
        int lights             = 256;   // real lights shared by the nearest lamps
    };

    // Green wood fallback for worlds without tree material overrides.
    struct TreeWood
    {
        float strength  = 45.0e6f; // modulus of rupture, Pa
        float stiffness = 8.0e9f;  // modulus of elasticity, Pa
        float density   = 850.0f;  // kg/m^3
        float anchorage = 145.0f;  // root turning moment per kg of stem, N m/kg
    };

    struct TreeWoodRule
    {
        std::string name_fragment;
        TreeWood wood;
    };

    struct CourseOption
    {
        std::string tag;
        std::string label;
        bool circuits_only;
    };

    // A script's photo mode over the paused game: what stays alive for the picture and how its motion is exposed.
    struct PhotoMode
    {
        enum class Blur : uint8_t
        {
            Off,
            Wheels,   // only what spins
            Tracking, // the camera travels with the player's car, the world streaks past
            Tripod    // the camera stands still, whatever moves streaks
        };

        bool open           = false;
        bool driver_visible = true;
        Blur blur           = Blur::Off;
        float shutter       = 1.0f / 60.0f; // seconds
    };

    // Optional world systems, enabled by the world or its companion script.
    // Reset before every load so one world's setup never leaks into the next.
    struct Config
    {
        bool ambient_wildlife   = false;
        std::unordered_map<std::string, WildlifePopulation> wildlife;
        std::unordered_map<std::string, MarinePopulation> marine_populations;
        std::vector<TrafficVehicle> traffic_fleet;
        TrafficRules traffic_rules;
        StreetLamps street_lamps;
        std::vector<TreeWoodRule> tree_wood_rules;
        std::vector<CourseOption> course_options;
        bool ambient_atmosphere = false;
        bool road_details       = false;
        bool driver_hud         = true; // off when the world's scripts draw their own gauges
        PhotoMode photo;
        std::string map_title; // optional display name exposed to the world script
        std::string watermark_text;
        std::string player_model; // optional compatible player rig, selected before play
        std::string layered_roads_parent;       // splines under this entity get the layered asphalt/paint/shoulder finish
        std::string layered_roads_material_dir; // holds asphalt_track_* and gravel_road_* textures
        std::string layered_roads_baked_dir; // optional separate location for the deck and paint maps
        std::string layered_roads_material_prefix = "road"; // materials are <prefix>_asphalt, <prefix>_road_paint, <prefix>_road_shoulder
    };

    const Config& GetConfig();
    Config& GetMutableConfig();
    inline std::string GetPlayerModel()
    {
        const auto& path = GetConfig().player_model;
        return path.empty() ? "models/human_male/human_male.gltf" : path;
    }
    bool ControlWildlife(Entity* entity, float respawn_delay);
    bool GetPlayerEyes(math::Vector3& eyes, math::Vector3& forward);
    Entity* GetPlayerBody(); // the visible rig on foot or at the wheel, null while there is none
    void Initialize();
}
