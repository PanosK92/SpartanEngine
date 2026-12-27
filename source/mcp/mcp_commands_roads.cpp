/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==========================
#include "pch.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "mcp_commands_roads.h"
#include "mcp_road_layout.h"
#include "../core/progress_tracker.h"
#include "../geometry/mesh.h"
#include "../world/components/light.h"
#include "../world/components/render.h"
#include "../world/components/spline.h"
#include "../world/entity.h"
#include "../world/roads/street_fit.h"
#include "../world/roads/street_snap.h"
#include "../world/world.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
//=====================================

// roads built on splines, routing, joining and dressing them, and the buildings that face them
namespace spartan::mcp_roads
{
    using namespace mcp_common;

    namespace
    {
        std::string command_world_landmarks(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            uint32_t limit = 200;
            if (const std::optional<std::string> limit_arg = get_argument(request, "limit"))
            {
                uint64_t parsed = 0;
                if (!parse_uint64(*limit_arg, parsed) || parsed == 0 || parsed > 1000)
                {
                    return json_error("limit must be between 1 and 1000");
                }
                limit = static_cast<uint32_t>(parsed);
            }

            bool include_tagged = true;
            if (const std::optional<std::string> tagged = get_argument(request, "include_tagged"))
            {
                if (!parse_bool(*tagged, include_tagged))
                {
                    return json_error("invalid include_tagged");
                }
            }

            std::string json = "{\"ok\":true,\"landmarks\":[";
            bool first = true;
            uint32_t count = 0;
            for (Entity* entity : World::GetEntities())
            {
                if (entity == nullptr || count >= limit)
                {
                    continue;
                }

                const bool is_root = entity->GetParent() == nullptr;
                const bool is_tagged = include_tagged && entity->HasTag("landmark");
                if (!is_root && !is_tagged)
                {
                    continue;
                }
                if (is_landmark_noise(entity) && !is_tagged)
                {
                    continue;
                }

                entity->AcquireChildren();
                math::BoundingBox bounds;
                const bool has_bounds = subtree_render_bounds(entity, bounds);
                if (!first)
                {
                    json += ",";
                }
                first = false;
                count++;
                json += "{";
                json += "\"id\":" + json_string(std::to_string(entity->GetObjectId()));
                json += ",\"name\":" + json_string(entity->GetObjectName());
                json += ",\"position\":" + json_vector3(entity->GetPosition());
                json += ",\"child_count\":" + std::to_string(entity->GetChildrenCount());
                json += ",\"is_root\":" + json_bool(is_root);
                json += ",\"tagged_landmark\":" + json_bool(is_tagged);
                if (!entity->GetTags().empty())
                {
                    json += ",\"tags\":" + entity_tags_json(entity);
                }
                if (has_bounds)
                {
                    json += ",\"bounding_box\":" + json_bounding_box(bounds);
                }
                json += "}";
            }
            json += "],\"count\":" + std::to_string(count) + "}";
            return json;
        }

        std::string command_spline_create_road(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("road creation requires edit mode");
            }

            const std::optional<std::string> points_arg = get_argument(request, "points");
            if (!points_arg || points_arg->empty())
            {
                return json_error("missing points");
            }

            std::vector<math::Vector3> world_points;
            if (!parse_vector3_list(*points_arg, world_points) || world_points.size() < 2)
            {
                return json_error("points must be a flat xyz list with at least 2 points");
            }

            Entity* parent = nullptr;
            if (const std::optional<std::string> parent_id = get_argument(request, "parent_id"))
            {
                uint64_t parsed_parent_id = 0;
                if (!parse_uint64(*parent_id, parsed_parent_id))
                {
                    return json_error("invalid parent_id");
                }
                parent = World::GetEntityById(parsed_parent_id);
                if (parent == nullptr)
                {
                    return json_error("parent entity not found");
                }
            }

            Entity* entity = World::CreateEntity();
            if (entity == nullptr)
            {
                return json_error("failed to create entity");
            }

            if (const std::optional<std::string> name = get_argument(request, "name"))
            {
                entity->SetObjectName(*name);
            }
            else
            {
                entity->SetObjectName("spline_road");
            }

            if (parent != nullptr)
            {
                entity->SetParent(parent);
            }

            // place the road root at the first point so local control points stay readable
            entity->SetPosition(world_points[0]);

            Spline* spline = entity->AddComponent<Spline>();
            if (spline == nullptr)
            {
                return json_error("failed to add spline component");
            }

            std::string error;
            if (!apply_spline_road_properties(spline, request, error, true))
            {
                return json_error(error);
            }
            if (!set_spline_control_points_world(entity, spline, world_points, false, error))
            {
                return json_error(error);
            }

            return spline_road_receipt(entity, spline);
        }

        std::string command_spline_reroute(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("spline reroute requires edit mode");
            }

            std::string error;
            Entity* entity = nullptr;
            if (get_argument(request, "id") || get_argument(request, "entity_id"))
            {
                entity = get_entity_from_request(request, error);
            }
            if (entity == nullptr)
            {
                if (const std::optional<std::string> name = get_argument(request, "name"))
                {
                    entity = resolve_entity_token(*name, error);
                }
                else if (const std::optional<std::string> id_as_name = get_argument(request, "id"))
                {
                    entity = resolve_entity_token(*id_as_name, error);
                }
            }
            if (entity == nullptr)
            {
                // last resort: first root named spline_road
                entity = resolve_entity_token("spline_road", error);
            }
            if (entity == nullptr)
            {
                return json_error(error.empty() ? "missing spline id or name" : error);
            }

            Spline* spline = entity->GetComponent<Spline>();
            if (spline == nullptr)
            {
                return json_error("entity does not have a spline component");
            }

            std::vector<math::Vector3> world_points = spline->GetControlPoints();
            if (world_points.size() < 2)
            {
                return json_error("spline needs at least 2 control points");
            }

            if (const std::optional<std::string> from_arg = get_argument(request, "from"))
            {
                Entity* from_entity = resolve_entity_token(*from_arg, error);
                if (from_entity == nullptr)
                {
                    return json_error("from landmark not found: " + *from_arg);
                }
                math::Vector3 approach;
                if (!landmark_approach_point(from_entity, world_points.back(), 16.0f, approach))
                {
                    approach = from_entity->GetPosition();
                }
                world_points.front() = approach;
            }
            if (const std::optional<std::string> to_arg = get_argument(request, "to"))
            {
                Entity* to_entity = resolve_entity_token(*to_arg, error);
                if (to_entity == nullptr)
                {
                    return json_error("to landmark not found: " + *to_arg);
                }
                math::Vector3 approach;
                if (!landmark_approach_point(to_entity, world_points.front(), 16.0f, approach))
                {
                    approach = to_entity->GetPosition();
                }
                world_points.back() = approach;
            }

            if (const std::optional<std::string> via = get_argument(request, "via"))
            {
                std::vector<math::Vector3> via_points;
                if (!parse_vector3_list(*via, via_points))
                {
                    return json_error("via must be a flat xyz list");
                }
                if (!via_points.empty())
                {
                    std::vector<math::Vector3> merged;
                    merged.push_back(world_points.front());
                    merged.insert(merged.end(), via_points.begin(), via_points.end());
                    merged.push_back(world_points.back());
                    world_points = std::move(merged);
                }
            }

            float clearance = 14.0f;
            if (const std::optional<std::string> clearance_arg = get_argument(request, "clearance"))
            {
                if (!parse_float(*clearance_arg, clearance) || clearance < 0.0f || clearance > 200.0f)
                {
                    return json_error("clearance must be between 0 and 200");
                }
            }

            bool keep_children = true;
            if (const std::optional<std::string> keep_arg = get_argument(request, "keep_children"))
            {
                if (!parse_bool(*keep_arg, keep_children))
                {
                    return json_error("invalid keep_children");
                }
            }

            const std::vector<SplineChildPlacement> child_placements = keep_children
                ? capture_spline_child_placements(entity, spline)
                : std::vector<SplineChildPlacement>{};

            const size_t points_before = world_points.size();
            const std::vector<uint64_t> ignore_ids = { entity->GetObjectId() };
            const std::vector<RoadObstacle> obstacles = collect_road_obstacles(ignore_ids, clearance);
            world_points = avoid_obstacles_on_path(world_points, obstacles, clearance);
            world_points = avoid_obstacles_on_path(world_points, obstacles, clearance);

            if (!set_spline_control_points_world(entity, spline, world_points, false, error))
            {
                return json_error(error);
            }

            const uint32_t redistributed = apply_spline_child_placements(spline, child_placements);

            std::string result = spline_road_receipt(entity, spline);
            if (!result.empty() && result.back() == '}')
            {
                result.pop_back();
                result += ",\"clearance\":" + std::to_string(clearance);
                result += ",\"obstacle_count\":" + std::to_string(obstacles.size());
                result += ",\"detour_points_added\":" + std::to_string(world_points.size() > points_before ? world_points.size() - points_before : 0);
                result += ",\"children_redistributed\":" + std::to_string(redistributed);
                result += "}";
            }
            return result;
        }

        std::string command_spline_junction(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("junction edits require edit mode");
            }

            const std::optional<std::string> roads_arg = get_argument(request, "roads");
            if (!roads_arg || roads_arg->empty())
            {
                return json_error("missing roads");
            }

            const std::vector<std::string> tokens = split_csv_tokens(*roads_arg);
            if (tokens.size() < 2)
            {
                return json_error("roads needs at least 2 names or ids");
            }

            struct RoadEnd
            {
                Entity* entity = nullptr;
                Spline* spline = nullptr;
                std::vector<math::Vector3> points;
                std::string name;
            };

            std::vector<RoadEnd> roads;
            roads.reserve(tokens.size());
            for (const std::string& token : tokens)
            {
                std::string resolve_error;
                Entity* entity = resolve_entity_token(token, resolve_error);
                if (entity == nullptr)
                {
                    return json_error("road not found: " + token + (resolve_error.empty() ? "" : (", " + resolve_error)));
                }
                Spline* spline = entity->GetComponent<Spline>();
                if (spline == nullptr)
                {
                    return json_error("entity is not a spline road: " + token);
                }
                std::vector<math::Vector3> points = spline->GetControlPoints();
                if (points.size() < 2)
                {
                    return json_error("road needs at least 2 control points: " + token);
                }
                RoadEnd road;
                road.entity = entity;
                road.spline = spline;
                road.points = std::move(points);
                road.name = entity->GetObjectName();
                roads.push_back(std::move(road));
            }

            math::Vector3 junction;
            bool has_explicit_point = false;
            std::vector<bool> snap_start(roads.size(), false);

            if (const std::optional<std::string> point_arg = get_argument(request, "point"))
            {
                std::vector<math::Vector3> points;
                if (!parse_vector3_list(*point_arg, points) || points.size() != 1)
                {
                    return json_error("point must be a single xyz triple");
                }
                junction = points[0];
                has_explicit_point = true;
                for (size_t i = 0; i < roads.size(); i++)
                {
                    const float dist_start = (roads[i].points.front() - junction).Length();
                    const float dist_end = (roads[i].points.back() - junction).Length();
                    snap_start[i] = dist_start <= dist_end;
                }
            }
            else
            {
                // pick the closest endpoint pair across the first two roads, then fold in the rest
                float best_dist = std::numeric_limits<float>::max();
                bool best_a_start = true;
                bool best_b_start = true;
                const math::Vector3 ends_a[2] = { roads[0].points.front(), roads[0].points.back() };
                const math::Vector3 ends_b[2] = { roads[1].points.front(), roads[1].points.back() };
                for (size_t ia = 0; ia < 2; ia++)
                {
                    for (size_t ib = 0; ib < 2; ib++)
                    {
                        const float dist = (ends_a[ia] - ends_b[ib]).Length();
                        if (dist < best_dist)
                        {
                            best_dist = dist;
                            best_a_start = ia == 0;
                            best_b_start = ib == 0;
                        }
                    }
                }
                snap_start[0] = best_a_start;
                snap_start[1] = best_b_start;

                for (size_t i = 2; i < roads.size(); i++)
                {
                    math::Vector3 seed = math::Vector3::Zero;
                    for (size_t j = 0; j < i; j++)
                    {
                        seed += snap_start[j] ? roads[j].points.front() : roads[j].points.back();
                    }
                    seed = seed / static_cast<float>(i);
                    const float dist_start = (roads[i].points.front() - seed).Length();
                    const float dist_end = (roads[i].points.back() - seed).Length();
                    snap_start[i] = dist_start <= dist_end;
                }

                junction = math::Vector3::Zero;
                for (size_t i = 0; i < roads.size(); i++)
                {
                    junction += snap_start[i] ? roads[i].points.front() : roads[i].points.back();
                }
                junction = junction / static_cast<float>(roads.size());
            }

            std::string json = "{\"ok\":true,\"junction\":{\"x\":" + std::to_string(junction.x) +
                ",\"y\":" + std::to_string(junction.y) +
                ",\"z\":" + std::to_string(junction.z) +
                "},\"explicit_point\":" + json_bool(has_explicit_point) + ",\"roads\":[";

            for (size_t i = 0; i < roads.size(); i++)
            {
                RoadEnd& road = roads[i];
                if (snap_start[i])
                {
                    road.points.front() = junction;
                }
                else
                {
                    road.points.back() = junction;
                }

                std::string error;
                if (!set_spline_control_points_world(road.entity, road.spline, road.points, false, error))
                {
                    return json_error("failed to update " + road.name + ": " + error);
                }

                if (i > 0)
                {
                    json += ",";
                }
                json += "{";
                json += "\"id\":" + json_string(std::to_string(road.entity->GetObjectId()));
                json += ",\"name\":" + json_string(road.name);
                json += ",\"snapped\":" + json_string(snap_start[i] ? "start" : "end");
                json += ",\"point_count\":" + std::to_string(road.spline->GetControlPointCount());
                json += ",\"length\":" + std::to_string(road.spline->GetLength());
                json += "}";
            }

            json += "],\"count\":" + std::to_string(roads.size()) + "}";
            return json;
        }

        void clear_road_decoration(Entity* entity)
        {
            if (entity == nullptr)
            {
                return;
            }

            for (uint32_t pass = 0; pass < 64; pass++)
            {
                entity->AcquireChildren();
                std::vector<Entity*> to_remove;
                for (Entity* child : entity->GetChildren())
                {
                    if (child == nullptr || !World::EntityExists(child))
                    {
                        continue;
                    }
                    const std::string& name = child->GetObjectName();
                    if (name.find("road_light_") == 0 || name.find("road_prop_") == 0)
                    {
                        to_remove.push_back(child);
                    }
                }
                if (to_remove.empty())
                {
                    break;
                }
                for (Entity* child : to_remove)
                {
                    World::RemoveEntity(child);
                }
            }
        }

        // seats buildings against the sidewalk they face, audit reports how far off each one is and apply moves them
        std::string command_street_fit(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            const std::string action = get_argument(request, "action").value_or("audit");
            const bool apply         = action == "apply";
            const bool changes       = action == "changes";
            if (!apply && !changes && action != "audit")
            {
                return json_error("action must be audit, apply or changes");
            }
            if (apply && !is_edit_mode())
            {
                return json_error("street_fit apply requires edit mode");
            }

            const std::vector<std::string> tags = split_csv_tokens(get_argument(request, "tags").value_or(""));

            math::Vector3 center = math::Vector3::Zero;
            float radius         = 1e9f;
            if (const std::optional<std::string> center_arg = get_argument(request, "center"))
            {
                if (!parse_vector3(*center_arg, center))
                {
                    return json_error("invalid center");
                }
                radius = 200.0f;
            }
            if (const std::optional<std::string> radius_arg = get_argument(request, "radius"))
            {
                if (!parse_float(*radius_arg, radius) || radius <= 0.0f)
                {
                    return json_error("invalid radius");
                }
            }

            // the full table goes to a file, a town has hundreds of rows
            std::string output = get_argument(request, "output").value_or("");
            if (!output.empty() && (output.rfind("cache/mcp/", 0) != 0 || output.find("..") != std::string::npos))
            {
                return json_error("output must be inside cache/mcp");
            }

            static constexpr const char* names[] = { "fitted", "partial", "blocked", "behind", "no_street" };
            if (changes)
            {
                // where everything the automatic snap touched stands now, props that went along have the verdict carried
                if (output.empty())
                {
                    return json_error("changes needs an output");
                }
                std::error_code error;
                std::filesystem::create_directories(std::filesystem::path(output).parent_path(), error);
                std::ofstream file(output, std::ios::binary);
                file << "id,name,verdict,x,y,z,qx,qy,qz,qw\n";
                uint32_t rows = 0;
                for (const auto& [id, verdict] : street_snap::changes)
                {
                    Entity* entity = World::GetEntityById(id);
                    if (!entity)
                    {
                        continue;
                    }
                    const math::Vector3 p    = entity->GetPosition();
                    const math::Quaternion q = entity->GetRotation();
                    char row[512];
                    snprintf(row, sizeof(row), "%llu,%s,%s,%.4f,%.4f,%.4f,%.7f,%.7f,%.7f,%.7f\n", static_cast<unsigned long long>(id), entity->GetObjectName().substr(0, 80).c_str(),
                        street_fit::IsBuilding(entity) ? names[static_cast<size_t>(verdict)] : "carried", p.x, p.y, p.z, q.x, q.y, q.z, q.w);
                    file << row;
                    rows++;
                }
                const size_t planted = street_snap::planted.size();
                street_snap::SavePlants();
                return file ? "{\"ok\":true,\"rows\":" + std::to_string(rows) + ",\"plant_prefabs_saved\":" + std::to_string(planted) + ",\"output\":" + json_string(output) + "}" : json_error("could not write " + output);
            }

            const std::vector<street_fit::Result> results = street_fit::Fit(tags, center, radius, apply);
            std::array<uint32_t, 5> counts                = {};
            uint32_t seen                                 = 0;
            uint32_t meeting_before                       = 0;
            uint32_t meeting_after                        = 0;
            uint32_t moved_count                          = 0;
            double gap = 0.0, level = 0.0, angle = 0.0, moved = 0.0, raised = 0.0, slope = 0.0;
            std::ostringstream table;
            table << "id,name,verdict,gap_before,level_before,angle_before,gap_after,gap_far_after,moved,raised,turned,street_rise,x,y,z,qx,qy,qz,qw,street_distance,street_height,street_facing\n";
            for (const street_fit::Result& result : results)
            {
                counts[static_cast<size_t>(result.verdict)]++;
                const float degrees     = atanf(result.before.slope) * math::rad_to_deg;
                const float street_rise = result.before.height_max - result.before.height_min;
                if (result.before.hits)
                {
                    seen++;
                    gap   += result.before.gap;
                    level += fabsf(result.level_error);
                    angle += fabsf(degrees);
                    slope += street_rise;
                    meeting_before += result.before.gap < 0.3f && result.before.gap > -0.3f && fabsf(result.level_error) < 0.15f ? 1 : 0;
                    meeting_after  += result.verdict == street_fit::Verdict::Fitted ? 1 : 0;
                }
                if (result.verdict == street_fit::Verdict::Fitted || result.verdict == street_fit::Verdict::Partial)
                {
                    moved_count++;
                    moved  += result.moved;
                    raised += fabsf(result.raised);
                }
                const math::Vector3& p    = result.pose.position;
                const math::Quaternion& q = result.pose.rotation;
                char row[512];
                snprintf(row, sizeof(row), "%llu,%s,%s,%.3f,%.3f,%.2f,%.3f,%.3f,%.3f,%.3f,%.2f,%.3f,%.4f,%.4f,%.4f,%.7f,%.7f,%.7f,%.7f,%.2f,%.2f,%.2f\n",
                    static_cast<unsigned long long>(result.entity->GetObjectId()), result.entity->GetObjectName().substr(0, 80).c_str(), names[static_cast<size_t>(result.verdict)],
                    result.before.gap, result.level_error, degrees, result.after.gap, result.after.gap_far, result.moved, result.raised, result.turned * math::rad_to_deg, street_rise,
                    p.x, p.y, p.z, q.x, q.y, q.z, q.w, result.street_distance, result.street_height, result.street_facing);
                table << row;
            }
            if (!output.empty())
            {
                std::error_code error;
                std::filesystem::create_directories(std::filesystem::path(output).parent_path(), error);
                std::ofstream file(output, std::ios::binary);
                file << table.str();
                if (!file)
                {
                    return json_error("could not write " + output);
                }
            }

            const double n = std::max(seen, 1u);
            const double m = std::max(moved_count, 1u);
            std::string json = "{\"ok\":true,\"action\":" + json_string(action);
            json += ",\"buildings\":" + std::to_string(results.size());
            for (size_t i = 0; i < counts.size(); i++)
            {
                json += ",\"" + std::string(names[i]) + "\":" + std::to_string(counts[i]);
            }
            json += ",\"facing_a_street\":" + std::to_string(seen);
            json += ",\"meeting_sidewalk_before\":" + std::to_string(meeting_before);
            json += ",\"meeting_sidewalk_after\":" + std::to_string(meeting_after);
            json += ",\"average_before\":{\"gap\":" + json_number(gap / n) + ",\"level_error\":" + json_number(level / n);
            json += ",\"angle\":" + json_number(angle / n) + ",\"street_rise_across_front\":" + json_number(slope / n) + "}";
            json += ",\"average_change\":{\"moved\":" + json_number(moved / m) + ",\"raised\":" + json_number(raised / m) + "}";
            if (!output.empty())
            {
                json += ",\"output\":" + json_string(output);
            }
            return json + "}";
        }

        std::string command_spline_decorate(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("road decoration requires edit mode");
            }

            std::string error;
            Entity* entity = get_entity_from_request(request, error);
            if (entity == nullptr)
            {
                return json_error(error);
            }

            Spline* spline = entity->GetComponent<Spline>();
            if (spline == nullptr)
            {
                return json_error("entity does not have a spline component");
            }

            const float length = spline->GetLength();
            if (length <= 1.0f)
            {
                return json_error("spline has no usable length");
            }

            float spacing = 28.0f;
            if (const std::optional<std::string> spacing_arg = get_argument(request, "spacing"))
            {
                if (!parse_float(*spacing_arg, spacing) || spacing < 5.0f || spacing > 200.0f)
                {
                    return json_error("spacing must be between 5 and 200");
                }
            }

            bool lights = true;
            if (const std::optional<std::string> lights_arg = get_argument(request, "lights"))
            {
                if (!parse_bool(*lights_arg, lights))
                {
                    return json_error("invalid lights");
                }
            }

            bool props = true;
            if (const std::optional<std::string> props_arg = get_argument(request, "props"))
            {
                if (!parse_bool(*props_arg, props))
                {
                    return json_error("invalid props");
                }
            }

            bool sidewalks = true;
            if (const std::optional<std::string> sidewalks_arg = get_argument(request, "sidewalks"))
            {
                if (!parse_bool(*sidewalks_arg, sidewalks))
                {
                    return json_error("invalid sidewalks");
                }
            }

            bool replace = true;
            if (const std::optional<std::string> replace_arg = get_argument(request, "replace"))
            {
                if (!parse_bool(*replace_arg, replace))
                {
                    return json_error("invalid replace");
                }
            }

            if (const std::optional<std::string> road_width = get_argument(request, "road_width"))
            {
                float parsed = 0.0f;
                if (!parse_float(*road_width, parsed) || parsed <= 0.0f)
                {
                    return json_error("invalid road_width");
                }
                spline->SetRoadWidth(parsed);
            }

            if (sidewalks)
            {
                spline->SetSidewalkEnabled(true);
                float sidewalk_width = 2.0f;
                if (const std::optional<std::string> width_arg = get_argument(request, "sidewalk_width"))
                {
                    if (!parse_float(*width_arg, sidewalk_width) || sidewalk_width < 0.0f)
                    {
                        return json_error("invalid sidewalk_width");
                    }
                }
                spline->SetSidewalkWidth(sidewalk_width);
            }

            if (spline->GetMeshEnabled())
            {
                spline->GenerateRoadMesh();
            }

            if (replace)
            {
                clear_road_decoration(entity);
            }

            const float half_width = spline->GetRoadWidth() * 0.5f;
            const float light_lateral = half_width + (spline->GetSidewalkEnabled() ? spline->GetSidewalkWidth() : 0.0f) + 1.2f;
            const float prop_lateral = half_width + 0.6f;
            const uint32_t count = std::max(2u, static_cast<uint32_t>(std::ceil(length / spacing)) + 1u);

            uint32_t light_count = 0;
            uint32_t prop_count = 0;
            for (uint32_t i = 0; i < count; i++)
            {
                const float t = static_cast<float>(i) / static_cast<float>(count - 1);
                const math::Vector3 point = spline->GetPoint(t);
                math::Vector3 tangent = spline->GetTangent(t);
                tangent.y = 0.0f;
                if (tangent.LengthSquared() < 0.0001f)
                {
                    tangent = math::Vector3(1.0f, 0.0f, 0.0f);
                }
                else
                {
                    tangent.Normalize();
                }
                math::Vector3 right = tangent.Cross(math::Vector3::Up);
                if (right.LengthSquared() < 0.0001f)
                {
                    right = math::Vector3(1.0f, 0.0f, 0.0f);
                }
                else
                {
                    right.Normalize();
                }

                const float side = (i % 2 == 0) ? 1.0f : -1.0f;
                if (lights)
                {
                    Entity* pole = World::CreateEntity();
                    pole->SetObjectName("road_light_pole_" + std::to_string(light_count));
                    pole->SetParent(entity);
                    pole->SetPosition(point + right * (light_lateral * side) + math::Vector3(0.0f, 3.0f, 0.0f));
                    pole->SetScale(math::Vector3(0.25f, 6.0f, 0.25f));
                    if (Render* render = pole->AddComponent<Render>())
                    {
                        render->SetMesh(MeshType::Cylinder);
                        render->SetDefaultMaterial();
                    }

                    Entity* lamp = World::CreateEntity();
                    lamp->SetObjectName("road_light_" + std::to_string(light_count));
                    lamp->SetParent(pole);
                    lamp->SetPositionLocal(math::Vector3(0.0f, 0.55f, 0.0f));
                    if (Light* light = lamp->AddComponent<Light>())
                    {
                        light->SetLightType(LightType::Point);
                        light->SetColor(Color(1.0f, 0.92f, 0.78f, 1.0f));
                        light->SetTemperature(3200.0f);
                        light->SetIntensity(8500.0f);
                        light->SetRange(30.0f);
                        light->SetFlag(LightFlags::Shadows, true);
                        light->SetDrawDistance(60.0f);
                        light->SetShadowDistance(45.0f);
                    }
                    light_count++;
                }

                if (props && i > 0 && i + 1 < count && (i % 2 == 1))
                {
                    Entity* barrier = World::CreateEntity();
                    barrier->SetObjectName("road_prop_barrier_" + std::to_string(prop_count));
                    barrier->SetParent(entity);
                    barrier->SetPosition(point + right * (prop_lateral * -side) + math::Vector3(0.0f, 0.4f, 0.0f));
                    barrier->SetScale(math::Vector3(0.35f, 0.8f, 1.6f));
                    barrier->SetRotation(math::Quaternion::FromLookRotation(tangent, math::Vector3::Up));
                    if (Render* render = barrier->AddComponent<Render>())
                    {
                        render->SetMesh(MeshType::Cube);
                        render->SetDefaultMaterial();
                    }
                    prop_count++;
                }
            }

            std::string json = "{\"ok\":true";
            json += ",\"entity\":" + entity_to_json_compact(entity);
            json += ",\"length\":" + std::to_string(length);
            json += ",\"spacing\":" + std::to_string(spacing);
            json += ",\"lights\":" + std::to_string(light_count);
            json += ",\"props\":" + std::to_string(prop_count);
            json += ",\"sidewalks\":" + json_bool(spline->GetSidewalkEnabled());
            json += ",\"road_width\":" + std::to_string(spline->GetRoadWidth());
            json += "}";
            return json;
        }
    }

    std::string command_spline_connect(const McpRequest& request)
    {
        if (ProgressTracker::IsLoading())
        {
            return json_error("world is loading");
        }
        if (!is_edit_mode())
        {
            return json_error("road creation requires edit mode");
        }

        const std::optional<std::string> landmarks_arg = get_argument(request, "landmarks");
        if (!landmarks_arg || landmarks_arg->empty())
        {
            return json_error("missing landmarks");
        }

        const std::vector<std::string> tokens = split_csv_tokens(*landmarks_arg);
        if (tokens.size() < 2)
        {
            return json_error("landmarks needs at least 2 names or ids");
        }

        struct LandmarkStop
        {
            Entity* entity = nullptr;
            std::string name;
            uint64_t id = 0;
            math::Vector3 position;
        };

        std::vector<LandmarkStop> stops;
        stops.reserve(tokens.size());
        for (const std::string& token : tokens)
        {
            std::string resolve_error;
            Entity* landmark = resolve_entity_token(token, resolve_error);
            if (landmark == nullptr)
            {
                return json_error("landmark not found: " + token + (resolve_error.empty() ? "" : (", " + resolve_error)));
            }
            LandmarkStop stop;
            stop.entity = landmark;
            stop.name = landmark->GetObjectName();
            stop.id = landmark->GetObjectId();
            stop.position = landmark->GetPosition();
            stops.push_back(std::move(stop));
        }

        bool avoid_obstacles = true;
        if (const std::optional<std::string> avoid_arg = get_argument(request, "avoid_obstacles"))
        {
            if (!parse_bool(*avoid_arg, avoid_obstacles))
            {
                return json_error("invalid avoid_obstacles");
            }
        }

        float clearance = 12.0f;
        if (const std::optional<std::string> clearance_arg = get_argument(request, "clearance"))
        {
            if (!parse_float(*clearance_arg, clearance) || clearance < 0.0f || clearance > 200.0f)
            {
                return json_error("clearance must be between 0 and 200");
            }
        }

        float standoff = clearance + 4.0f;
        if (const std::optional<std::string> standoff_arg = get_argument(request, "standoff"))
        {
            if (!parse_float(*standoff_arg, standoff) || standoff < 0.0f || standoff > 200.0f)
            {
                return json_error("standoff must be between 0 and 200");
            }
        }

        // approach district edges, never aim at landmark centers (that drives through runways/yards)
        std::vector<math::Vector3> world_points;
        std::vector<std::string> resolved_names;
        world_points.reserve(stops.size());
        resolved_names.reserve(stops.size());
        for (size_t i = 0; i < stops.size(); i++)
        {
            math::Vector3 toward = stops[i].position;
            if (i + 1 < stops.size())
            {
                toward = stops[i + 1].position;
            }
            else if (i > 0)
            {
                toward = stops[i - 1].position;
            }

            math::Vector3 approach;
            if (!landmark_approach_point(stops[i].entity, toward, standoff, approach))
            {
                approach = stops[i].position;
            }
            world_points.push_back(approach);
            resolved_names.push_back(stops[i].name);
        }

        if (const std::optional<std::string> via = get_argument(request, "via"))
        {
            std::vector<math::Vector3> via_points;
            if (!parse_vector3_list(*via, via_points))
            {
                return json_error("via must be a flat xyz list");
            }
            if (world_points.size() >= 2 && !via_points.empty())
            {
                std::vector<math::Vector3> merged;
                merged.push_back(world_points.front());
                merged.insert(merged.end(), via_points.begin(), via_points.end());
                for (size_t i = 1; i < world_points.size(); i++)
                {
                    merged.push_back(world_points[i]);
                }
                world_points = std::move(merged);
            }
        }

        const size_t points_before_avoid = world_points.size();
        uint32_t obstacle_count = 0;
        if (avoid_obstacles)
        {
            // include destination districts as obstacles so paths skirt them instead of crossing
            const std::vector<uint64_t> ignore_ids;
            const std::vector<RoadObstacle> obstacles = collect_road_obstacles(ignore_ids, clearance);
            obstacle_count = static_cast<uint32_t>(obstacles.size());
            world_points = avoid_obstacles_on_path(world_points, obstacles, clearance);
        }

        McpRequest create_request = request;
        create_request.arguments["points"] = flat_points_string(world_points);
        if (!get_argument(create_request, "name"))
        {
            std::string auto_name = "road";
            for (const std::string& name : resolved_names)
            {
                auto_name += "_";
                auto_name += name;
            }
            create_request.arguments["name"] = auto_name;
        }

        std::string result = command_spline_create_road(create_request);
        if (result.find("\"ok\":true") == std::string::npos)
        {
            return result;
        }

        if (!result.empty() && result.back() == '}')
        {
            result.pop_back();
            result += ",\"landmarks\":[";
            for (size_t i = 0; i < resolved_names.size(); i++)
            {
                if (i > 0)
                {
                    result += ",";
                }
                result += json_string(resolved_names[i]);
            }
            result += "],\"avoid_obstacles\":" + json_bool(avoid_obstacles);
            result += ",\"clearance\":" + std::to_string(clearance);
            result += ",\"standoff\":" + std::to_string(standoff);
            result += ",\"obstacle_count\":" + std::to_string(obstacle_count);
            result += ",\"detour_points_added\":" + std::to_string(world_points.size() > points_before_avoid ? world_points.size() - points_before_avoid : 0);
            result += "}";
        }
        return result;
    }

    void Register()
    {
        RegisterMcpCommand("spline_create_road", command_spline_create_road);
        RegisterMcpCommand("spline_reroute", command_spline_reroute);
        RegisterMcpCommand("spline_connect", command_spline_connect);
        RegisterMcpCommand("spline_junction", command_spline_junction);
        RegisterMcpCommand("spline_decorate", command_spline_decorate);
        RegisterMcpCommand("street_fit", command_street_fit);
        RegisterMcpCommand("world_landmarks", command_world_landmarks);
    }
}
