/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==========================
#include "pch.h"
#include "mcp_commands_common.h"
#include "mcp_road_layout.h"
#include "../world/components/camera.h"
#include "../world/components/light.h"
#include "../world/components/render.h"
#include "../world/components/spline.h"
#include "../world/entity.h"
#include "../world/world.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
//=====================================

// the geometry behind the road commands, turning requests into points that go around what already stands there
namespace spartan::mcp_roads
{
    using namespace mcp_common;

    namespace
    {
        math::Vector3 world_to_local_point(Entity* entity, const math::Vector3& world_position)
        {
            if (entity == nullptr)
            {
                return world_position;
            }
            return entity->GetMatrix().Inverted() * world_position;
        }

        void clear_spline_control_points(Entity* entity)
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
                    if (child->GetObjectName().find("spline_point_") == 0)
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
                    World::RemoveEntityImmediate(child);
                }
            }
        }

        math::BoundingBox expand_box_xz(const math::BoundingBox& box, float clearance)
        {
            math::Vector3 min = box.GetMin();
            math::Vector3 max = box.GetMax();
            min.x -= clearance;
            min.z -= clearance;
            max.x += clearance;
            max.z += clearance;
            return math::BoundingBox(min, max);
        }

        bool point_in_box_xz(const math::Vector3& point, const math::BoundingBox& box)
        {
            return point.x >= box.GetMin().x && point.x <= box.GetMax().x &&
                   point.z >= box.GetMin().z && point.z <= box.GetMax().z;
        }

        math::Vector3 approach_point_outside_box(const math::Vector3& from, const math::BoundingBox& box, float standoff, float y)
        {
            const math::Vector3 min = box.GetMin();
            const math::Vector3 max = box.GetMax();
            const math::Vector3 center((min.x + max.x) * 0.5f, y, (min.z + max.z) * 0.5f);
            math::Vector3 dir = from - center;
            dir.y = 0.0f;
            if (dir.LengthSquared() < 0.0001f)
            {
                dir = math::Vector3(1.0f, 0.0f, 0.0f);
            }
            else
            {
                dir.Normalize();
            }

            // pick the face the approach comes from, then stand off outside that face
            const float half_x = (max.x - min.x) * 0.5f;
            const float half_z = (max.z - min.z) * 0.5f;
            math::Vector3 approach = center;
            if (std::fabs(dir.x) * half_z >= std::fabs(dir.z) * half_x)
            {
                approach.x = center.x + dir.x * (half_x + standoff);
                approach.z = std::clamp(from.z, min.z, max.z);
            }
            else
            {
                approach.z = center.z + dir.z * (half_z + standoff);
                approach.x = std::clamp(from.x, min.x, max.x);
            }
            approach.y = y;

            // if still inside due to clamp, push fully outside on the dominant axis
            if (point_in_box_xz(approach, box))
            {
                approach = center + dir * (std::max(half_x, half_z) + standoff);
                approach.y = y;
            }
            return approach;
        }

        bool segment_intersects_box_xz(const math::Vector3& a, const math::Vector3& b, const math::BoundingBox& box)
        {
            if (point_in_box_xz(a, box) || point_in_box_xz(b, box))
            {
                return true;
            }

            const float min_x = box.GetMin().x;
            const float max_x = box.GetMax().x;
            const float min_z = box.GetMin().z;
            const float max_z = box.GetMax().z;
            const math::Vector3 corners[4] = {
                { min_x, 0.0f, min_z },
                { max_x, 0.0f, min_z },
                { max_x, 0.0f, max_z },
                { min_x, 0.0f, max_z },
            };

            auto orient = [](const math::Vector3& p, const math::Vector3& q, const math::Vector3& r)
            {
                const float value = (q.z - p.z) * (r.x - q.x) - (q.x - p.x) * (r.z - q.z);
                if (std::fabs(value) < 0.0001f)
                {
                    return 0;
                }
                return value > 0.0f ? 1 : 2;
            };
            auto on_segment = [](const math::Vector3& p, const math::Vector3& q, const math::Vector3& r)
            {
                return q.x <= std::max(p.x, r.x) && q.x >= std::min(p.x, r.x) &&
                       q.z <= std::max(p.z, r.z) && q.z >= std::min(p.z, r.z);
            };
            auto segments_intersect = [&](const math::Vector3& p1, const math::Vector3& q1, const math::Vector3& p2, const math::Vector3& q2)
            {
                const int o1 = orient(p1, q1, p2);
                const int o2 = orient(p1, q1, q2);
                const int o3 = orient(p2, q2, p1);
                const int o4 = orient(p2, q2, q1);
                if (o1 != o2 && o3 != o4)
                {
                    return true;
                }
                if (o1 == 0 && on_segment(p1, p2, q1))
                {
                    return true;
                }
                if (o2 == 0 && on_segment(p1, q2, q1))
                {
                    return true;
                }
                if (o3 == 0 && on_segment(p2, p1, q2))
                {
                    return true;
                }
                if (o4 == 0 && on_segment(p2, q1, q2))
                {
                    return true;
                }
                return false;
            };

            for (uint32_t i = 0; i < 4; i++)
            {
                if (segments_intersect(a, b, corners[i], corners[(i + 1) % 4]))
                {
                    return true;
                }
            }
            return false;
        }

        bool segment_blocked(const math::Vector3& a, const math::Vector3& b, const std::vector<RoadObstacle>& obstacles)
        {
            for (const RoadObstacle& obstacle : obstacles)
            {
                if (segment_intersects_box_xz(a, b, obstacle.box))
                {
                    return true;
                }
            }
            return false;
        }

        bool find_detour_point(const math::Vector3& a, const math::Vector3& b, const std::vector<RoadObstacle>& obstacles, float clearance, math::Vector3& out_point)
        {
            math::Vector3 delta = b - a;
            delta.y = 0.0f;
            const float length = delta.Length();
            if (length < 0.1f)
            {
                return false;
            }

            const math::Vector3 dir = delta / length;
            const math::Vector3 perp(-dir.z, 0.0f, dir.x);
            const math::Vector3 mid((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, (a.z + b.z) * 0.5f);

            float max_extent = clearance * 8.0f;
            for (const RoadObstacle& obstacle : obstacles)
            {
                if (!segment_intersects_box_xz(a, b, obstacle.box))
                {
                    continue;
                }
                const math::Vector3 size = obstacle.box.GetMax() - obstacle.box.GetMin();
                max_extent = std::max(max_extent, std::max(size.x, size.z) * 0.75f + clearance);
            }

            const float offsets[10] = {
                clearance * 1.5f, -clearance * 1.5f,
                clearance * 3.0f, -clearance * 3.0f,
                clearance * 5.0f, -clearance * 5.0f,
                max_extent * 0.5f, -max_extent * 0.5f,
                max_extent, -max_extent
            };

            for (float offset : offsets)
            {
                math::Vector3 candidate = mid + perp * offset;
                candidate.y = mid.y;
                if (!segment_blocked(a, candidate, obstacles) && !segment_blocked(candidate, b, obstacles))
                {
                    out_point = candidate;
                    return true;
                }
            }

            // fall back to expanded box corners of the first blocking obstacle
            for (const RoadObstacle& obstacle : obstacles)
            {
                if (!segment_intersects_box_xz(a, b, obstacle.box))
                {
                    continue;
                }

                const math::Vector3 min = obstacle.box.GetMin();
                const math::Vector3 max = obstacle.box.GetMax();
                const float pad = std::max(clearance, 4.0f);
                const math::Vector3 corners[8] = {
                    { min.x - pad, mid.y, min.z - pad },
                    { max.x + pad, mid.y, min.z - pad },
                    { max.x + pad, mid.y, max.z + pad },
                    { min.x - pad, mid.y, max.z + pad },
                    { min.x - pad, mid.y, (min.z + max.z) * 0.5f },
                    { max.x + pad, mid.y, (min.z + max.z) * 0.5f },
                    { (min.x + max.x) * 0.5f, mid.y, min.z - pad },
                    { (min.x + max.x) * 0.5f, mid.y, max.z + pad },
                };

                float best_score = std::numeric_limits<float>::max();
                bool found = false;
                for (const math::Vector3& corner : corners)
                {
                    if (segment_blocked(a, corner, obstacles) || segment_blocked(corner, b, obstacles))
                    {
                        continue;
                    }
                    const float score = (corner - a).Length() + (b - corner).Length();
                    if (score < best_score)
                    {
                        best_score = score;
                        out_point = corner;
                        found = true;
                    }
                }
                if (found)
                {
                    return true;
                }
            }
            return false;
        }
    }

    bool parse_vector3_list(const std::string& value, std::vector<math::Vector3>& points)
    {
        std::vector<float> values;
        std::stringstream stream(value);
        std::string part;
        while (std::getline(stream, part, ','))
        {
            float parsed = 0.0f;
            if (!parse_float(part, parsed))
            {
                return false;
            }
            values.emplace_back(parsed);
        }

        if (values.empty() || (values.size() % 3) != 0)
        {
            return false;
        }

        points.clear();
        points.reserve(values.size() / 3);
        for (size_t i = 0; i + 2 < values.size(); i += 3)
        {
            const math::Vector3 point(values[i], values[i + 1], values[i + 2]);
            if (!point.IsFinite())
            {
                return false;
            }
            points.emplace_back(point);
        }
        return !points.empty();
    }

    std::vector<std::string> split_csv_tokens(const std::string& value)
    {
        std::vector<std::string> tokens;
        std::stringstream stream(value);
        std::string part;
        while (std::getline(stream, part, ','))
        {
            // trim spaces
            size_t start = 0;
            while (start < part.size() && std::isspace(static_cast<unsigned char>(part[start])))
            {
                start++;
            }
            size_t end = part.size();
            while (end > start && std::isspace(static_cast<unsigned char>(part[end - 1])))
            {
                end--;
            }
            if (end > start)
            {
                tokens.emplace_back(part.substr(start, end - start));
            }
        }
        return tokens;
    }

    Entity* resolve_entity_token(const std::string& token, std::string& error)
    {
        uint64_t id = 0;
        if (parse_uint64(token, id))
        {
            Entity* entity = World::GetEntityById(id);
            if (entity == nullptr)
            {
                error = "entity id not found";
                return nullptr;
            }
            return entity;
        }

        Entity* entity = find_entity_by_name_unique(token, true, error);
        if (entity != nullptr)
        {
            return entity;
        }
        return find_entity_by_name_unique(token, false, error);
    }

    bool subtree_render_bounds(Entity* root, math::BoundingBox& out_bounds)
    {
        bool has_bounds = false;
        out_bounds = math::BoundingBox::Zero;
        if (root == nullptr)
        {
            return false;
        }

        std::vector<Entity*> entities;
        entities.push_back(root);
        root->GetDescendants(&entities);
        for (Entity* entity : entities)
        {
            if (entity == nullptr)
            {
                continue;
            }
            if (Render* render = entity->GetComponent<Render>())
            {
                const math::BoundingBox& box = render->GetBoundingBox();
                if (box.GetMin().IsFinite() && box.GetMax().IsFinite() && box.GetSize().LengthSquared() > 0.0f)
                {
                    if (!has_bounds)
                    {
                        out_bounds = box;
                        has_bounds = true;
                    }
                    else
                    {
                        out_bounds.Merge(box);
                    }
                }
            }
        }
        return has_bounds;
    }

    bool is_landmark_noise(Entity* entity)
    {
        if (entity == nullptr)
        {
            return true;
        }

        const std::string name = to_lower_copy(entity->GetObjectName());
        if (
            name == "ground" || name == "default_ground" || name == "sun" || name == "directional_light" ||
            name == "camera" || name == "editor_camera" || name == "sky" || name.empty()
        )
        {
            return true;
        }
        if (entity->GetComponent<Camera>() != nullptr && entity->GetParent() == nullptr && entity->GetChildrenCount() == 0)
        {
            return true;
        }
        if (entity->GetComponent<Light>() != nullptr && entity->GetParent() == nullptr && entity->GetChildrenCount() == 0)
        {
            // bare root lights are not city landmarks
            if (name.find("light") != std::string::npos || name.find("sun") != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    std::string spline_road_receipt(Entity* entity, Spline* spline)
    {
        std::string json = "{\"ok\":true";
        json += ",\"entity\":" + entity_to_json_compact(entity);
        json += ",\"point_count\":" + std::to_string(spline->GetControlPointCount());
        json += ",\"length\":" + std::to_string(spline->GetLength());
        json += ",\"road_width\":" + std::to_string(spline->GetRoadWidth());
        json += ",\"curve_alpha\":" + std::to_string(spline->GetCurveAlpha());
        json += ",\"profile\":" + json_string(spline_profile_to_name(spline->GetProfile()));
        json += ",\"conform_to_terrain\":" + json_bool(spline->GetConformToTerrain());
        json += ",\"grade_limit_enabled\":" + json_bool(spline->GetGradeLimitEnabled());
        json += ",\"max_grade_degrees\":" + std::to_string(spline->GetMaxGradeDegrees());
        json += ",\"max_cut\":" + std::to_string(spline->GetMaxCut());
        json += ",\"carve_terrain\":" + json_bool(spline->GetCarveTerrain());
        json += ",\"closed_loop\":" + json_bool(spline->GetClosedLoop());
        json += ",\"mesh_enabled\":" + json_bool(spline->GetMeshEnabled());
        json += "}";
        return json;
    }

    bool apply_spline_road_properties(Spline* spline, const McpRequest& request, std::string& error, bool apply_defaults)
    {
        if (const std::optional<std::string> profile = get_argument(request, "profile"))
        {
            const std::optional<SplineProfile> parsed = spline_profile_from_name(*profile);
            if (!parsed)
            {
                error = "invalid profile";
                return false;
            }
            spline->SetProfile(*parsed);
        }
        else if (apply_defaults)
        {
            spline->SetProfile(SplineProfile::Road);
        }

        if (const std::optional<std::string> road_width = get_argument(request, "road_width"))
        {
            float parsed = 0.0f;
            if (!parse_float(*road_width, parsed) || parsed <= 0.0f)
            {
                error = "invalid road_width";
                return false;
            }
            spline->SetRoadWidth(parsed);
        }

        if (const std::optional<std::string> curve_alpha = get_argument(request, "curve_alpha"))
        {
            float parsed = 0.0f;
            if (!parse_float(*curve_alpha, parsed) || parsed < 0.0f || parsed > 1.0f)
            {
                error = "invalid curve_alpha";
                return false;
            }
            spline->SetCurveAlpha(parsed);
        }

        if (const std::optional<std::string> conform_to_terrain = get_argument(request, "conform_to_terrain"))
        {
            bool conform = true;
            if (!parse_bool(*conform_to_terrain, conform))
            {
                error = "invalid conform_to_terrain";
                return false;
            }
            spline->SetConformToTerrain(conform);
        }
        else if (apply_defaults)
        {
            spline->SetConformToTerrain(true);
        }

        if (const std::optional<std::string> closed = get_argument(request, "closed_loop"))
        {
            bool closed_loop = false;
            if (!parse_bool(*closed, closed_loop))
            {
                error = "invalid closed_loop";
                return false;
            }
            spline->SetClosedLoop(closed_loop);
        }
        else if (apply_defaults)
        {
            spline->SetClosedLoop(false);
        }

        if (const std::optional<std::string> mesh = get_argument(request, "mesh_enabled"))
        {
            bool mesh_enabled = true;
            if (!parse_bool(*mesh, mesh_enabled))
            {
                error = "invalid mesh_enabled";
                return false;
            }
            spline->SetMeshEnabled(mesh_enabled);
        }
        else if (apply_defaults)
        {
            spline->SetMeshEnabled(true);
        }

        if (const std::optional<std::string> sidewalk = get_argument(request, "sidewalk_enabled"))
        {
            bool sidewalk_enabled = false;
            if (!parse_bool(*sidewalk, sidewalk_enabled))
            {
                error = "invalid sidewalk_enabled";
                return false;
            }
            spline->SetSidewalkEnabled(sidewalk_enabled);
        }

        if (const std::optional<std::string> sidewalk_width = get_argument(request, "sidewalk_width"))
        {
            float parsed = 0.0f;
            if (!parse_float(*sidewalk_width, parsed) || parsed < 0.0f)
            {
                error = "invalid sidewalk_width";
                return false;
            }
            spline->SetSidewalkWidth(parsed);
            if (parsed > 0.0f)
            {
                spline->SetSidewalkEnabled(true);
            }
        }

        if (const std::optional<std::string> grade_limit = get_argument(request, "grade_limit_enabled"))
        {
            bool enabled = true;
            if (!parse_bool(*grade_limit, enabled))
            {
                error = "invalid grade_limit_enabled";
                return false;
            }
            spline->SetGradeLimitEnabled(enabled);
        }

        if (const std::optional<std::string> max_grade = get_argument(request, "max_grade_degrees"))
        {
            float parsed = 0.0f;
            if (!parse_float(*max_grade, parsed) || parsed <= 0.0f || parsed > 60.0f)
            {
                error = "invalid max_grade_degrees";
                return false;
            }
            spline->SetMaxGradeDegrees(parsed);
        }

        if (const std::optional<std::string> max_cut = get_argument(request, "max_cut"))
        {
            float parsed = 0.0f;
            if (!parse_float(*max_cut, parsed) || parsed < 0.0f)
            {
                error = "invalid max_cut";
                return false;
            }
            spline->SetMaxCut(parsed);
        }

        if (const std::optional<std::string> smoothing = get_argument(request, "grade_smoothing"))
        {
            float parsed = 0.0f;
            if (!parse_float(*smoothing, parsed) || parsed < 0.0f || parsed > 1.0f)
            {
                error = "invalid grade_smoothing";
                return false;
            }
            spline->SetGradeSmoothing(parsed);
        }

        if (const std::optional<std::string> length = get_argument(request, "smoothing_length"))
        {
            float parsed = 0.0f;
            if (!parse_float(*length, parsed) || parsed < 0.0f)
            {
                error = "invalid smoothing_length";
                return false;
            }
            spline->SetSmoothingLength(parsed);
        }

        if (const std::optional<std::string> embankment = get_argument(request, "embankment_enabled"))
        {
            bool enabled = true;
            if (!parse_bool(*embankment, enabled))
            {
                error = "invalid embankment_enabled";
                return false;
            }
            spline->SetEmbankmentEnabled(enabled);
        }

        if (const std::optional<std::string> bank_slope = get_argument(request, "embankment_slope_degrees"))
        {
            float parsed = 0.0f;
            if (!parse_float(*bank_slope, parsed) || parsed < 5.0f || parsed > 89.0f)
            {
                error = "invalid embankment_slope_degrees";
                return false;
            }
            spline->SetEmbankmentSlopeDegrees(parsed);
        }

        if (const std::optional<std::string> bank_height = get_argument(request, "embankment_max_height"))
        {
            float parsed = 0.0f;
            if (!parse_float(*bank_height, parsed) || parsed < 0.0f)
            {
                error = "invalid embankment_max_height";
                return false;
            }
            spline->SetEmbankmentMaxHeight(parsed);
        }

        if (const std::optional<std::string> carve = get_argument(request, "carve_terrain"))
        {
            bool enabled = true;
            if (!parse_bool(*carve, enabled))
            {
                error = "invalid carve_terrain";
                return false;
            }
            spline->SetCarveTerrain(enabled);
        }

        if (const std::optional<std::string> bed_drop = get_argument(request, "carve_bed_drop"))
        {
            float parsed = 0.0f;
            if (!parse_float(*bed_drop, parsed) || parsed < 0.0f || parsed > 5.0f)
            {
                error = "invalid carve_bed_drop";
                return false;
            }
            spline->SetCarveBedDrop(parsed);
        }

        if (const std::optional<std::string> fill_slope = get_argument(request, "carve_fill_slope_degrees"))
        {
            float parsed = 0.0f;
            if (!parse_float(*fill_slope, parsed) || parsed < 5.0f || parsed > 85.0f)
            {
                error = "invalid carve_fill_slope_degrees";
                return false;
            }
            spline->SetCarveFillSlopeDegrees(parsed);
        }

        if (const std::optional<std::string> cut_slope = get_argument(request, "carve_cut_slope_degrees"))
        {
            float parsed = 0.0f;
            if (!parse_float(*cut_slope, parsed) || parsed < 5.0f || parsed > 85.0f)
            {
                error = "invalid carve_cut_slope_degrees";
                return false;
            }
            spline->SetCarveCutSlopeDegrees(parsed);
        }

        if (const std::optional<std::string> shoulder = get_argument(request, "carve_max_shoulder"))
        {
            float parsed = 0.0f;
            if (!parse_float(*shoulder, parsed) || parsed < 0.0f)
            {
                error = "invalid carve_max_shoulder";
                return false;
            }
            spline->SetCarveMaxShoulder(parsed);
        }

        return true;
    }

    bool set_spline_control_points_world(Entity* entity, Spline* spline, const std::vector<math::Vector3>& world_points, bool append, std::string& error)
    {
        if (entity == nullptr || spline == nullptr)
        {
            error = "missing spline entity";
            return false;
        }
        if (world_points.size() < 2 && !append)
        {
            error = "need at least 2 control points";
            return false;
        }
        if (world_points.empty())
        {
            error = "missing control points";
            return false;
        }

        if (!append)
        {
            clear_spline_control_points(entity);
        }

        for (const math::Vector3& world_point : world_points)
        {
            spline->AddControlPoint(world_to_local_point(entity, world_point));
        }

        if (spline->GetControlPointCount() < 2)
        {
            error = "need at least 2 control points";
            return false;
        }

        if (spline->GetMeshEnabled())
        {
            spline->GenerateRoadMesh();
        }
        return true;
    }

    bool landmark_approach_point(Entity* landmark, const math::Vector3& from, float standoff, math::Vector3& out_point)
    {
        if (landmark == nullptr)
        {
            return false;
        }

        math::BoundingBox bounds;
        if (!subtree_render_bounds(landmark, bounds))
        {
            out_point = landmark->GetPosition();
            return true;
        }

        const math::Vector3 size = bounds.GetSize();
        // tiny landmarks can use their origin; districts must be approached at the edge
        if (size.x < 8.0f && size.z < 8.0f)
        {
            out_point = landmark->GetPosition();
            return true;
        }

        out_point = approach_point_outside_box(from, bounds, standoff, landmark->GetPosition().y);
        return true;
    }

    std::vector<RoadObstacle> collect_road_obstacles(const std::vector<uint64_t>& ignore_ids, float clearance)
    {
        std::vector<RoadObstacle> obstacles;
        auto is_ignored = [&](uint64_t id)
        {
            for (uint64_t ignore_id : ignore_ids)
            {
                if (id == ignore_id)
                {
                    return true;
                }
            }
            return false;
        };

        for (Entity* entity : World::GetEntities())
        {
            if (entity == nullptr || entity->GetParent() != nullptr)
            {
                continue;
            }
            if (is_landmark_noise(entity) || is_ignored(entity->GetObjectId()))
            {
                continue;
            }

            math::BoundingBox bounds;
            if (Spline* spline = entity->GetComponent<Spline>())
            {
                // other roads are obstacles too, use control point span so we do not cross them
                const std::vector<math::Vector3> points = spline->GetControlPoints();
                if (points.size() < 2)
                {
                    continue;
                }
                bounds = math::BoundingBox(points.data(), static_cast<uint32_t>(points.size()));
                math::Vector3 min = bounds.GetMin();
                math::Vector3 max = bounds.GetMax();
                const float half_width = std::max(2.0f, spline->GetRoadWidth() * 0.5f + clearance * 0.25f);
                min.x -= half_width;
                min.z -= half_width;
                max.x += half_width;
                max.z += half_width;
                min.y -= 2.0f;
                max.y += 2.0f;
                bounds = math::BoundingBox(min, max);
            }
            else if (!subtree_render_bounds(entity, bounds))
            {
                continue;
            }

            const math::Vector3 size = bounds.GetSize();
            if (size.x < 4.0f && size.z < 4.0f)
            {
                continue;
            }
            if (size.x > 5000.0f || size.z > 5000.0f)
            {
                continue;
            }

            RoadObstacle obstacle;
            obstacle.box = expand_box_xz(bounds, clearance);
            obstacle.name = entity->GetObjectName();
            obstacle.entity_id = entity->GetObjectId();
            obstacles.push_back(obstacle);
        }
        return obstacles;
    }

    std::vector<math::Vector3> avoid_obstacles_on_path(const std::vector<math::Vector3>& input, const std::vector<RoadObstacle>& obstacles, float clearance)
    {
        if (input.size() < 2 || obstacles.empty())
        {
            return input;
        }

        std::vector<math::Vector3> path = input;
        for (uint32_t pass = 0; pass < 6; pass++)
        {
            bool changed = false;
            std::vector<math::Vector3> next;
            next.reserve(path.size() * 2);
            next.push_back(path.front());
            for (size_t i = 0; i + 1 < path.size(); i++)
            {
                const math::Vector3& a = next.back();
                const math::Vector3& b = path[i + 1];
                if (segment_blocked(a, b, obstacles))
                {
                    math::Vector3 detour;
                    if (find_detour_point(a, b, obstacles, clearance, detour))
                    {
                        next.push_back(detour);
                        changed = true;
                    }
                }
                next.push_back(b);
            }
            path = std::move(next);
            if (!changed)
            {
                break;
            }
        }
        return path;
    }

    std::string flat_points_string(const std::vector<math::Vector3>& points)
    {
        std::string flat;
        for (size_t i = 0; i < points.size(); i++)
        {
            if (i > 0)
            {
                flat += ",";
            }
            flat += std::to_string(points[i].x) + "," + std::to_string(points[i].y) + "," + std::to_string(points[i].z);
        }
        return flat;
    }

    std::vector<SplineChildPlacement> capture_spline_child_placements(Entity* entity, Spline* spline)
    {
        std::vector<SplineChildPlacement> placements;
        if (entity == nullptr || spline == nullptr || spline->GetLength() <= 0.1f)
        {
            return placements;
        }

        const uint32_t sample_count = 512;
        std::vector<math::Vector3> samples(sample_count + 1);
        std::vector<float> arc_lengths(sample_count + 1, 0.0f);
        for (uint32_t i = 0; i <= sample_count; i++)
        {
            samples[i] = spline->GetPoint(static_cast<float>(i) / static_cast<float>(sample_count));
            if (i > 0)
            {
                arc_lengths[i] = arc_lengths[i - 1] + samples[i].Distance(samples[i - 1]);
            }
        }
        auto closest_index = [&](const math::Vector3& position)
        {
            uint32_t best = 0;
            float best_dist = std::numeric_limits<float>::max();
            for (uint32_t i = 0; i <= sample_count; i++)
            {
                const float dist = samples[i].Distance(position);
                if (dist < best_dist)
                {
                    best_dist = dist;
                    best = i;
                }
            }
            return best;
        };

        auto already_captured = [&](Entity* candidate)
        {
            for (const SplineChildPlacement& placement : placements)
            {
                if (placement.entity == candidate)
                {
                    return true;
                }
            }
            return false;
        };

        auto add_placement = [&](Entity* child)
        {
            if (child == nullptr || !World::EntityExists(child) || already_captured(child))
            {
                return;
            }
            const math::Vector3 position = child->GetPosition();
            const uint32_t index = closest_index(position);
            const float t = static_cast<float>(index) / static_cast<float>(sample_count);
            const math::Vector3 point = samples[index];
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

            SplineChildPlacement placement;
            placement.entity = child;
            placement.lateral = right.Dot(position - point);
            placement.height = position.y - point.y;
            placement.old_arc = arc_lengths[index];
            placements.push_back(placement);
        };

        // 1) every direct child except control points (poles carry nested lights)
        entity->AcquireChildren();
        for (Entity* child : entity->GetChildren())
        {
            if (child == nullptr)
            {
                continue;
            }
            if (child->GetObjectName().find("spline_point_") == 0)
            {
                continue;
            }
            add_placement(child);
        }

        // 2) reclaim road furniture near the current path, and stranded road_* furniture left behind by earlier edits
        const float grab_radius = std::max(18.0f, spline->GetRoadWidth() * 2.0f + 8.0f);
        for (Entity* candidate : World::GetEntities())
        {
            if (candidate == nullptr || candidate == entity || !World::EntityExists(candidate))
            {
                continue;
            }
            if (candidate->GetParent() == entity)
            {
                continue;
            }

            Entity* root = candidate;
            while (root->GetParent() != nullptr)
            {
                root = root->GetParent();
            }
            if (root != entity && root->GetComponent<Spline>() != nullptr)
            {
                continue;
            }
            if (root != candidate && root != entity)
            {
                const std::string root_name = to_lower_copy(root->GetObjectName());
                if (root->HasTag("landmark") || root->HasTag("district") ||
                    root_name.find("gas") != std::string::npos || root_name.find("dock") != std::string::npos ||
                    root_name.find("airway") != std::string::npos || root_name.find("market") != std::string::npos ||
                    root_name.find("downtown") != std::string::npos || root_name.find("park") != std::string::npos ||
                    root_name.find("industrial") != std::string::npos || root_name.find("residential") != std::string::npos)
                {
                    continue;
                }
            }

            const std::string name = to_lower_copy(candidate->GetObjectName());
            const bool is_road_named =
                name.find("road_light") != std::string::npos ||
                name.find("road_prop") != std::string::npos ||
                name.find("street_light") != std::string::npos || name.find("streetlight") != std::string::npos;
            const bool looks_like_furniture =
                is_road_named ||
                candidate->GetComponent<Camera>() != nullptr ||
                (candidate->GetComponent<Light>() != nullptr && (name.find("light") != std::string::npos || name.find("pole") != std::string::npos)) ||
                (name.find("pole") != std::string::npos && name.find("light") != std::string::npos) ||
                name.find("camera") != std::string::npos;
            if (!looks_like_furniture)
            {
                continue;
            }

            const uint32_t index = closest_index(candidate->GetPosition());
            const float distance = samples[index].Distance(candidate->GetPosition());
            // named road furniture is reclaimed even if stranded far from the new path
            if (!is_road_named && distance > grab_radius)
            {
                continue;
            }

            Entity* move_root = candidate;
            if (candidate->GetParent() != nullptr && candidate->GetParent() != entity)
            {
                Entity* parent = candidate->GetParent();
                const std::string parent_name = to_lower_copy(parent->GetObjectName());
                if (parent->GetComponent<Render>() != nullptr || parent_name.find("pole") != std::string::npos ||
                    parent_name.find("road_light") != std::string::npos)
                {
                    move_root = parent;
                }
            }
            if (move_root->GetParent() != entity)
            {
                move_root->SetParent(entity);
            }
            add_placement(move_root);
        }

        std::sort(placements.begin(), placements.end(), [](const SplineChildPlacement& a, const SplineChildPlacement& b)
        {
            return a.old_arc < b.old_arc;
        });
        return placements;
    }

    uint32_t apply_spline_child_placements(Spline* spline, const std::vector<SplineChildPlacement>& placements)
    {
        if (spline == nullptr || placements.empty())
        {
            return 0;
        }

        const float length = spline->GetLength();
        if (length <= 0.1f)
        {
            return 0;
        }

        const float step = spline->GetClosedLoop()
            ? length / static_cast<float>(placements.size())
            : (placements.size() == 1 ? length * 0.5f : length / static_cast<float>(placements.size() - 1));

        uint32_t moved = 0;
        for (size_t i = 0; i < placements.size(); i++)
        {
            Entity* target = placements[i].entity;
            if (target == nullptr || !World::EntityExists(target))
            {
                continue;
            }
            const float new_distance = placements.size() == 1 ? step : static_cast<float>(i) * step;
            const float new_t = spline->GetTAtDistance(new_distance, 32);
            const math::Vector3 new_point = spline->GetPoint(new_t);
            math::Vector3 new_tangent = spline->GetTangent(new_t);
            new_tangent.y = 0.0f;
            if (new_tangent.LengthSquared() < 0.0001f)
            {
                new_tangent = math::Vector3(1.0f, 0.0f, 0.0f);
            }
            else
            {
                new_tangent.Normalize();
            }
            math::Vector3 new_right = new_tangent.Cross(math::Vector3::Up);
            if (new_right.LengthSquared() < 0.0001f)
            {
                new_right = math::Vector3(1.0f, 0.0f, 0.0f);
            }
            else
            {
                new_right.Normalize();
            }
            target->SetPosition(new_point + new_right * placements[i].lateral + math::Vector3::Up * placements[i].height);
            target->SetRotation(math::Quaternion::FromLookRotation(new_tangent, math::Vector3::Up));
            moved++;
        }
        return moved;
    }
}
