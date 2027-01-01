/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===========================
#include "pch.h"
#include "mcp_command_groups.h"
#include "mcp_commands_common.h"
#include "mcp_commands_components.h"
#include "../core/progress_tracker.h"
#include "../geometry/mesh.h"
#include "../logging/log.h"
#include "../world/components/light.h"
#include "../world/components/physics.h"
#include "../world/components/render.h"
#include "../world/components/water.h"
#include "../world/entity.h"
#include "../world/world.h"
#include <array>
#include <optional>
#include <string>
#include <vector>
//======================================

// new entities, empty ones, primitives and calibrated lights
namespace spartan::mcp_creation
{
    using namespace mcp_common;
    using namespace mcp_components;

    namespace
    {
        std::string primitive_types_json()
        {
            return "["
                "{\"name\":\"cube\",\"aliases\":[\"box\"],\"default_body_type\":\"box\"},"
                "{\"name\":\"quad\",\"aliases\":[\"plane\"],\"default_body_type\":\"plane\"},"
                "{\"name\":\"sphere\",\"aliases\":[\"ball\"],\"default_body_type\":\"sphere\"},"
                "{\"name\":\"cylinder\",\"aliases\":[],\"default_body_type\":\"capsule\"},"
                "{\"name\":\"cone\",\"aliases\":[],\"default_body_type\":\"box\"}"
            "]";
        }

        void apply_entity_identity(Entity* entity, const McpRequest& request)
        {
            if (const std::optional<std::string> tags = get_argument(request, "tags"))
            {
                add_entity_tags(entity, *tags);
            }

            const std::array<std::string, 2> keys =
            {
                "semantic_id",
                "plan_element"
            };
            for (const std::string& key : keys)
            {
                if (
                    const std::optional<std::string> value = get_argument(request, key);
                    value && !value->empty()
                )
                {
                    entity->AddTag(key + "=" + *value);
                }
            }

            if (const std::optional<std::string> semantic_tags = get_argument(request, "semantic_tags"))
            {
                add_entity_tags(entity, *semantic_tags);
            }
        }

        std::string command_primitive_types()
        {
            return "{\"ok\":true,\"primitive_types\":" + primitive_types_json() + "}";
        }

        std::string command_entity_create_empty(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("entity creation requires edit mode");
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

            if (const std::optional<std::string> parent_id = get_argument(request, "parent_id"))
            {
                uint64_t parsed_parent_id = 0;
                if (!parse_uint64(*parent_id, parsed_parent_id))
                {
                    return json_error("invalid parent_id");
                }

                Entity* parent = World::GetEntityById(parsed_parent_id);
                if (parent == nullptr)
                {
                    return json_error("parent entity not found");
                }

                entity->SetParent(parent);
            }

            if (const std::optional<std::string> position = get_argument(request, "position"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*position, parsed))
                {
                    return json_error("invalid position");
                }
                entity->SetPositionLocal(parsed);
            }
            if (const std::optional<std::string> rotation_euler = get_argument(request, "rotation_euler"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*rotation_euler, parsed))
                {
                    return json_error("invalid rotation_euler");
                }
                entity->SetRotationLocal(math::Quaternion::FromEulerAngles(parsed));
            }
            if (const std::optional<std::string> scale = get_argument(request, "scale"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*scale, parsed))
                {
                    return json_error("invalid scale");
                }
                entity->SetScaleLocal(parsed);
            }
            if (const std::optional<std::string> transient = get_argument(request, "transient"))
            {
                bool parsed = false;
                if (!parse_bool(*transient, parsed))
                {
                    return json_error("invalid transient");
                }
                entity->SetTransient(parsed);
            }
            if (const std::optional<std::string> active = get_argument(request, "active"))
            {
                bool parsed = false;
                if (!parse_bool(*active, parsed))
                {
                    return json_error("invalid active");
                }
                entity->SetActive(parsed);
            }

            apply_entity_identity(entity, request);
            return "{\"ok\":true,\"entity\":" + entity_to_json_compact(entity) + "}";
        }

        std::string command_entity_create_primitive(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("primitive creation requires edit mode");
            }

            MeshType mesh_type = MeshType::Cube;
            if (const std::optional<std::string> mesh = get_argument(request, "mesh"))
            {
                const std::optional<MeshType> parsed = mesh_type_from_name(*mesh);
                if (!parsed)
                {
                    return json_error("invalid mesh");
                }

                mesh_type = *parsed;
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

            std::optional<math::Vector3> parsed_position;
            if (const std::optional<std::string> position = get_argument(request, "position"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*position, parsed))
                {
                    return json_error("invalid position");
                }
                parsed_position = parsed;
            }

            std::optional<math::Vector3> parsed_rotation_euler;
            if (const std::optional<std::string> rotation_euler = get_argument(request, "rotation_euler"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*rotation_euler, parsed))
                {
                    return json_error("invalid rotation_euler");
                }
                parsed_rotation_euler = parsed;
            }

            std::optional<math::Vector3> parsed_scale;
            if (const std::optional<std::string> scale = get_argument(request, "scale"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*scale, parsed))
                {
                    return json_error("invalid scale");
                }
                parsed_scale = parsed;
            }

            bool with_physics = true;
            if (const std::optional<std::string> with_physics_arg = get_argument(request, "with_physics"))
            {
                if (!parse_bool(*with_physics_arg, with_physics))
                {
                    return json_error("invalid with_physics");
                }
            }

            BodyType body_type = BodyType::Box;
            if (const std::optional<std::string> body_type_arg = get_argument(request, "body_type"))
            {
                const std::optional<BodyType> parsed = body_type_from_name(*body_type_arg);
                if (!parsed)
                {
                    return json_error("invalid body_type");
                }

                body_type = *parsed;
                with_physics = true;
            }
            else if (mesh_type == MeshType::Sphere)
            {
                body_type = BodyType::Sphere;
            }
            else if (mesh_type == MeshType::Quad)
            {
                body_type = BodyType::Plane;
            }
            else if (mesh_type == MeshType::Cylinder)
            {
                body_type = BodyType::Capsule;
            }
            std::optional<bool> physics_static = true;
            if (const std::optional<std::string> value = get_argument(request, "physics_static"))
            {
                bool parsed = false;
                if (!parse_bool(*value, parsed))
                {
                    return json_error("invalid physics_static");
                }

                physics_static = parsed;
                with_physics = true;
            }

            std::optional<bool> physics_kinematic;
            if (const std::optional<std::string> value = get_argument(request, "physics_kinematic"))
            {
                bool parsed = false;
                if (!parse_bool(*value, parsed))
                {
                    return json_error("invalid physics_kinematic");
                }

                physics_kinematic = parsed;
                with_physics = true;
            }

            std::optional<float> physics_mass;
            if (const std::optional<std::string> value = get_argument(request, "physics_mass"))
            {
                float parsed = 0.0f;
                if (!parse_float(*value, parsed))
                {
                    return json_error("invalid physics_mass");
                }

                physics_mass = parsed;
                with_physics = true;
            }

            std::optional<float> physics_friction;
            if (const std::optional<std::string> value = get_argument(request, "physics_friction"))
            {
                float parsed = 0.0f;
                if (!parse_float(*value, parsed))
                {
                    return json_error("invalid physics_friction");
                }

                physics_friction = parsed;
                with_physics = true;
            }

            std::optional<float> physics_restitution;
            if (const std::optional<std::string> value = get_argument(request, "physics_restitution"))
            {
                float parsed = 0.0f;
                if (!parse_float(*value, parsed))
                {
                    return json_error("invalid physics_restitution");
                }

                physics_restitution = parsed;
                with_physics = true;
            }

            Stopwatch step_timer;
            Entity* entity = World::CreateEntity();
            float step_ms = step_timer.GetElapsedTimeMs();
            if (step_ms > 500.0f)
            {
                SP_LOG_WARNING("MCP entity_create_primitive: World::CreateEntity took %.1f ms", step_ms);
            }
            if (entity == nullptr)
            {
                return json_error("failed to create entity");
            }

            entity->SetObjectName(get_argument(request, "name").value_or("primitive"));
            if (parent != nullptr)
            {
                entity->SetParent(parent);
            }
            if (parsed_position)
            {
                entity->SetPositionLocal(*parsed_position);
            }
            if (parsed_rotation_euler)
            {
                entity->SetRotationLocal(math::Quaternion::FromEulerAngles(*parsed_rotation_euler));
            }
            if (parsed_scale)
            {
                entity->SetScaleLocal(*parsed_scale);
            }

            step_timer.Start();
            Render* render = entity->AddComponent<Render>();
            step_ms = step_timer.GetElapsedTimeMs();
            if (step_ms > 500.0f)
            {
                SP_LOG_WARNING("MCP entity_create_primitive: AddComponent<Render> took %.1f ms", step_ms);
            }
            if (render == nullptr)
            {
                return json_error("failed to add render component");
            }
            step_timer.Start();
            render->SetMesh(mesh_type);
            step_ms = step_timer.GetElapsedTimeMs();
            if (step_ms > 500.0f)
            {
                SP_LOG_WARNING("MCP entity_create_primitive: Render::SetMesh took %.1f ms", step_ms);
            }
            step_timer.Start();
            render->SetDefaultMaterial();
            step_ms = step_timer.GetElapsedTimeMs();
            if (step_ms > 500.0f)
            {
                SP_LOG_WARNING("MCP entity_create_primitive: Render::SetDefaultMaterial took %.1f ms", step_ms);
            }
            if (const std::optional<std::string> material = get_argument(request, "material"))
            {
                std::string material_error;
                if (!assign_render_material(render, *material, material_error))
                {
                    return json_error(material_error);
                }
            }

            if (with_physics)
            {
                step_timer.Start();
                Physics* physics = entity->AddComponent<Physics>();
                step_ms = step_timer.GetElapsedTimeMs();
                if (step_ms > 500.0f)
                {
                    SP_LOG_WARNING("MCP entity_create_primitive: AddComponent<Physics> took %.1f ms", step_ms);
                }
                if (physics == nullptr)
                {
                    return json_error("failed to add physics component");
                }

                step_timer.Start();
                physics->SetBodyType(body_type);
                step_ms = step_timer.GetElapsedTimeMs();
                if (step_ms > 500.0f)
                {
                    SP_LOG_WARNING("MCP entity_create_primitive: Physics::SetBodyType(%s) took %.1f ms", body_type_to_name(body_type).c_str(), step_ms);
                }
                if (physics_static)
                {
                    physics->SetStatic(*physics_static);
                }
                if (physics_kinematic)
                {
                    physics->SetKinematic(*physics_kinematic);
                }
                if (physics_mass)
                {
                    physics->SetMass(*physics_mass);
                }
                if (physics_friction)
                {
                    physics->SetFriction(*physics_friction);
                }
                if (physics_restitution)
                {
                    physics->SetRestitution(*physics_restitution);
                }
            }

            apply_entity_identity(entity, request);
            return "{\"ok\":true,\"entity\":" + entity_to_json_compact(entity) + "}";
        }

        std::string command_entity_create_primitive_batch(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("primitive creation requires edit mode");
            }

            const std::optional<std::string> count_arg = get_argument(request, "count");
            uint64_t count = 0;
            if (!count_arg || !parse_uint64(*count_arg, count) || count == 0 || count > 64)
            {
                return json_error("count must be between 1 and 64");
            }

            const std::vector<std::string> keys =
            {
                "mesh",
                "name",
                "parent_id",
                "position",
                "rotation_euler",
                "scale",
                "material",
                "with_physics",
                "body_type",
                "physics_static",
                "physics_kinematic",
                "physics_mass",
                "physics_friction",
                "physics_restitution",
                "tags",
                "semantic_id",
                "plan_element",
                "semantic_tags"
            };

            std::string created_json = "[";
            uint32_t created_count = 0;
            for (uint64_t i = 0; i < count; i++)
            {
                McpRequest item_request;
                item_request.command = "entity_create_primitive";
                for (const std::string& key : keys)
                {
                    const std::string batch_key = "item_" + std::to_string(i) + "_" + key;
                    const auto it = request.arguments.find(batch_key);
                    if (it != request.arguments.end())
                    {
                        item_request.arguments[key] = it->second;
                    }
                }

                const std::string item_result = command_entity_create_primitive(item_request);
                if (!item_succeeded(item_result))
                {
                    return json_batch_failure(
                        "failed to create primitive batch item",
                        "created",
                        created_json,
                        created_count,
                        i,
                        item_result
                    );
                }

                if (created_count > 0)
                {
                    created_json += ",";
                }
                created_json += item_result;
                created_count++;
            }

            std::string json = "{\"ok\":true,\"created\":" + created_json + "]";
            json += ",\"created_count\":" + std::to_string(created_count);
            json += "}";
            return json;
        }

        std::vector<std::pair<std::string, std::string>>
        calibrated_light_create_properties(const LightType type)
        {
            if (type == LightType::Directional)
            {
                return {
                    { "temperature", "5500" },
                    { "color", "1,0.96,0.9,1" },
                    { "intensity", "120000" },
                    { "shadows", "true" },
                    { "volumetric", "false" }
                };
            }
            if (type == LightType::Area)
            {
                return {
                    { "temperature", "3200" },
                    { "color", "1,0.93,0.82,1" },
                    { "intensity", "12000" },
                    { "range", "40" },
                    { "area_width", "6" },
                    { "area_height", "3" },
                    { "shadows", "true" },
                    { "volumetric", "false" },
                    { "draw_distance", "80" },
                    { "shadow_distance", "60" }
                };
            }
            if (type == LightType::Spot)
            {
                return {
                    { "temperature", "3500" },
                    { "color", "1,0.94,0.84,1" },
                    { "intensity", "8500" },
                    { "range", "35" },
                    { "angle_degrees", "45" },
                    { "shadows", "true" },
                    { "volumetric", "false" },
                    { "draw_distance", "70" },
                    { "shadow_distance", "50" }
                };
            }
            return {
                { "temperature", "3200" },
                { "color", "1,0.92,0.78,1" },
                { "intensity", "8500" },
                { "range", "30" },
                { "shadows", "true" },
                { "volumetric", "false" },
                { "draw_distance", "60" },
                { "shadow_distance", "45" }
            };
        }

        float calibrated_light_intensity_floor(const LightType type)
        {
            if (type == LightType::Directional)
            {
                return 1000.0f;
            }
            if (type == LightType::Area)
            {
                return 1600.0f;
            }
            return 800.0f;
        }

        std::string command_entity_create_light(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("light creation requires edit mode");
            }

            LightType light_type = LightType::Point;
            if (const std::optional<std::string> value = get_argument(request, "light_type"))
            {
                const std::optional<LightType> parsed = light_type_from_name(to_lower_copy(*value));
                if (!parsed)
                {
                    return json_error("invalid light_type");
                }
                light_type = *parsed;
            }

            bool calibrated = true;
            if (const std::optional<std::string> value = get_argument(request, "calibrated"))
            {
                if (!parse_bool(*value, calibrated))
                {
                    return json_error("invalid calibrated");
                }
            }

            Entity* parent = nullptr;
            if (const std::optional<std::string> value = get_argument(request, "parent_id"))
            {
                uint64_t parent_id = 0;
                if (!parse_uint64(*value, parent_id))
                {
                    return json_error("invalid parent_id");
                }
                parent = World::GetEntityById(parent_id);
                if (parent == nullptr)
                {
                    return json_error("parent entity not found");
                }
            }

            std::optional<math::Vector3> position;
            if (const std::optional<std::string> value = get_argument(request, "position"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*value, parsed))
                {
                    return json_error("invalid position");
                }
                position = parsed;
            }

            std::optional<math::Vector3> rotation_euler;
            if (const std::optional<std::string> value = get_argument(request, "rotation_euler"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*value, parsed))
                {
                    return json_error("invalid rotation_euler");
                }
                rotation_euler = parsed;
            }

            std::optional<math::Vector3> scale;
            if (const std::optional<std::string> value = get_argument(request, "scale"))
            {
                math::Vector3 parsed;
                if (!parse_vector3(*value, parsed))
                {
                    return json_error("invalid scale");
                }
                scale = parsed;
            }

            Entity* entity = World::CreateEntity();
            if (entity == nullptr)
            {
                return json_error("failed to create entity");
            }
            entity->SetObjectName(get_argument(request, "name").value_or("light"));
            if (parent != nullptr)
            {
                entity->SetParent(parent);
            }
            if (position)
            {
                entity->SetPositionLocal(*position);
            }
            if (rotation_euler)
            {
                entity->SetRotationLocal(math::Quaternion::FromEulerAngles(*rotation_euler));
            }
            if (scale)
            {
                entity->SetScaleLocal(*scale);
            }
            apply_entity_identity(entity, request);

            Light* light = entity->AddComponent<Light>();
            if (light == nullptr)
            {
                return json_error("failed to add light component");
            }

            std::string error;
            if (!set_light_property(light, "light_type", light_type_to_name(light_type), error))
            {
                return json_error(error);
            }

            if (calibrated)
            {
                for (const auto& [property, value] : calibrated_light_create_properties(light_type))
                {
                    if (!set_light_property(light, property, value, error))
                    {
                        return json_error(error);
                    }
                }
            }

            const std::array<std::string, 11> property_order =
            {
                "temperature",
                "color",
                "intensity",
                "range",
                "angle_degrees",
                "area_width",
                "area_height",
                "shadows",
                "volumetric",
                "draw_distance",
                "shadow_distance"
            };
            for (const std::string& property : property_order)
            {
                const std::optional<std::string> value = get_argument(request, property);
                if (!value)
                {
                    continue;
                }
                if (calibrated && property == "intensity")
                {
                    float intensity = 0.0f;
                    if (!parse_float(*value, intensity))
                    {
                        return json_error("invalid intensity");
                    }
                    if (intensity < calibrated_light_intensity_floor(light_type))
                    {
                        continue;
                    }
                }
                if (!set_light_property(light, property, *value, error))
                {
                    return json_error(error);
                }
            }
            if (const std::optional<std::string> value = get_argument(request, "volumetric_distance"))
            {
                if (!set_light_property(light, "volumetric_distance", *value, error))
                {
                    return json_error(error);
                }
            }

            return
                "{\"ok\":true,\"entity\":" + entity_to_json_compact(entity) + "}";
        }

        // the one way to make water, without a size it is the open sea
        std::string command_entity_create_water(const McpRequest& request)
        {
            if (ProgressTracker::IsLoading())
            {
                return json_error("world is loading");
            }
            if (!is_edit_mode())
            {
                return json_error("water creation requires edit mode");
            }

            Entity* parent = nullptr;
            if (const std::optional<std::string> value = get_argument(request, "parent_id"))
            {
                uint64_t parent_id = 0;
                parent = parse_uint64(*value, parent_id) ? World::GetEntityById(parent_id) : nullptr;
                if (parent == nullptr)
                {
                    return json_error("parent entity not found");
                }
            }

            math::Vector3 position = math::Vector3::Zero;
            math::Vector3 tint;
            math::Vector2 size     = math::Vector2(0.0f, 0.0f);
            float yaw              = 0.0f;
            float depth            = 0.0f;
            float wave_size        = 0.0f;
            float clarity          = 0.0f;
            bool round             = false;
            const auto read = [&request](const char* name, auto parse, auto& result)
            {
                const std::optional<std::string> value = get_argument(request, name);
                return !value || parse(*value, result);
            };
            if (!read("position", parse_vector3, position) || !read("tint", parse_vector3, tint) || !read("size", parse_vector2, size) ||
                !read("yaw_degrees", parse_float, yaw) || !read("depth", parse_float, depth) || !read("wave_size", parse_float, wave_size) ||
                !read("clarity", parse_float, clarity) || !read("round", parse_bool, round))
            {
                return json_error("invalid position, tint, size, yaw_degrees, depth, wave_size, clarity or round");
            }
            const bool bounded = get_argument(request, "size").has_value();
            if (bounded && (size.x <= 0.0f || size.y <= 0.0f))
            {
                return json_error("size must be positive, leave it out for the open sea");
            }

            Entity* entity = World::CreateEntity();
            entity->SetObjectName(get_argument(request, "name").value_or(bounded ? "water" : "sea"));
            if (parent != nullptr)
            {
                entity->SetParent(parent);
            }
            entity->SetPositionLocal(position);
            entity->SetRotationLocal(math::Quaternion::FromEulerAngles(math::Vector3(0.0f, yaw, 0.0f)));
            apply_entity_identity(entity, request);

            Water* water = entity->AddComponent<Water>();
            if (bounded)
            {
                water->SetSize(size.x, size.y);
                water->SetRound(round);
            }
            else
            {
                water->SetSeaLevel(entity->GetPosition().y);
            }
            if (get_argument(request, "depth"))
            {
                water->SetDepth(depth);
            }
            if (get_argument(request, "tint"))
            {
                water->SetTint(tint);
            }
            if (get_argument(request, "wave_size"))
            {
                water->SetWaveSize(wave_size);
            }
            if (get_argument(request, "clarity"))
            {
                water->SetClarity(clarity);
            }

            return "{\"ok\":true,\"entity\":" + entity_to_json_compact(entity) + "}";
        }

        std::string command_entity_create_light_batch(const McpRequest& request)
        {
            const std::optional<std::string> count_arg = get_argument(request, "count");
            uint64_t count = 0;
            if (!count_arg || !parse_uint64(*count_arg, count) || count == 0 || count > 64)
            {
                return json_error("count must be between 1 and 64");
            }

            const std::vector<std::string> keys =
            {
                "name",
                "parent_id",
                "position",
                "rotation_euler",
                "scale",
                "light_type",
                "color",
                "temperature",
                "intensity",
                "range",
                "angle_degrees",
                "area_width",
                "area_height",
                "shadows",
                "volumetric",
                "draw_distance",
                "shadow_distance",
                "volumetric_distance",
                "calibrated",
                "tags",
                "semantic_id",
                "plan_element",
                "semantic_tags"
            };

            std::string created_json = "[";
            uint32_t created_count = 0;
            for (uint64_t i = 0; i < count; i++)
            {
                McpRequest item_request;
                item_request.command = "entity_create_light";
                for (const std::string& key : keys)
                {
                    const std::string batch_key = "item_" + std::to_string(i) + "_" + key;
                    const auto it = request.arguments.find(batch_key);
                    if (it != request.arguments.end())
                    {
                        item_request.arguments[key] = it->second;
                    }
                }

                const std::string item_result = command_entity_create_light(item_request);
                if (!item_succeeded(item_result))
                {
                    return json_batch_failure(
                        "failed to create light batch item",
                        "created",
                        created_json,
                        created_count,
                        i,
                        item_result
                    );
                }

                if (created_count > 0)
                {
                    created_json += ",";
                }
                created_json += item_result;
                created_count++;
            }

            std::string json = "{\"ok\":true,\"created\":" + created_json + "]";
            json += ",\"created_count\":" + std::to_string(created_count);
            json += "}";
            return json;
        }
    }

    void Register()
    {
        RegisterMcpCommand("primitive_types", [](const McpRequest&) { return command_primitive_types(); });
        RegisterMcpCommand("entity_create_empty", command_entity_create_empty);
        RegisterMcpCommand("entity_create_primitive", command_entity_create_primitive);
        RegisterMcpCommand("entity_create_primitive_batch", command_entity_create_primitive_batch);
        RegisterMcpCommand("entity_create_light", command_entity_create_light);
        RegisterMcpCommand("entity_create_light_batch", command_entity_create_light_batch);
        RegisterMcpCommand("entity_create_water", command_entity_create_water);
    }
}
