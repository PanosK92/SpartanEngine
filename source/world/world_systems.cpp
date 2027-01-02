/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "world_systems.h"
#include "roads/road_race.h"
#include "world.h"
#include "terrain/terrain_system.h"
#include "camera_controller.h"
#include "player_body.h"
#include "components/camera.h"
#include "wildlife/ambient_wildlife.h"
#include "wildlife/marine_life.h"
#include "wildlife/river_life.h"
#include "environment/ambient_atmosphere.h"
#include "roads/road_details.h"
#include "roads/street_fit.h"
#include "roads/street_snap.h"
#include "roads/street_lamps.h"
#include "../core/progress_tracker.h"
#include "../input/input.h"
#include "../profiling/profiler.h"
#include "../car/car.h"
#include "../car/car_physics.h"
#include "../car/car_render.h"
#include "../car/car_weather.h"
#include "../car/car_rain.h"
#include "../car/car_particle_wake.h"
#include "../car/car_particle_fluid.h"
#include "../physics/physics_collision_policy.h"
#include "../resource/project_paths.h"
#include "../scripting/scripting.h"
#include "../ui/world_map.h"
#include "environment/breakable_trees.h"
#include "roads/breakable_signs.h"
#include "../car/car_physics_types.h"
#include "components/spline_road_surface.h"
#include "roads/road_surface_layers.h"
#include "../../third_party/pugixml/pugixml.hpp"
namespace spartan::world_systems
{
    namespace
    {
        Config config;
        bool landscape_prepared = false;

        void companion_clear()
        {
            scripting::companion_clear();
        }

        void companion_tick(float dt)
        {
            if (World::IsLoadingFromFile())
            {
                return;
            }
            const bool is_playing = Engine::IsFlagSet(EngineMode::Playing);
            scripting::companion_tick(dt, is_playing);
            // the camera may have been moved after the world refreshed it this frame
            if (is_playing)
            {
                if (Camera* camera = World::GetCamera())
                {
                    camera->RefreshMatrices();
                }
            }
        }

        bool references_script(const pugi::xml_node& node, const std::string& script_name)
        {
            if (std::string(node.name()) == "script" && FileSystem::GetFileNameFromFilePath(node.attribute("file_path").as_string()) == script_name)
                return true;
            for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling())
            {
                if (references_script(child, script_name))
                    return true;
            }
            return false;
        }

        // a world's companion script sets up its optional systems, it runs once
        // on the main thread with the deferred scripts, before preparation builds the roads, unless an entity's script component runs it
        void queue_companion_script(const pugi::xml_node& world_node)
        {
            const std::string& world_path = World::GetFilePath();
            if (world_path.empty())
                return;
            const auto script = project_paths::companion_script(world_path, World::GetResourceDirectory());
            if (script.empty() || references_script(world_node, script.filename().string()))
                return;
            World::AddDeferredScriptInit(-1, [script_path = script.generic_string()]()
            {
                scripting::companion_load(script_path);
            });
        }
    }

    const Config& GetConfig() { return config; }
    Config& GetMutableConfig() { return config; }

    // A zero delay hands the next wildlife update to the script. A positive delay
    // retires the animal into the existing population pool until it can be placed again.
    bool ControlWildlife(Entity* entity, float respawn_delay)
    {
        if (!config.ambient_wildlife || !entity || !entity->IsActive()) return false;
        for (auto& animal : ambient_wildlife::animals)
        {
            if (animal.id != entity->GetObjectId() || !animal.placed || animal.impact) continue;
            animal.hit_body.reset();
            animal.script_controlled = respawn_delay <= 0;
            if (!animal.script_controlled)
            {
                entity->SetActive(false);
                animal.placed = false;
                animal.retry = respawn_delay;
            }
            return true;
        }
        return false;
    }

    bool GetPlayerEyes(math::Vector3& eyes, math::Vector3& forward)
    {
        using namespace player_body::detail;
        if (!state.started || !state.root || !state.animator || !World::EntityExists(state.root) || !state.root->GetActive())
            return false;
        const math::Vector3 head = state.animator->GetJointPosition("head");
        if (head == math::Vector3::Zero) return false;
        eyes = state.root->GetPosition() + state.root->GetRotation() * (head + math::Vector3(0, eye_up, -eye_forward));
        forward = -state.root->GetForward();
        return true;
    }

    Entity* GetPlayerBody()
    {
        using namespace player_body::detail;
        const bool present = state.started && state.root && World::EntityExists(state.root) && (state.root->GetActive() || state.photo);
        return present ? state.root : nullptr;
    }

    void Initialize()
    {
        road_surface::enabled = layered_road_surface::Enabled;
        road_surface::material_for = layered_road_surface::MaterialFor;
        InitializePhysicsCollisionPolicy();
        CarPhysics::Initialize();
        CameraController::Initialize();
        SP_SUBSCRIBE_TO_EVENT(EventType::InputTicked, [](const sp_variant&) {
            if (World::IsLoadingFromFile() || !Engine::IsFlagSet(EngineMode::Playing)) return;
            const bool was_open = world_map::IsOpen();
            scripting::companion_input();
            // Consume the closing click as well as input while the map is open.
            if (was_open || world_map::IsOpen()) Input::SetBlockedByUi(true);
        });
        SP_SUBSCRIBE_TO_EVENT(EventType::WorldTicked, [](const sp_variant&) {
            if (!World::IsLoadingFromFile()) TickCarWeather(static_cast<float>(Timer::GetDeltaTimeSec()));
            SP_PROFILE_CPU_START("car_render_inputs");
            SubmitCarRendering();
            SP_PROFILE_CPU_END();
            // reads the bodies the submission above just gathered
            SP_PROFILE_CPU_START("breakable_trees_tick");
            breakable_trees::Tick(static_cast<float>(Timer::GetDeltaTimeSec()));
            SP_PROFILE_CPU_END();
            SP_PROFILE_CPU_START("breakable_signs_tick");
            breakable_signs::Tick();
            SP_PROFILE_CPU_END();
            // after the world ticked and before rendering, and also during the play boot frames, so a script that
            // takes the camera on Start owns the very first frame of play
            const float dt = static_cast<float>(Timer::GetDeltaTimeSec());
            SP_PROFILE_CPU_START("world_companion_tick");
            companion_tick(dt);
            SP_PROFILE_CPU_END();
            SP_PROFILE_CPU_START("race_and_player_tick");
            road_race::Tick(dt);
            player_body::Tick(dt);
            SP_PROFILE_CPU_END();
            if (!World::IsLoadingFromFile() && Engine::IsFlagSet(EngineMode::Playing))
                scripting::companion_draw();
        });
        SP_SUBSCRIBE_TO_EVENT(EventType::WorldUnloading, [](const sp_variant&) {
            ClearCarWeather();
        });
        WorldCallbacks callbacks;
        callbacks.before_load = [] {
            companion_clear();
            player_body::Clear();
            road_race::SetCourseMargins(0, 0);
            config = {};
            landscape_prepared = false;
            Car::RegisterPrefabs();
        };
        callbacks.prepare = [](const std::vector<Entity*>& entities, const ProgressTask& progress) {
            if (!landscape_prepared)
            {
                player_body::BeginPreparation();
                if (!TerrainSystem::PrepareWorld(entities, progress))
                {
                    if (Terrain* terrain = Terrain::FindActive(); terrain && terrain->IsPopulatingProps() && road_details::preparation_keys.empty())
                    {
                        street_fit::UpdateFronts(street_fit::StreetLots());
                        road_details::Tick(0.0f, true);
                    }
                    return false;
                }
                landscape_prepared = true;
                if (street_fit::UpdateFronts(street_fit::StreetLots()))
                {
                    road_details::preparation_keys.clear();
                    road_details::preparation_signatures.clear();
                }
                // Only one rain/dirt atlas is resident. Choose the player vehicle
                // once, instead of baking the first AI car and replacing it on Play.
                CarRain::PrepareAtlas(Car::GetPlayerCar());
                ambient_wildlife::PrepareModels();
            }
            progress.SetDetail("Roadside details and guardrails");
            if (!road_details::PrepareWorld()) return false;
            street_fit::UpdatePaving();
            street_lamps::Update();
            progress.SetDetail("Preparing player animation");
            return player_body::FinishPreparation();
        };
        callbacks.before_entities_destroyed = [] { breakable_signs::Clear(false); world_map::Clear(); road_race::Clear(); companion_clear(); player_body::Clear(); Car::ShutdownAll(); };
        callbacks.after_entities_destroyed = [] {
            vehicle_particle_wake::Clear();
            vehicle_particle_fluid::Clear();
            marine_life::Clear(false);
            river_life::Clear(false);
            ambient_wildlife::Clear(false, true);
            ambient_atmosphere::Clear(false);
            road_details::Clear();
            street_fit::Clear();
            street_snap::Clear();
            street_lamps::Clear();
            breakable_trees::Clear();
            vegetation_interaction::Clear();
            config = {};
            landscape_prepared = false;
        };
        callbacks.stop_play = [] {
            world_map::Clear();
            road_race::Clear();
            player_body::Stop();
            scripting::companion_stop();
            breakable_signs::Clear(true);
            breakable_trees::RestoreAll();
            vegetation_interaction::Clear();
            vehicle_particle_wake::Clear();
            vehicle_particle_fluid::Clear();
            ambient_wildlife::Clear(true);
            ambient_atmosphere::Clear(true);
            for (Car* car : Car::GetAll())
            {
                if (car) car->PrepareForPlayStop();
            }
        };
        callbacks.before_tick = [](float dt) { CarPhysics::BeginTireDeformationBatch(); ambient_wildlife::Tick(dt); };
        callbacks.after_pretick = [] { CarPhysics::FlushTireDeformationBatch(); };
        // leaves and the car wake run in the editor too, so shots can be framed and tuned without entering play
        callbacks.after_tick = [](float dt)
        {
            SP_PROFILE_CPU_START("road_details_tick");
            road_details::Tick(dt);
            street_snap::Tick(dt);
            street_fit::Tick(dt);
            street_lamps::Tick(dt);
            SP_PROFILE_CPU_END();
            if (!Engine::IsFlagSet(EngineMode::Paused))
            {
                SP_PROFILE_CPU_START("ambient_atmosphere_tick");
                ambient_atmosphere::Tick(dt);
                SP_PROFILE_CPU_END();
                SP_PROFILE_CPU_START("marine_life_tick");
                marine_life::Tick(dt);
                river_life::Tick(dt);
                SP_PROFILE_CPU_END();
            }
            SP_PROFILE_CPU_START("vehicle_particle_wake_tick");
            vehicle_particle_wake::Tick(dt);
            SP_PROFILE_CPU_END();
            SP_PROFILE_CPU_START("vehicle_particle_fluid_tick");
            vehicle_particle_fluid::Tick();
            SP_PROFILE_CPU_END();
            Car::TickShowroomPanel();
        };
        callbacks.controls = [] { CameraController::Tick(); };
        callbacks.load = [](pugi::xml_node& node) {
            config.map_title = node.attribute("map_title").as_string();
            queue_companion_script(node);
        };
        callbacks.save = [](pugi::xml_node& node) {
            street_snap::SavePlants();
            if (!config.map_title.empty())
                node.append_attribute("map_title") = config.map_title.c_str();
        };
        World::SetCallbacks(callbacks);
    }
}
