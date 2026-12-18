/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===========================
#include "pch.h"
#include <sol/sol.hpp>
#include "scripting.h"
#include "scripting_internal.h"
#include "visual/visual_api_reflection.h"
#include "../world/world.h"
#include "../world/entity.h"
#include "../world/environment/weather.h"
#include "../world/world_systems.h"
#include "../world/player_motion.h"
#include "../world/roads/road_race.h"
#include "scripting_environment_rules.h"
#include "scripting_road_race.h"
#include "../ui/world_map.h"
#include "../world/components/camera.h"
#include "../world/components/light.h"
#include "../physics/physics_world.h"
#include "../world/components/render.h"
#include "../rendering/renderer.h"
#include "../geometry/mesh.h"
#include "../input/input.h"
#include "../math/ray.h"
//======================================

//= NAMESPACES ================
using namespace std;
using namespace spartan::math;
//=============================

namespace spartan::scripting
{
    namespace
    {
        // a renderable's triangles in its own space, kept so hovering every frame does not copy its mesh every frame
        struct pick_geometry
        {
            const Mesh* mesh      = nullptr;
            uint32_t index_offset = 0;
            uint32_t index_count  = 0;
            vector<Vector3> positions;
            vector<uint32_t> indices;
        };
        unordered_map<uint64_t, pick_geometry> pick_cache;

        const pick_geometry& get_pick_geometry(Entity* entity, Render* render)
        {
            pick_geometry& geometry = pick_cache[entity->GetObjectId()];
            if (geometry.mesh != render->GetMesh() || geometry.index_offset != render->GetIndexOffset() || geometry.index_count != render->GetIndexCount())
            {
                geometry.mesh         = render->GetMesh();
                geometry.index_offset = render->GetIndexOffset();
                geometry.index_count  = render->GetIndexCount();
                geometry.positions.clear();
                geometry.indices.clear();

                vector<RHI_Vertex_PosTexNorTan> vertices;
                render->GetGeometry(&geometry.indices, &vertices);
                geometry.positions.reserve(vertices.size());
                for (const RHI_Vertex_PosTexNorTan& vertex : vertices)
                {
                    geometry.positions.emplace_back(vertex.pos[0], vertex.pos[1], vertex.pos[2]);
                }
            }
            return geometry;
        }

        // the nearest front facing triangle of root or its descendants along the ray, instanced renderables are skipped
        sol::object pick(const Vector3& origin, const Vector3& direction, float max_distance, Entity* root)
        {
            if (!root || direction.LengthSquared() == 0.0f)
            {
                return sol::lua_nil;
            }

            // stale entries belong to removed entities, they are only memory, so a full cache is simply dropped
            if (pick_cache.size() > 512)
            {
                pick_cache.clear();
            }

            const Vector3 world_direction = direction.Normalized();
            const Ray ray(origin, world_direction);

            vector<Entity*> entities;
            entities.push_back(root);
            root->GetDescendants(&entities);

            vector<pair<float, Entity*>> candidates;
            for (Entity* entity : entities)
            {
                Render* render = entity->IsActive() ? entity->GetComponent<Render>() : nullptr;
                if (!render || render->HasInstancing() || !render->GetMesh())
                {
                    continue;
                }

                const float distance = ray.HitDistance(render->GetBoundingBox());
                if (distance < max_distance)
                {
                    candidates.emplace_back(distance, entity);
                }
            }
            sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

            float best_distance = max_distance;
            Entity* best_entity = nullptr;
            for (const auto& [box_distance, entity] : candidates)
            {
                if (box_distance >= best_distance)
                {
                    break;
                }

                // the triangles stay in mesh space, the ray goes there instead, an affine map keeps the order of hits along it
                const Matrix to_local      = entity->GetMatrix().Inverted();
                const Vector3 local_origin = origin * to_local;
                const Vector3 local_step   = (origin + world_direction) * to_local - local_origin;
                const float local_scale    = local_step.Length();
                if (local_scale <= 0.0f)
                {
                    continue;
                }
                const Ray local_ray(local_origin, local_step);

                const pick_geometry& geometry = get_pick_geometry(entity, entity->GetComponent<Render>());
                for (size_t i = 0; i + 2 < geometry.indices.size(); i += 3)
                {
                    const float local_distance = local_ray.HitDistance(geometry.positions[geometry.indices[i]], geometry.positions[geometry.indices[i + 1]], geometry.positions[geometry.indices[i + 2]]);
                    const float distance       = local_distance / local_scale;
                    if (distance < best_distance)
                    {
                        best_distance = distance;
                        best_entity   = entity;
                    }
                }
            }

            if (!best_entity)
            {
                return sol::lua_nil;
            }

            sol::state_view lua = get_state();
            sol::table result   = lua.create_table();
            result["entity"]    = best_entity;
            result["position"]  = origin + world_direction * best_distance;
            result["distance"]  = best_distance;
            return result;
        }
    }

    void register_world(sol::state_view state)
    {
        visual::table WorldTable(state, "World");
        WorldTable["GetName"]                   = &World::GetName;
        WorldTable["GetFilePath"]               = &World::GetFilePath;
        WorldTable["GetBoundingBox"]            = &World::GetBoundingBox;
        WorldTable["GetEntities"]               = []() -> sol::table
        {
            sol::state_view lua = get_state();
            sol::table result = lua.create_table();
            const std::vector<Entity*>& entities = World::GetEntities();
            for (size_t i = 0; i < entities.size(); i++)
            {
                result[i + 1] = entities[i];
            }
            return result;
        };
        WorldTable["GetEntitiesWithTag"] = [](const string& tag, sol::optional<bool> prefix) -> sol::table
        {
            sol::table result = get_state().create_table();
            size_t index = 1;
            for (Entity* entity : World::GetEntities())
            {
                if (!entity || entity->GetTags().empty()) continue;
                for (const string& value : entity->GetTags())
                {
                    if (prefix.value_or(false) ? value.starts_with(tag) : value == tag)
                    {
                        result[index++] = entity;
                        break;
                    }
                }
            }
            return result;
        };
        WorldTable["GetEntitiesLights"]         = []() -> sol::table
        {
            sol::state_view lua = get_state();
            sol::table result = lua.create_table();
            const std::vector<Entity*>& entities = World::GetEntitiesLights();
            size_t out_index = 1;
            for (Entity* entity : entities)
            {
                if (entity && entity->GetActive())
                {
                    result[out_index++] = entity;
                }
            }
            return result;
        };
        WorldTable["CreateEntity"]              = &World::CreateEntity;
        WorldTable["RemoveEntity"]              = &World::RemoveEntity;
        WorldTable["GetLightCount"]             = &World::GetLightCount;
        WorldTable["GetAudioSourceCount"]       = &World::GetAudioSourceCount;
        WorldTable["GetTimeOfDay"]              = &World::GetTimeOfDay;
        WorldTable["SetTimeOfDay"]              = &World::SetTimeOfDay;
        WorldTable["GetWind"]                   = &World::GetWind;
        WorldTable["SetWind"]                   = &World::SetWind;
        WorldTable["GetPuddliness"]             = &World::GetPuddliness;
        WorldTable["SetPuddliness"]             = &World::SetPuddliness;
        WorldTable["SetRain"] = &Environment::SetRain;
        WorldTable["GetRain"] = &Environment::GetRain;
        WorldTable["GetWetness"] = &Weather::GetWetness;
        WorldTable["SetWetness"] = &Weather::SetWetness;
        WorldTable["SetCloudCoverage"] = &Environment::SetCloudCoverage;
        WorldTable["GetCloudCoverage"] = &Environment::GetCloudCoverage;
        WorldTable["SetDateUtc"] = &Environment::SetDate;
        WorldTable["GetAirTemperature"] = []() { return World::GetEnvironment().air_temperature; };
        WorldTable["GetRoadTemperature"] = []() { return World::GetEnvironment().road_temperature; };
        WorldTable["GetDirectionalLight"]       = &World::GetDirectionalLight;
        WorldTable["GetDaylightIlluminance"]    = &World::GetDaylightIlluminance;
        WorldTable["GetOceanHeight"]            = [](float x, float z) -> sol::optional<float>
        {
            float height = 0.0f;
            if (Renderer::GetOceanHeight(x, z, height))
            {
                return height;
            }
            return sol::nullopt;
        };
        WorldTable["GetCameraEntity"]           = []() -> Entity*
        {
            Camera* camera = World::GetCamera();
            return camera ? camera->GetEntity() : nullptr;
        };
        // an entity with a camera component takes over the view until SetActiveCamera(nil)
        WorldTable["SetActiveCamera"] = [](sol::optional<Entity*> entity)
        {
            World::SetActiveCamera(entity.value_or(nullptr));
        };
        WorldTable["GetActiveCameraOverride"] = &World::GetActiveCameraOverride;
        WorldTable["GetEntityByName"] = [](const std::string& name) -> Entity*
        {
            for (Entity* entity : World::GetEntities())
            {
                if (entity && entity->GetObjectName() == name)
                {
                    return entity;
                }
            }

            return nullptr;
        };
        // ids exceed lua number precision, so they pass as strings
        WorldTable["GetEntityById"] = [](const std::string& id) -> Entity*
        {
            return World::GetEntityById(std::strtoull(id.c_str(), nullptr, 10));
        };
        WorldTable["Raycast"] = [](const Vector3& origin, const Vector3& direction, float max_distance) -> sol::object
        {
            Vector3 hit_position;
            Entity* hit_entity = nullptr;
            if (PhysicsWorld::RaycastStatic(origin, direction, max_distance, hit_position, hit_entity) && hit_entity)
            {
                sol::state_view lua = get_state();
                sol::table result = lua.create_table();
                result["entity"]   = hit_entity;
                result["position"] = hit_position;
                return result;
            }
            return sol::lua_nil;
        };
        // the ray from the camera through the mouse cursor, nil while the cursor is outside the viewport
        WorldTable["GetCursorRay"] = []() -> tuple<sol::object, sol::object>
        {
            Camera* camera = World::GetCamera();
            if (!camera || !camera->GetEntity() || !Input::GetMouseIsInViewport())
            {
                return { sol::lua_nil, sol::lua_nil };
            }

            // the ray carries a far plane point in its direction field
            const Ray ray           = camera->ComputeRay(Input::GetMousePositionRelativeToEditorViewport());
            const Vector3 direction = (ray.GetDirection() - ray.GetStart()).Normalized();
            sol::state_view lua     = get_state();
            return { sol::make_object(lua, ray.GetStart()), sol::make_object(lua, direction) };
        };
        // triangle exact, against the rendered meshes of root and its descendants: { entity, position, distance } or nil
        WorldTable["Pick"] = [](const Vector3& origin, const Vector3& direction, float max_distance, Entity* root) -> sol::object
        {
            return pick(origin, direction, max_distance, root);
        };
        // outlines an entity and its descendants while playing, nil clears it
        WorldTable["SetHighlight"] = [](sol::optional<Entity*> entity)
        {
            Renderer::SetGameplayHighlight(entity && entity.value() ? entity.value()->GetObjectId() : 0);
        };

        // shapes drawn over the scene for one frame, call them every tick
        visual::table DebugTable(state, "Debug");
        DebugTable["DrawLine"] = [](const Vector3& from, const Vector3& to, const Vector4& color)
        {
            const Color c(color.x, color.y, color.z, color.w);
            Renderer::DrawLine(from, to, c, c);
        };
        DebugTable["DrawTriangle"] = [](const Vector3& a, const Vector3& b, const Vector3& c, const Vector4& color)
        {
            Renderer::DrawTriangleFilled(a, b, c, Color(color.x, color.y, color.z, color.w));
        };
        DebugTable["DrawCircle"] = [](const Vector3& center, float radius, const Vector4& color)
        {
            Renderer::DrawCircle(center, Vector3::Up, radius, 32, Color(color.x, color.y, color.z, color.w));
        };
    }

    void register_world_systems(sol::state_view lua)
    {
        visual::table map(lua, "WorldMap");
        map["IsOpen"]           = &world_map::IsOpen;
        map["SetRoadOverlay"]   = &world_map::SetRoadOverlay;
        map["SetRoadHighlight"] = &world_map::SetRoadHighlight;
        map["GetNearestRoad"]   = &world_map::GetNearestRoad;
        map["SetOpen"]          = &world_map::SetOpen;
        map["GetFocus"]         = &world_map::GetFocus;
        map["GetBounds"]        = &world_map::GetBounds;
        map["GetTitle"]         = []() { return world_systems::GetConfig().map_title; };
        map["Project"]          = &world_map::Project;
        map["Unproject"]        = &world_map::Unproject;
        map["DrawRoute"]        = &world_map::DrawRoute;
        map["DrawSurface"]      = [](const Vector4& rect, const Vector2& center, const Vector2& up,
                                     float scale, float ui_scale, sol::table palette)
        {
            return world_map::DrawSurface(rect, center, up, scale, ui_scale, {
                palette.get<Vector4>("ocean"), palette.get<Vector4>("building"), palette.get<Vector4>("outline"),
                palette.get<Vector4>("main"), palette.get<Vector4>("road"), palette.get<Vector4>("muted"),
                palette.get<Vector4>("highlight")
            });
        };

        visual::table race(lua, "RoadRace");
        race["IsActive"] = &road_race::ConsumesCarInput;
        race["SetEventInfo"] = &road_race::SetEventInfo;
        race["SetResultInfo"] = &road_race::SetResultInfo;
        race["ConsumeResult"] = [](sol::this_state state) -> sol::object
        {
            road_race::Result result;
            if (!road_race::ConsumeResult(result)) return sol::lua_nil;
            return sol::state_view(state).create_table_with("id", result.id, "place", result.place, "time", result.time);
        };

        register_road_race(race);
        visual::table table(lua, "WorldSystems");
        register_environment_rules(table);
        table["SetAmbientWildlife"]   = [](bool enabled) { world_systems::GetMutableConfig().ambient_wildlife = enabled; };
        table["SetWildlifePopulation"] = [](const std::string& species, int count, sol::optional<float> radius, sol::optional<sol::table> tags)
        {
            auto& population = world_systems::GetMutableConfig().wildlife[species];
            population.count = std::clamp(count, 0, 12);
            population.radius = std::max(0.0f, radius.value_or(0.0f));
            population.habitat_tags.clear();
            if (tags)
                for (const auto& [key, value] : *tags)
                    if (value.is<std::string>())
                        population.habitat_tags.push_back(value.as<std::string>());
        };
        table["ControlWildlife"]      = &world_systems::ControlWildlife;
        table["SetAmbientAtmosphere"] = [](bool enabled) { world_systems::GetMutableConfig().ambient_atmosphere = enabled; };
        table["SetRoadDetails"]       = [](bool enabled) { world_systems::GetMutableConfig().road_details = enabled; };
        table["SetPlayerModel"]       = [](const std::string& path) { world_systems::GetMutableConfig().player_model = path; };
        table["GetPlayerModel"]           = &world_systems::GetPlayerModel;
        table["GetPlayerEyeOffset"]       = [] { return Vector3(0, player_motion::eye_up, -player_motion::eye_forward); };
        table["GetPlayerPortraitOffset"]  = [] { return player_motion::portrait_back; };
        table["GetPlayerPalmOffset"]      = [] { return Vector3(0, player_motion::palm_along, player_motion::palm_depth); };
        table["GetPlayerStrideSpeed"]     = &player_motion::speed;
        table["GetPlayerStrideDirection"] = &player_motion::direction;
        table["SetWatermarkText"]     = [](const std::string& text) { world_systems::GetMutableConfig().watermark_text = text; };
        table["SetLayeredRoads"]      = [](const std::string& parent_name, const std::string& material_dir, sol::optional<std::string> material_prefix)
        {
            world_systems::Config& config        = world_systems::GetMutableConfig();
            config.layered_roads_parent          = parent_name;
            config.layered_roads_material_dir    = material_dir;
            config.layered_roads_material_prefix = material_prefix.value_or("road");
        };
    }
}
