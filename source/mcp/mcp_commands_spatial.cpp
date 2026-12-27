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
#include "mcp_commands_components.h"
#include "../core/progress_tracker.h"
#include "../physics/physics_world.h"
#include "../world/components/render.h"
#include "../world/entity.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <vector>
//=====================================

// raycasts, snapping, measuring and moving entities in space
namespace spartan::mcp_spatial
{
    using namespace mcp_common;
    using namespace mcp_components;

    namespace
    {
        std::string command_world_raycast(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            const std::optional<std::string> origin_arg = get_argument(request, "origin");
            const std::optional<std::string> direction_arg = get_argument(request, "direction");
            if (!origin_arg || !direction_arg)
            {
                return json_error("missing origin or direction");
            }

            math::Vector3 origin;
            math::Vector3 direction;
            if (!parse_vector3(*origin_arg, origin))
            {
                return json_error("invalid origin");
            }
            if (!parse_vector3(*direction_arg, direction) || direction == math::Vector3::Zero)
            {
                return json_error("invalid direction");
            }

            float max_distance = 1000.0f;
            if (const std::optional<std::string> max_distance_arg = get_argument(request, "max_distance"))
            {
                if (!parse_float(*max_distance_arg, max_distance) || max_distance <= 0.0f)
                {
                    return json_error("invalid max_distance");
                }
            }

            PhysicsRaycastHit hit_result;
            const bool hit = PhysicsWorld::RaycastStatic(origin, direction, max_distance, hit_result);

            std::string json = "{\"ok\":true";
            json += ",\"hit\":" + json_bool(hit);
            if (hit)
            {
                json += ",\"position\":" + json_vector3(hit_result.position);
                json += ",\"normal\":" + json_vector3(hit_result.normal);
                json += ",\"distance\":" + std::to_string(hit_result.distance);
                if (hit_result.entity != nullptr)
                {
                    json += ",\"entity_id\":" + json_string(std::to_string(hit_result.entity->GetObjectId()));
                    json += ",\"entity_name\":" + json_string(hit_result.entity->GetObjectName());
                }
            }
            json += "}";
            return json;
        }

        std::string command_entity_snap(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("entity snapping requires edit mode");
            }

            std::string error;
            Entity* entity = get_entity_from_request(request, error);
            if (entity == nullptr)
            {
                return json_error(error);
            }

            const std::string mode = to_lower_copy(get_argument(request, "mode").value_or("floor"));
            if (mode != "floor" && mode != "ceiling" && mode != "wall" && mode != "surface")
            {
                return json_error("invalid snap mode");
            }

            float max_distance = 1000.0f;
            if (const std::optional<std::string> value = get_argument(request, "max_distance"))
            {
                if (!parse_float(*value, max_distance) || max_distance <= 0.0f)
                {
                    return json_error("invalid max_distance");
                }
            }

            float offset = 0.0f;
            if (const std::optional<std::string> value = get_argument(request, "offset"))
            {
                if (!parse_float(*value, offset))
                {
                    return json_error("invalid offset");
                }
            }

            bool align_to_surface = mode == "wall" || mode == "surface";
            if (const std::optional<std::string> value = get_argument(request, "align_to_surface"))
            {
                if (!parse_bool(*value, align_to_surface))
                {
                    return json_error("invalid align_to_surface");
                }
            }

            math::Vector3 target = entity->GetPosition();
            if (const std::optional<std::string> value = get_argument(request, "target"))
            {
                if (!parse_vector3(*value, target))
                {
                    return json_error("invalid target");
                }
            }

            math::Vector3 origin = entity->GetPosition();
            math::Vector3 direction = math::Vector3::Down;
            if (mode == "floor")
            {
                origin = target + math::Vector3::Up * (max_distance * 0.5f);
                direction = math::Vector3::Down;
            }
            else if (mode == "ceiling")
            {
                origin = target + math::Vector3::Down * (max_distance * 0.5f);
                direction = math::Vector3::Up;
            }
            else
            {
                origin = target;
                direction = mode == "wall"
                    ? entity->GetForward()
                    : math::Vector3::Down;
            }

            if (const std::optional<std::string> value = get_argument(request, "origin"))
            {
                if (!parse_vector3(*value, origin))
                {
                    return json_error("invalid origin");
                }
            }
            if (const std::optional<std::string> value = get_argument(request, "direction"))
            {
                if (!parse_vector3(*value, direction) || direction == math::Vector3::Zero)
                {
                    return json_error("invalid direction");
                }
            }

            PhysicsRaycastHit hit;
            if (!PhysicsWorld::RaycastStatic(origin, direction, max_distance, hit, entity))
            {
                return json_error("snap ray did not hit static geometry");
            }

            if (align_to_surface)
            {
                if (mode == "wall")
                {
                    entity->SetRotation(math::Quaternion::FromLookRotation(hit.normal, math::Vector3::Up));
                }
                else
                {
                    entity->SetRotation(math::Quaternion::FromRotation(math::Vector3::Up, hit.normal));
                }
            }

            math::BoundingBox bounds;
            bool has_bounds = false;
            std::function<void(Entity*)> merge_bounds =
                [&](Entity* current)
            {
                if (Render* render =
                    current->GetComponent<Render>())
                {
                    auto merge_matrix =
                        [&](const math::Matrix& matrix)
                    {
                        const math::BoundingBox world_bounds =
                            render->GetBoundingBoxMesh() *
                            matrix;
                        if (!has_bounds)
                        {
                            bounds = world_bounds;
                            has_bounds = true;
                        }
                        else
                        {
                            bounds.Merge(world_bounds);
                        }
                    };
                    if (render->HasInstancing())
                    {
                        for (
                            uint32_t i = 0;
                            i < render->GetInstanceCount();
                            i++
                        )
                        {
                            merge_matrix(render->GetInstance(i, true));
                        }
                    }
                    else
                    {
                        merge_matrix(current->GetMatrix());
                    }
                }
                for (Entity* child : current->GetChildren())
                {
                    merge_bounds(child);
                }
            };
            merge_bounds(entity);
            if (!has_bounds)
            {
                return json_error("entity has no render bounds");
            }

            const math::Vector3 pivot = entity->GetPosition();
            float support_toward_surface = -std::numeric_limits<float>::max();
            std::function<void(Entity*)> compute_support =
                [&](Entity* current)
            {
                if (Render* render =
                    current->GetComponent<Render>())
                {
                    std::array<math::Vector3, 8> corners;
                    render->GetBoundingBoxMesh().GetCorners(&corners);
                    auto accumulate_matrix =
                        [&](const math::Matrix& matrix)
                    {
                        for (const math::Vector3& corner : corners)
                        {
                            const math::Vector3 world_corner = matrix * corner;
                            support_toward_surface = std::max(
                                support_toward_surface,
                                math::Vector3::Dot(world_corner - pivot, -hit.normal)
                            );
                        }
                    };
                    if (render->HasInstancing())
                    {
                        for (
                            uint32_t i = 0;
                            i < render->GetInstanceCount();
                            i++
                        )
                        {
                            accumulate_matrix(render->GetInstance(i, true));
                        }
                    }
                    else
                    {
                        accumulate_matrix(current->GetMatrix());
                    }
                }
                for (Entity* child : current->GetChildren())
                {
                    compute_support(child);
                }
            };
            compute_support(entity);
            if (support_toward_surface == -std::numeric_limits<float>::max())
            {
                return json_error("failed to compute entity support extent");
            }
            const math::Vector3 final_position =
                hit.position +
                hit.normal *
                (support_toward_surface + offset);
            entity->SetPosition(final_position);

            has_bounds = false;
            merge_bounds(entity);
            std::string json = "{\"ok\":true";
            json += ",\"mode\":" + json_string(mode);
            json += ",\"position\":" + json_vector3(entity->GetPosition());
            json += ",\"rotation\":" + json_quaternion(entity->GetRotation());
            json += ",\"hit\":{";
            json += "\"position\":" + json_vector3(hit.position);
            json += ",\"normal\":" + json_vector3(hit.normal);
            json += ",\"distance\":" + std::to_string(hit.distance);
            if (hit.entity)
            {
                json += ",\"entity_id\":" + json_string(std::to_string(hit.entity->GetObjectId()));
                json += ",\"entity_name\":" + json_string(hit.entity->GetObjectName());
            }
            json += "}";
            json += ",\"bounding_box\":" + json_bounding_box(bounds);
            json += "}";
            return json;
        }

        std::string command_entity_spatial_snapshot(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }

            std::string error;
            Entity* root = get_entity_from_request(request, error);
            if (root == nullptr)
            {
                return json_error(error);
            }

            bool include_descendants = true;
            if (const std::optional<std::string> value = get_argument(request, "include_descendants"))
            {
                if (!parse_bool(*value, include_descendants))
                {
                    return json_error("invalid include_descendants");
                }
            }

            uint32_t limit = 1000;
            if (const std::optional<std::string> value = get_argument(request, "limit"))
            {
                uint64_t parsed = 0;
                if (!parse_uint64(*value, parsed) || parsed == 0 || parsed > 5000)
                {
                    return json_error("limit must be between 1 and 5000");
                }
                limit = static_cast<uint32_t>(parsed);
            }

            uint32_t offset = 0;
            if (const std::optional<std::string> value = get_argument(request, "offset"))
            {
                uint64_t parsed = 0;
                if (!parse_uint64(*value, parsed) || parsed > std::numeric_limits<uint32_t>::max())
                {
                    return json_error("invalid offset");
                }
                offset = static_cast<uint32_t>(parsed);
            }

            std::vector<Entity*> entities;
            entities.emplace_back(root);
            if (include_descendants)
            {
                root->GetDescendants(&entities);
            }

            std::string json = "{\"ok\":true";
            json += ",\"root_id\":" + json_string(std::to_string(root->GetObjectId()));
            json += ",\"root_name\":" + json_string(root->GetObjectName());
            json += ",\"entities\":[";
            bool first = true;
            uint32_t emitted = 0;
            uint32_t skipped = 0;
            for (Entity* entity : entities)
            {
                if (entity == nullptr)
                {
                    continue;
                }
                if (skipped < offset)
                {
                    skipped++;
                    continue;
                }
                if (emitted >= limit)
                {
                    continue;
                }

                math::BoundingBox own_bounds;
                bool has_own_bounds = false;
                if (Render* render =
                    entity->GetComponent<Render>())
                {
                    own_bounds = render->GetBoundingBox();
                    has_own_bounds =
                        own_bounds.GetMin().IsFinite() &&
                        own_bounds.GetMax().IsFinite() && own_bounds.GetSize().LengthSquared() > 0.0f;
                }

                math::BoundingBox subtree_bounds;
                bool has_subtree_bounds = false;
                std::vector<Entity*> subtree;
                subtree.emplace_back(entity);
                entity->GetDescendants(&subtree);
                for (Entity* current : subtree)
                {
                    if (current == nullptr)
                    {
                        continue;
                    }
                    if (Render* render =
                        current->GetComponent<Render>())
                    {
                        const math::BoundingBox& bounds = render->GetBoundingBox();
                        if (
                            !bounds.GetMin().IsFinite() ||
                            !bounds.GetMax().IsFinite() ||
                            bounds.GetSize().LengthSquared() <= 0.0f
                        )
                        {
                            continue;
                        }
                        if (!has_subtree_bounds)
                        {
                            subtree_bounds = bounds;
                            has_subtree_bounds = true;
                        }
                        else
                        {
                            subtree_bounds.Merge(bounds);
                        }
                    }
                }

                PhysicsRaycastHit support_hit;
                bool has_support_hit = false;
                float support_gap = 0.0f;
                PhysicsRaycastHit ceiling_hit;
                bool has_ceiling_hit = false;
                float ceiling_gap = 0.0f;
                PhysicsRaycastHit wall_hit;
                bool has_wall_hit = false;
                float wall_gap = std::numeric_limits<float>::max();
                if (has_own_bounds)
                {
                    const math::Vector3 size = own_bounds.GetSize();
                    const float probe_offset = std::max(0.05f, std::min(0.25f, size.y * 0.1f));
                    math::Vector3 probe_origin = own_bounds.GetCenter();
                    probe_origin.y = own_bounds.GetMin().y + probe_offset;
                    has_support_hit = PhysicsWorld::RaycastStatic(
                        probe_origin,
                        math::Vector3::Down,
                        1000.0f,
                        support_hit,
                        entity
                    );
                    if (has_support_hit)
                    {
                        support_gap =
                            own_bounds.GetMin().y -
                            support_hit.position.y;
                    }

                    math::Vector3 ceiling_origin = own_bounds.GetCenter();
                    ceiling_origin.y = own_bounds.GetMax().y - probe_offset;
                    has_ceiling_hit = PhysicsWorld::RaycastStatic(
                        ceiling_origin,
                        math::Vector3::Up,
                        1000.0f,
                        ceiling_hit,
                        entity
                    );
                    if (has_ceiling_hit)
                    {
                        ceiling_gap =
                            ceiling_hit.position.y -
                            own_bounds.GetMax().y;
                    }

                    const std::array<math::Vector3, 4>
                        wall_directions =
                    {
                        math::Vector3::Left,
                        math::Vector3::Right,
                        math::Vector3::Forward,
                        math::Vector3::Backward
                    };
                    for (const math::Vector3& wall_direction : wall_directions)
                    {
                        PhysicsRaycastHit candidate;
                        if (
                            !PhysicsWorld::RaycastStatic(
                                own_bounds.GetCenter(),
                                wall_direction,
                                1000.0f,
                                candidate,
                                entity
                            )
                        )
                        {
                            continue;
                        }
                        const float own_extent =
                            std::abs(wall_direction.x) > 0.5f
                            ? size.x * 0.5f
                            : size.z * 0.5f;
                        const float candidate_gap = candidate.distance - own_extent;
                        if (!has_wall_hit || candidate_gap < wall_gap)
                        {
                            has_wall_hit = true;
                            wall_gap = candidate_gap;
                            wall_hit = candidate;
                        }
                    }
                }

                if (!first)
                {
                    json += ",";
                }
                first = false;
                emitted++;

                json += "{";
                json += "\"id\":" + json_string(std::to_string(entity->GetObjectId()));
                json += ",\"name\":" + json_string(entity->GetObjectName());
                Entity* parent = entity->GetParent();
                json += ",\"parent_id\":";
                json += parent
                    ? json_string(std::to_string(parent->GetObjectId()))
                    : "null";
                json += ",\"active\":" + json_bool(entity->IsActive());
                json += ",\"components\":" + entity_components_json(entity);
                if (!entity->GetTags().empty())
                {
                    json += ",\"tags\":" + entity_tags_json(entity);
                }
                json += ",\"position\":" + json_vector3(entity->GetPosition());
                json += ",\"rotation_euler\":" + json_vector3(entity->GetRotation().ToEulerAngles());
                json += ",\"forward\":" + json_vector3(entity->GetForward());
                json += ",\"has_render_bounds\":" + json_bool(has_own_bounds);
                if (has_own_bounds)
                {
                    json += ",\"bounding_box\":" + json_bounding_box(own_bounds);
                }
                if (has_subtree_bounds)
                {
                    json += ",\"subtree_bounding_box\":" + json_bounding_box(subtree_bounds);
                }
                json += ",\"support_hit\":" + json_bool(has_support_hit);
                if (has_support_hit)
                {
                    json += ",\"support_gap\":" + std::to_string(support_gap);
                    json += ",\"support\":{";
                    json += "\"position\":" + json_vector3(support_hit.position);
                    json += ",\"normal\":" + json_vector3(support_hit.normal);
                    json += ",\"distance\":" + std::to_string(support_hit.distance);
                    if (support_hit.entity)
                    {
                        json += ",\"entity_id\":" + json_string(std::to_string(support_hit.entity->GetObjectId()));
                        json += ",\"entity_name\":" + json_string(support_hit.entity->GetObjectName());
                    }
                    json += "}";
                }
                json += ",\"ceiling_hit\":" + json_bool(has_ceiling_hit);
                if (has_ceiling_hit)
                {
                    json += ",\"ceiling_gap\":" + std::to_string(ceiling_gap);
                    if (ceiling_hit.entity)
                    {
                        json += ",\"ceiling_entity_id\":" +
                            json_string(std::to_string(ceiling_hit.entity->GetObjectId()));
                    }
                }
                json += ",\"wall_hit\":" + json_bool(has_wall_hit);
                if (has_wall_hit)
                {
                    json += ",\"wall_gap\":" + std::to_string(wall_gap);
                    json += ",\"wall_normal\":" + json_vector3(wall_hit.normal);
                    if (wall_hit.entity)
                    {
                        json += ",\"wall_entity_id\":" + json_string(std::to_string(wall_hit.entity->GetObjectId()));
                    }
                }
                json += "}";
            }
            json += "],\"count\":" + std::to_string(emitted);
            json += ",\"offset\":" + std::to_string(offset);
            json += ",\"total\":" + std::to_string(entities.size());
            json += ",\"truncated\":" + json_bool(entities.size() > static_cast<size_t>(offset) + emitted);
            json += "}";
            return json;
        }

        std::string command_entity_set_transform(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("transform requires edit mode");
            }

            std::string error;
            Entity* entity = get_entity_from_request(request, error);
            if (entity == nullptr)
            {
                return json_error(error);
            }

            bool changed = false;

            const std::string space = get_argument(request, "space").value_or("local");
            if (space != "local" && space != "world")
            {
                return json_error("space must be local or world");
            }
            const bool world_space = space == "world";

            if (const std::optional<std::string> position = get_argument(request, "position"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*position, parsed))
                {
                    return json_error("invalid position");
                }
                world_space ? entity->SetPosition(parsed) : entity->SetPositionLocal(parsed);
                changed = true;
            }

            if (const std::optional<std::string> rotation = get_argument(request, "rotation"))
            {
                math::Quaternion parsed;
                if (!parse_quaternion(*rotation, parsed))
                {
                    return json_error("invalid rotation");
                }
                world_space ? entity->SetRotation(parsed) : entity->SetRotationLocal(parsed);
                changed = true;
            }

            if (const std::optional<std::string> rotation_euler = get_argument(request, "rotation_euler"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*rotation_euler, parsed))
                {
                    return json_error("invalid rotation_euler");
                }
                const math::Quaternion rotation = math::Quaternion::FromEulerAngles(parsed);
                world_space ? entity->SetRotation(rotation) : entity->SetRotationLocal(rotation);
                changed = true;
            }

            if (const std::optional<std::string> scale = get_argument(request, "scale"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*scale, parsed))
                {
                    return json_error("invalid scale");
                }
                world_space ? entity->SetScale(parsed) : entity->SetScaleLocal(parsed);
                changed = true;
            }

            if (!changed)
            {
                return json_error("no transform values provided");
            }

            return "{\"ok\":true,\"entity\":" + entity_to_json_compact(entity) + "}";
        }

        std::string command_entity_set_transform_batch(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("transform requires edit mode");
            }

            const std::optional<std::string> count_arg = get_argument(request, "count");
            uint64_t count = 0;
            if (!count_arg || !parse_uint64(*count_arg, count) || count == 0 || count > 64)
            {
                return json_error("count must be between 1 and 64");
            }

            const std::vector<std::string> keys =
            {
                "id",
                "position",
                "rotation",
                "rotation_euler",
                "scale",
                "space"
            };

            std::string updated_json = "[";
            uint32_t updated_count = 0;
            for (uint64_t i = 0; i < count; i++)
            {
                McpRequest item_request;
                item_request.command = "entity_set_transform";
                for (const std::string& key : keys)
                {
                    const std::string batch_key = "item_" + std::to_string(i) + "_" + key;
                    const auto it = request.arguments.find(batch_key);
                    if (it != request.arguments.end())
                    {
                        item_request.arguments[key] = it->second;
                    }
                }

                const std::string item_result = command_entity_set_transform(item_request);
                if (!item_succeeded(item_result))
                {
                    return json_batch_failure(
                        "failed to set transform batch item",
                        "updated",
                        updated_json,
                        updated_count,
                        i,
                        item_result
                    );
                }

                if (updated_count > 0)
                {
                    updated_json += ",";
                }
                updated_json += item_result;
                updated_count++;
            }

            std::string json = "{\"ok\":true,\"updated\":" + updated_json + "]";
            json += ",\"updated_count\":" + std::to_string(updated_count);
            json += "}";
            return json;
        }
    }

    void Register()
    {
        RegisterMcpCommand("world_raycast", command_world_raycast);
        RegisterMcpCommand("entity_snap", command_entity_snap);
        RegisterMcpCommand("entity_spatial_snapshot", command_entity_spatial_snapshot);
        RegisterMcpCommand("entity_set_transform", command_entity_set_transform);
        RegisterMcpCommand("entity_set_transform_batch", command_entity_set_transform_batch);
    }
}
