/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===================================
#include "pch.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "mcp_road_layout.h"
#include "../core/progress_tracker.h"
#include "../world/components/camera.h"
#include "../world/components/spline.h"
#include "../world/components/spline_follower.h"
#include "../world/entity.h"
#include "../world/world.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
//==============================================

// reading splines, moving their points and spreading entities along them
namespace spartan::mcp_splines
{
    using namespace mcp_common;
    using namespace mcp_roads;

    namespace
    {
        std::string command_spline_query(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            Entity* entity = nullptr;
            if (get_argument(request, "id"))
            {
                std::string error;
                entity = get_entity_from_request(request, error);
                if (entity == nullptr)
                {
                    return json_error(error);
                }
            }
            else
            {
                // no id given, prefer the spline that has followers, fall back to any spline
                Entity* any_spline = nullptr;
                for (Entity* candidate : World::GetEntities())
                {
                    if (SplineFollower* follower = candidate->GetComponent<SplineFollower>())
                    {
                        if (Entity* followed = World::GetEntityById(follower->GetSplineEntityId()))
                        {
                            entity = followed;
                            break;
                        }
                    }
                    if (!any_spline && candidate->GetComponent<Spline>())
                    {
                        any_spline = candidate;
                    }
                }
                if (entity == nullptr)
                {
                    entity = any_spline;
                }
                if (entity == nullptr)
                {
                    return json_error("no spline entity in the world, pass id to pick one");
                }
            }

            Spline* spline = entity->GetComponent<Spline>();
            if (spline == nullptr)
            {
                return json_error("entity does not have a spline component");
            }

            const float length = spline->GetLength();

            std::string json = "{\"ok\":true";
            json += ",\"id\":" + json_string(std::to_string(entity->GetObjectId()));
            json += ",\"name\":" + json_string(entity->GetObjectName());
            json += ",\"length\":" + std::to_string(length);
            json += ",\"closed_loop\":" + json_bool(spline->GetClosedLoop());

            // Audit the generated surface, not the authoring spline above the terrain.
            const auto& road_frames = spline->GetRoadFrames();
            double max_span = 0.0, max_grade = 0.0, max_grade_step = 0.0, max_curvature = 0.0;
            double previous_grade = 0.0, previous_span = 0.0;
            for (size_t i = 1; i < road_frames.size(); ++i)
            {
                const auto a = entity->GetMatrix() * road_frames[i - 1].position;
                const auto b = entity->GetMatrix() * road_frames[i].position;
                const double dx = b.x - a.x, dz = b.z - a.z;
                const double span = std::sqrt(dx * dx + dz * dz);
                if (span < 0.001) continue;
                const double grade = (b.y - a.y) / span;
                max_span = std::max(max_span, span);
                max_grade = std::max(max_grade, std::abs(grade));
                if (previous_span > 0.0)
                {
                    max_grade_step = std::max(max_grade_step, std::abs(std::atan(grade) - std::atan(previous_grade)) * 180.0 / 3.141592653589793);
                    max_curvature = std::max(max_curvature, std::abs(grade - previous_grade) / ((span + previous_span) * 0.5));
                }
                previous_grade = grade;
                previous_span = span;
            }
            json += ",\"road_surface\":{\"frame_count\":" + std::to_string(road_frames.size());
            json += ",\"max_segment_metres\":" + std::to_string(max_span);
            json += ",\"max_grade\":" + std::to_string(max_grade);
            json += ",\"max_grade_change_degrees\":" + std::to_string(max_grade_step);
            json += ",\"max_vertical_curvature\":" + std::to_string(max_curvature) + "}";

            const std::vector<math::Vector3> control_points = spline->GetControlPoints();
            json += ",\"control_points\":[";
            for (size_t i = 0; i < control_points.size(); i++)
            {
                if (i > 0)
                {
                    json += ",";
                }
                json += json_vector3(control_points[i]);
            }
            json += "]";

            // every follower that is set to follow this spline, travel time makes camera cut math trivial
            float follower_speed = 0.0f;
            json += ",\"followers\":[";
            bool first = true;
            for (Entity* candidate : World::GetEntities())
            {
                SplineFollower* follower = candidate->GetComponent<SplineFollower>();
                if (!follower || follower->GetSplineEntityId() != entity->GetObjectId())
                {
                    continue;
                }
                if (follower_speed == 0.0f)
                {
                    follower_speed = follower->GetSpeed();
                }
                if (!first)
                {
                    json += ",";
                }
                first = false;
                json += "{\"id\":" + json_string(std::to_string(candidate->GetObjectId()));
                json += ",\"name\":" + json_string(candidate->GetObjectName());
                json += ",\"speed\":" + std::to_string(follower->GetSpeed());
                json += ",\"follow_mode\":" + json_string(spline_follow_mode_to_name(follower->GetFollowMode()));
                json += ",\"align_to_spline\":" + json_bool(follower->GetAlignToSpline());
                json += ",\"flip_forward\":" + json_bool(follower->GetFlipForward());
                json += ",\"progress\":" + std::to_string(follower->GetProgress());
                json += ",\"position\":" + json_vector3(candidate->GetPosition());
                json += ",\"travel_time_seconds\":" + (follower->GetSpeed() > 0.0f ? std::to_string(length / follower->GetSpeed()) : std::string("null"));
                json += "}";
            }
            json += "]";

            // targets to project onto the spline, explicit list or every camera in the world by default
            std::vector<Entity*> targets;
            std::vector<std::string> unresolved;
            if (const std::optional<std::string> closest_to = get_argument(request, "closest_to"))
            {
                std::stringstream tokens(*closest_to);
                std::string token;
                while (std::getline(tokens, token, ','))
                {
                    if (token.empty())
                    {
                        continue;
                    }

                    Entity* target = nullptr;
                    uint64_t target_id = 0;
                    if (parse_uint64(token, target_id))
                    {
                        target = World::GetEntityById(target_id);
                    }
                    else
                    {
                        std::string resolve_error;
                        target = find_entity_by_name_unique(token, true, resolve_error);
                        if (target == nullptr)
                        {
                            target = find_entity_by_name_unique(token, false, resolve_error);
                        }
                    }

                    if (target != nullptr)
                    {
                        targets.push_back(target);
                    }
                    else
                    {
                        unresolved.push_back(token);
                    }
                }
            }
            else
            {
                for (Entity* candidate : World::GetEntities())
                {
                    if (candidate->GetComponent<Camera>())
                    {
                        targets.push_back(candidate);
                    }
                }
            }

            // closest point on the spline for each target, arc distance and pass time give exact camera cut moments
            if (!targets.empty() || !unresolved.empty())
            {
                const uint32_t sample_count = 512;

                // sample once, keep cumulative arc length per sample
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

                json += ",\"closest\":[";
                first = true;
                for (const std::string& token : unresolved)
                {
                    if (!first)
                    {
                        json += ",";
                    }
                    first = false;
                    json += "{\"query\":" + json_string(token) + ",\"error\":\"entity not found\"}";
                }
                for (Entity* target : targets)
                {
                    if (!first)
                    {
                        json += ",";
                    }
                    first = false;

                    const math::Vector3 target_position = target->GetPosition();
                    uint32_t best_index = 0;
                    float best_distance_sq = std::numeric_limits<float>::max();
                    for (uint32_t i = 0; i <= sample_count; i++)
                    {
                        const float distance_sq = (samples[i] - target_position).LengthSquared();
                        if (distance_sq < best_distance_sq)
                        {
                            best_distance_sq = distance_sq;
                            best_index       = i;
                        }
                    }

                    json += "{\"id\":" + json_string(std::to_string(target->GetObjectId()));
                    json += ",\"name\":" + json_string(target->GetObjectName());
                    json += ",\"position\":" + json_vector3(target_position);
                    json += ",\"t\":" + std::to_string(static_cast<float>(best_index) / static_cast<float>(sample_count));
                    json += ",\"arc_distance\":" + std::to_string(arc_lengths[best_index]);
                    json += ",\"distance_to_spline\":" + std::to_string((samples[best_index] - target_position).Length());
                    json += ",\"spline_position\":" + json_vector3(samples[best_index]);
                    json += ",\"pass_time_seconds\":" + (follower_speed > 0.0f ? std::to_string(arc_lengths[best_index] / follower_speed) : std::string("null"));
                    json += "}";
                }
                json += "]";
            }

            json += "}";
            return json;
        }

        std::string command_spline_distribute(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("distributing entities requires edit mode");
            }

            Entity* entity = nullptr;
            if (get_argument(request, "id"))
            {
                std::string error;
                entity = get_entity_from_request(request, error);
                if (entity == nullptr)
                {
                    return json_error(error);
                }
            }
            else
            {
                for (Entity* candidate : World::GetEntities())
                {
                    if (candidate->GetComponent<Spline>())
                    {
                        entity = candidate;
                        break;
                    }
                }
                if (entity == nullptr)
                {
                    return json_error("no spline entity in the world, pass id to pick one");
                }
            }

            Spline* spline = entity->GetComponent<Spline>();
            if (spline == nullptr)
            {
                return json_error("entity does not have a spline component");
            }

            const float length = spline->GetLength();
            if (length <= 0.0f)
            {
                return json_error("spline has no length");
            }

            // targets, explicit comma separated list or every camera child of the spline entity
            std::vector<Entity*> targets;
            if (const std::optional<std::string> entities = get_argument(request, "entities"))
            {
                std::stringstream tokens(*entities);
                std::string token;
                while (std::getline(tokens, token, ','))
                {
                    if (token.empty())
                    {
                        continue;
                    }

                    Entity* target = nullptr;
                    uint64_t target_id = 0;
                    if (parse_uint64(token, target_id))
                    {
                        target = World::GetEntityById(target_id);
                    }
                    else
                    {
                        std::string resolve_error;
                        target = find_entity_by_name_unique(token, true, resolve_error);
                        if (target == nullptr)
                        {
                            target = find_entity_by_name_unique(token, false, resolve_error);
                        }
                    }

                    if (target == nullptr)
                    {
                        return json_error("entity not found: " + token);
                    }
                    targets.push_back(target);
                }
            }
            else
            {
                for (Entity* child : entity->GetChildren())
                {
                    if (child->GetComponent<Camera>())
                    {
                        targets.push_back(child);
                    }
                }
            }

            if (targets.size() < 2)
            {
                return json_error("need at least two entities to distribute");
            }

            // sample once for closest point lookups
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

            auto closest_arc_distance = [&](const math::Vector3& position)
            {
                uint32_t best_index = 0;
                float best_distance_sq = std::numeric_limits<float>::max();
                for (uint32_t i = 0; i <= sample_count; i++)
                {
                    const float distance_sq = (samples[i] - position).LengthSquared();
                    if (distance_sq < best_distance_sq)
                    {
                        best_distance_sq = distance_sq;
                        best_index       = i;
                    }
                }
                return arc_lengths[best_index];
            };

            // keep the order the entities already have along the road
            std::sort(targets.begin(), targets.end(), [&](Entity* a, Entity* b)
            {
                return closest_arc_distance(a->GetPosition()) < closest_arc_distance(b->GetPosition());
            });

            // optional overrides, lateral is signed meters from the centerline, positive is the right of travel
            float lateral_override = 0.0f;
            bool has_lateral = false;
            if (const std::optional<std::string> lateral_arg = get_argument(request, "lateral_offset"))
            {
                if (!parse_float(*lateral_arg, lateral_override))
                {
                    return json_error("invalid lateral_offset");
                }
                has_lateral = true;
            }

            // edge offset is signed meters beyond the road edge, it tracks the varying road width so entities always clear the asphalt
            float edge_offset = 0.0f;
            bool has_edge = false;
            if (const std::optional<std::string> edge_arg = get_argument(request, "edge_offset"))
            {
                if (!parse_float(*edge_arg, edge_offset))
                {
                    return json_error("invalid edge_offset");
                }
                has_edge = true;
            }
            float height_override = 0.0f;
            bool has_height = false;
            if (const std::optional<std::string> height_arg = get_argument(request, "height"))
            {
                if (!parse_float(*height_arg, height_override))
                {
                    return json_error("invalid height");
                }
                has_height = true;
            }

            std::string json = "{\"ok\":true";
            json += ",\"id\":" + json_string(std::to_string(entity->GetObjectId()));
            json += ",\"name\":" + json_string(entity->GetObjectName());
            json += ",\"length\":" + std::to_string(length);
            json += ",\"placed\":[";

            // closed loops space n slots, open splines include both ends
            const float step = spline->GetClosedLoop() ? length / static_cast<float>(targets.size()) : length / static_cast<float>(targets.size() - 1);
            for (size_t i = 0; i < targets.size(); i++)
            {
                Entity* target = targets[i];

                // preserve each entity offset relative to the spline frame so framing survives the move
                const math::Vector3 old_position = target->GetPosition();
                const float old_t                = spline->GetTAtDistance(closest_arc_distance(old_position), 32);
                const math::Vector3 old_point    = spline->GetPoint(old_t);
                math::Vector3 old_tangent        = spline->GetTangent(old_t);
                old_tangent.Normalize();

                const float new_distance      = static_cast<float>(i) * step;
                const float new_t             = spline->GetTAtDistance(new_distance, 32);
                const math::Vector3 new_point = spline->GetPoint(new_t);
                math::Vector3 new_tangent     = spline->GetTangent(new_t);
                new_tangent.Normalize();

                const math::Quaternion old_frame = math::Quaternion::FromLookRotation(old_tangent, math::Vector3::Up);
                const math::Quaternion new_frame = math::Quaternion::FromLookRotation(new_tangent, math::Vector3::Up);
                const math::Quaternion delta     = new_frame * old_frame.Inverse();

                if (has_lateral || has_edge || has_height)
                {
                    math::Vector3 old_right = old_tangent.Cross(math::Vector3::Up);
                    old_right.Normalize();
                    math::Vector3 new_right = new_tangent.Cross(math::Vector3::Up);
                    new_right.Normalize();

                    float lateral = has_lateral ? lateral_override : old_right.Dot(old_position - old_point);
                    if (has_edge)
                    {
                        // road width interpolates from start to end, sidewalk extends the surface further
                        float half_width = (spline->GetRoadWidth() + (spline->GetRoadWidthEnd() - spline->GetRoadWidth()) * new_t) * 0.5f;
                        if (spline->GetSidewalkEnabled())
                        {
                            half_width += spline->GetSidewalkWidth();
                        }
                        lateral = (edge_offset < 0.0f ? -1.0f : 1.0f) * half_width + edge_offset;
                    }
                    const float height = has_height ? height_override : old_position.y - old_point.y;
                    target->SetPosition(new_point + new_right * lateral + math::Vector3::Up * height);
                }
                else
                {
                    target->SetPosition(new_point + delta * (old_position - old_point));
                }
                target->SetRotation(delta * target->GetRotation());

                if (i > 0)
                {
                    json += ",";
                }
                json += "{\"id\":" + json_string(std::to_string(target->GetObjectId()));
                json += ",\"name\":" + json_string(target->GetObjectName());
                json += ",\"arc_distance\":" + std::to_string(new_distance);
                json += ",\"position\":" + json_vector3(target->GetPosition());
                json += "}";
            }
            json += "]}";
            return json;
        }

        std::string command_spline_set_control_points(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("spline edits require edit mode");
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

            const std::optional<std::string> points_arg = get_argument(request, "points");
            if (!points_arg || points_arg->empty())
            {
                return json_error("missing points");
            }

            std::vector<math::Vector3> world_points;
            if (!parse_vector3_list(*points_arg, world_points))
            {
                return json_error("points must be a flat xyz list");
            }

            bool append = false;
            if (const std::optional<std::string> append_arg = get_argument(request, "append"))
            {
                if (!parse_bool(*append_arg, append))
                {
                    return json_error("invalid append");
                }
            }

            if (!apply_spline_road_properties(spline, request, error, false))
            {
                return json_error(error);
            }
            if (!set_spline_control_points_world(entity, spline, world_points, append, error))
            {
                return json_error(error);
            }

            return spline_road_receipt(entity, spline);
        }
    }

    void Register()
    {
        RegisterMcpCommand("spline_query", command_spline_query);
        RegisterMcpCommand("spline_distribute", command_spline_distribute);
        RegisterMcpCommand("spline_set_control_points", command_spline_set_control_points);
    }
}
