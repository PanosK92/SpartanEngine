/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===================
#include "mcp_commands_common.h"
#include "../world/entity.h"
#include <string>
#include <vector>
//==============================

// what the road, spline and district commands share about points, landmarks and obstacles
namespace spartan::mcp_roads
{
    struct RoadObstacle
    {
        math::BoundingBox box;
        std::string name;
        uint64_t entity_id = 0;
    };

    struct SplineChildPlacement
    {
        Entity* entity = nullptr;
        float lateral = 0.0f;
        float height = 0.0f;
        float old_arc = 0.0f;
    };

    bool parse_vector3_list(const std::string& value, std::vector<math::Vector3>& points);
    std::vector<std::string> split_csv_tokens(const std::string& value);
    Entity* resolve_entity_token(const std::string& token, std::string& error);
    bool subtree_render_bounds(Entity* root, math::BoundingBox& out_bounds);
    bool is_landmark_noise(Entity* entity);
    std::string spline_road_receipt(Entity* entity, Spline* spline);
    bool apply_spline_road_properties(Spline* spline, const McpRequest& request, std::string& error, bool apply_defaults);
    bool set_spline_control_points_world(Entity* entity, Spline* spline, const std::vector<math::Vector3>& world_points, bool append, std::string& error);
    bool landmark_approach_point(Entity* landmark, const math::Vector3& from, float standoff, math::Vector3& out_point);
    std::vector<RoadObstacle> collect_road_obstacles(const std::vector<uint64_t>& ignore_ids, float clearance);
    std::vector<math::Vector3> avoid_obstacles_on_path(const std::vector<math::Vector3>& input, const std::vector<RoadObstacle>& obstacles, float clearance);
    std::string flat_points_string(const std::vector<math::Vector3>& points);
    std::vector<SplineChildPlacement> capture_spline_child_placements(Entity* entity, Spline* spline);
    uint32_t apply_spline_child_placements(Spline* spline, const std::vector<SplineChildPlacement>& placements);
}
