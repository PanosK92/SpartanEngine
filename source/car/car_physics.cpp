
/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================================
#include "pch.h"
#include "car_physics_state.h"
#include "car_physics.h"
#include "../profiling/world_work.h"
#include "../world/components/spline.h"
#include <unordered_set>
#include "../world/components/physics.h"
#include "../profiling/profiler.h"
#include "../world/components/render.h"
#include "../world/components/camera.h"
#include "../world/components/terrain.h"
#include "../world/entity.h"
#include "../rhi/vertex.h"
#include "../physics/physics_world.h"
#include "car.h"
#include "car_simulation.h"
#include "car_calibration.h"
#include "car_chassis_collision.h"
#include "../world/environment/weather.h"
#include "../world/terrain/terrain_deformation.h"
#include "../world/environment/ocean_wake.h"
#include "../geometry/mesh.h"
#include "../geometry/generated_cache.h"
#include "../geometry/geometry_processing.h"
#include "../rendering/renderer.h"
#include "../rendering/materials/material.h"
#include "../rendering/resources/geometry_buffer.h"
#include "../core/progress_tracker.h"
#include "../core/thread_pool.h"
SP_WARNINGS_OFF
#ifdef DEBUG
    #define _DEBUG 1
    #undef NDEBUG
#else
    #define NDEBUG 1
    #undef _DEBUG
#endif
#define PX_PHYSX_STATIC_LIB
#include <physx/PxPhysicsAPI.h>
#include "../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//============================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
using namespace physx;
//============================

#include "../physics/physics_conversions.h"
using namespace spartan::physics_detail;

namespace spartan
{
    struct TireDeformationBatch
    {
        std::vector<std::function<void()>> skin, uploads;
        std::unique_ptr<TireVisualState> pending;
    };

    namespace
    {
        struct PendingTire { uint64_t car, wheel; int index; };
        std::vector<PendingTire> pending_tires;
        bool defer_tire_deformation = false;
    }

    struct TireVisualState
    {
        struct BoundVertex
        {
            car::tire_cage::binding weights;
            Vector3 position, tangent, bitangent;
            uint32_t vertex_index;
        };
        struct Part
        {
            uint64_t entity_id;
            uint64_t source_hash = 0;
            std::shared_ptr<Mesh> source, mesh;
            std::shared_ptr<const std::vector<RHI_Vertex_PosTexNorTan>> rest_vertices;
            uint32_t submesh;
            Matrix to_wheel, from_wheel;
            // Bindings are grouped by cage cell so unchanged arcs are never scanned.
            std::vector<BoundVertex> vertices;
            std::array<uint32_t, car::tire_cage::node_count + 1> cell_offsets{};
            static constexpr uint32_t upload_block_size = 256;
            std::array<std::vector<uint32_t>, car::tire_cage::node_count> cell_blocks;
            std::vector<uint8_t> dirty_blocks;
            std::array<Vector3, car::tire_cage::node_count> local_displacement;
            std::array<uint16_t, car::tire_cage::node_count> dirty_cells;
        };
        car::tire_cage cage;
        std::vector<Part> parts;
        bool deformed = false, has_shape = false;
        Vector3 previous_normal;
        float previous_distance = 0, previous_peak_loss = 0;
        float previous_pressure = 0, previous_reference_stiffness = 0;
        std::array<bool, car::tire_cage::node_count> active_cells{};
    };

    VehiclePhysicsState& CarPhysics::VehicleState() const
    {
        if (!m_vehicle) m_vehicle.reset(new VehiclePhysicsState());
        return *m_vehicle;
    }

    bool CarPhysics::IsVehicleSimulationActive() const
    { return VehicleState().vehicle_simulation_active; }

    bool CarPhysics::IsParked() const
    {
        const auto* owner = GetCar();
        const auto* simulation = GetVehicleSimulation();
        return owner && !owner->IsOccupied() && !owner->IsExternallyControlled() && !(simulation && simulation->dyno.mounted);
    }

    bool CarPhysics::IsCombustionEngineRunning() const
    {
        // A parked car retains its idle RPM. Check ownership even before the first physics step.
        const auto* simulation = GetVehicleSimulation();
        return simulation && IsVehicleSimulationActive() && !IsParked() && simulation->get_engine_running()
            && simulation->get_spec().engine_peak_torque > 0.0f;
    }

    void CarPhysics::SetVehicleBrakeReverseEnabled(bool enabled)
    { VehicleState().vehicle_brake_reverse_enabled = enabled; }

    bool CarPhysics::GetVehicleBrakeReverseEnabled() const
    { return VehicleState().vehicle_brake_reverse_enabled; }

    void CarPhysics::SetVehicleFullSteeringLock(bool enabled)
    { VehicleState().vehicle_full_steering_lock = enabled; }

    void CarPhysics::SetVehicleRoadSurface(const math::Vector3& position, const math::Vector3& tangent)
    {
        VehicleState().vehicle_road_surface = true;
        VehicleState().vehicle_road_position = position;
        VehicleState().vehicle_road_tangent = tangent;
        const math::Vector3 across(tangent.z, 0.0f, -tangent.x);
        VehicleState().vehicle_road_normal = math::Vector3::Cross(tangent, across).Normalized();
    }

    VehicleSimMode CarPhysics::GetVehicleSimMode() const
    { return VehicleState().vehicle_sim_mode; }

    Entity* CarPhysics::GetChassisEntity() const
    { return VehicleState().chassis_entity; }

    float CarPhysics::GetWheelRadius() const
    { return VehicleState().wheel_radius; }

    void CarPhysics::SetCar(class Car* car)
    { VehicleState().car = car; }

    class Car* CarPhysics::GetCar() const
    { return m_vehicle ? m_vehicle->car : nullptr; }

    car::Simulation* CarPhysics::GetVehicleSimulation() const
    { return m_vehicle ? m_vehicle->vehicle_simulation.get() : nullptr; }

    void VehiclePhysicsDeleter::operator()(VehiclePhysicsState* state) const { delete state; }

    void RegisterVehicleContacts()
    {
        static ::car::contact_give_callback contact_give; // stateless
        PhysicsWorld::SetContactModifier(&contact_give, &contact_give);
        PhysicsWorld::SetContactObserver([](const PxContactPairHeader& header, const PxContactPair* pairs, uint32_t pair_count) {
            Entity* entities[] = {
                header.actors[0] ? static_cast<Entity*>(header.actors[0]->userData) : nullptr,
                header.actors[1] ? static_cast<Entity*>(header.actors[1]->userData) : nullptr
            };
            // Preserve the full solver impulse, including contacts with anonymous static geometry.
            for (uint32_t i = 0; i < pair_count; ++i)
            {
                PxVec3 impulse(0);
                vector<PxContactPairPoint> contacts(pairs[i].contactCount);
                const PxU32 count = contacts.empty() ? 0 : pairs[i].extractContacts(contacts.data(), static_cast<PxU32>(contacts.size()));
                for (PxU32 j = 0; j < count; ++j) impulse += contacts[j].impulse;
                for (uint32_t actor = 0; actor < 2; ++actor)
                    if (entities[actor]) if (auto* physics = entities[actor]->GetComponent<Physics>())
                        if (auto* body = dynamic_cast<CarPhysics*>(physics->GetCustomBody()))
                        if (auto* simulation = body->GetVehicleSimulation())
                            simulation->record_contact_impulse(actor == 0 ? impulse : -impulse,
                                entities[1 - actor] ? entities[1 - actor]->GetObjectId() : 0, count, unsigned(pairs[i].flags));
            }
            uint32_t chassis_mask = 0;
            for (uint32_t actor = 0; actor < 2; ++actor)
                if (entities[actor]) if (auto* physics = entities[actor]->GetComponent<Physics>())
                    if (auto* body = dynamic_cast<CarPhysics*>(physics->GetCustomBody()))
                        if (auto* simulation = body->GetVehicleSimulation())
                        if (simulation->get_body() == header.actors[actor]) chassis_mask |= 1u << actor;
            return chassis_mask;
        });
    }

    VehiclePhysicsState::VehiclePhysicsState() = default;
    VehiclePhysicsState::~VehiclePhysicsState() = default;

    namespace
    {
        // Writing a pose refits the broadphase and the query tree. The velocity already follows the lane, so
        // the pose is only corrected once it is a millimetre or a sixth of a degree off.
        void set_pose_if_moved(PxRigidDynamic* body, const PxTransform& pose)
        {
            const PxTransform current = body->getGlobalPose();
            if ((current.p - pose.p).magnitudeSquared() > 1e-6f || fabsf(current.q.dot(pose.q)) < 1.0f - 1e-6f)
            {
                body->setGlobalPose(pose);
            }
        }

        // Resolve generated collision entities before the legacy name fallback.
        car::surface_type classify_ground_actor(const PxRigidActor* actor)
        {
            if (!actor || !actor->userData)
            {
                return car::surface_asphalt;
            }

            Entity* entity = static_cast<Entity*>(actor->userData);
            if (Terrain::FromCollider(entity))
            {
                return car::surface_dirt;
            }
            if (entity->GetObjectName() == "spline_road_shoulder")
                return car::surface_gravel;
            if (entity->GetObjectName() == "spline_sidewalk")
                return car::surface_concrete;
            if (Render* render = entity->GetComponent<Render>())
            {
                if (Material* material = render->GetMaterial())
                {
                    if (material->GetProperty(MaterialProperty::IsRoadSurface) > 0.0f)
                        return car::surface_asphalt;
                }
            }

            string name = entity->GetObjectName();
            for (char& c : name)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }

            if (name.find("ice") != string::npos || name.find("snow") != string::npos)
            {
                return car::surface_ice;
            }
            if (name.find("grass") != string::npos || name.find("lawn") != string::npos)
            {
                return car::surface_grass;
            }
            if (name.find("dirt") != string::npos || name.find("soil") != string::npos || name.find("mud") != string::npos)
            {
                return car::surface_dirt;
            }
            if (name.find("gravel") != string::npos || name.find("sand") != string::npos)
            {
                return car::surface_gravel;
            }
            if (name.find("wet") != string::npos || name.find("puddle") != string::npos)
            {
                return car::surface_wet_asphalt;
            }
            if (name.find("concrete") != string::npos)
            {
                return car::surface_concrete;
            }
            return car::surface_asphalt;
        }

        float resolve_water_depth(const PxVec3& point, car::surface_type surface)
        {
            // a surface authored as wet already carries its friction, ice is frozen water
            if (surface == car::surface_ice || surface == car::surface_wet_asphalt)
            {
                return 0.0f;
            }

            const bool porous = surface == car::surface_dirt || surface == car::surface_grass || surface == car::surface_gravel;
            // The puddle field and shelter grid stay in world space when the physics scene rebases.
            const Vector3 map = PhysicsWorld::ToWorldPosition(Vector3(point.x, point.y, point.z));
            float depth       = Weather::GetWaterDepth(map, porous);

            // on the sea bed the tire stands in the ocean, any depth past a flooded tread grips the same, the
            // hull and tire drag in CarWater carry the rest of what deep water does to the car
            float sea_level = 0.0f;
            if (Renderer::HasWater() && Renderer::GetWaterLevel(map, sea_level) && map.y < sea_level + 6.0f)
            {
                float water = 0.0f;
                if (Renderer::GetWaterHeight(map, water))
                {
                    depth = max(depth, min(water + OceanWake::SampleHeight(map.x, map.z) - map.y, 0.01f));
                }
            }
            return depth;
        }

        // only the terrain gives, roads, shoulders and props keep their surface
        bool is_deformable_ground(const PxRigidActor* actor)
        {
            if (!actor || !actor->userData)
            {
                return false;
            }
            Entity* entity = static_cast<Entity*>(actor->userData);
            const Physics* physics = entity->GetComponent<Physics>();
            return entity->GetComponent<Terrain>() || (physics && physics->GetBodyType() == BodyType::Heightfield);
        }

        bool resolve_soil(const PxRigidActor* actor, const PxVec3& normal, const PxVec3* points, int count, car::soil_sample* samples)
        {
            if (!TerrainDeformation::IsEnabled() || !is_deformable_ground(actor))
            {
                return false;
            }
            Vector3 places[car::tire_strip_nodes];
            count = min(count, car::tire_strip_nodes);
            for (int i = 0; i < count; i++)
            {
                places[i] = Vector3(points[i].x, points[i].y, points[i].z);
            }
            return TerrainDeformation::SampleSoil(Vector3(normal.x, normal.y, normal.z), places, count, samples);
        }

        mutex active_vehicles_mutex;
        vector<CarPhysics*> active_vehicles;

        void register_active_vehicle(CarPhysics* vehicle)
        {
            bool register_callback = false;
            {
                lock_guard<mutex> lock(active_vehicles_mutex);
                if (find(active_vehicles.begin(), active_vehicles.end(), vehicle) == active_vehicles.end())
                {
                    active_vehicles.push_back(vehicle);
                }
                register_callback = active_vehicles.size() == 1;
            }
            if (register_callback)
            {
                PhysicsWorld::RegisterStepCallback(&active_vehicles, CarPhysics::TickAllVehiclesSubstep);
            }
        }

        void unregister_active_vehicle(CarPhysics* vehicle)
        {
            bool unregister_callback = false;
            {
                lock_guard<mutex> lock(active_vehicles_mutex);
                active_vehicles.erase(remove(active_vehicles.begin(), active_vehicles.end(), vehicle), active_vehicles.end());
                unregister_callback = active_vehicles.empty();
            }
            if (unregister_callback)
            {
                PhysicsWorld::UnregisterStepCallback(&active_vehicles);
            }
        }
    }
    car::Simulation* CarPhysics::EnsureVehicleSimulation()
    {
        if (!VehicleState().vehicle_simulation)
        {
            VehicleState().vehicle_simulation = make_unique<car::Simulation>();
            VehicleState().vehicle_simulation->set_telemetry_path("car_telemetry_" + to_string(GetEntity()->GetObjectId()) + ".csv");
        }
        return VehicleState().vehicle_simulation.get();
    }

    uint32_t CarPhysics::GetVehicleCollisionGroup() const
    {
        return VehicleState().vehicle_simulation ? VehicleState().vehicle_simulation->multibody_collision_group() : 0;
    }

    void CarPhysics::Tick(bool is_playing)
    {
        CountWorldWork(WorldWork::physics_vehicle_updates);
        if (!VehicleState().vehicle_simulation_active || !GetVehicleSimulation() || !GetVehicleSimulation()->get_body())
        {
            return;
        }

        PxRigidActor* actor = GetVehicleSimulation()->get_body();

        if (is_playing)
        {
            // Pause full multibody simulation on unoccupied, unspectated parked cars far from the camera
            // (well inside the 120 m static collision radius so they freeze cleanly on their floor and
            // never keep 150+ rigid bodies and 240+ TGS constraints solving kilometres away).
            if (VehicleState().vehicle_sim_mode == VehicleSimMode::Full)
            {
                const bool idle_parked = VehicleState().car &&
                    !VehicleState().car->IsOccupied() &&
                    !VehicleState().car->IsSpectated() &&
                    !VehicleState().car->IsExternallyControlled() &&
                    !GetVehicleSimulation()->dyno.mounted;
                // A driver that waits in traffic far away freezes the same way until it touches the throttle.
                bool queued = false;
                if (VehicleState().car && VehicleState().car->GetAiDriver() && VehicleState().car->IsExternallyControlled() &&
                    !VehicleState().car->IsOccupied() && !VehicleState().car->IsSpectated() && !GetVehicleSimulation()->dyno.mounted)
                {
                    const bool still = GetVehicleSimulation()->get_throttle_target() < 0.02f && (VehicleState().vehicle_distance_paused || GetVehicleSimulation()->get_body()->getLinearVelocity().magnitudeSquared() < 0.1f * 0.1f);
                    VehicleState().vehicle_queued_time = still ? VehicleState().vehicle_queued_time + static_cast<float>(Timer::GetDeltaTimeSec()) : 0.0f;
                    queued = VehicleState().vehicle_queued_time > 1.0f;
                }
                Camera* camera = World::GetCamera();
                if ((idle_parked || queued) && camera)
                {
                    Vector3 delta = GetEntity()->GetPosition() - camera->GetEntity()->GetPosition();
                    delta.y = 0.0f;
                    const float dist_sq = delta.LengthSquared();
                    if (!VehicleState().vehicle_distance_paused && dist_sq > 70.0f * 70.0f)
                    {
                        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
                        GetVehicleSimulation()->set_simulation_enabled(false);
                        VehicleState().vehicle_distance_paused = true;
                    }
                    else if (VehicleState().vehicle_distance_paused && dist_sq < 55.0f * 55.0f)
                    {
                        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
                        GetVehicleSimulation()->set_simulation_enabled(true);
                        VehicleState().vehicle_distance_paused = false;
                    }
                }
                else if (VehicleState().vehicle_distance_paused)
                {
                    lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
                    GetVehicleSimulation()->set_simulation_enabled(true);
                    VehicleState().vehicle_distance_paused = false;
                }

                if (VehicleState().vehicle_distance_paused)
                {
                    if (VehicleState().car)
                    {
                        VehicleState().car->Tick();
                    }
                    return;
                }
            }

            // driven from PhysicsWorld's substep callback so forces stay in lockstep with the integration, otherwise the chassis wobbles

            // get the raw physx pose, this is the same pose used by the wheel debug shapes
            Vector3 physics_pos;
            Quaternion physics_rot;
            from_px_transform(actor->getGlobalPose(), physics_pos, physics_rot);

            // render the latest completed physics pose without prediction or blending
            VehicleState().vehicle_physics_position = physics_pos;
            VehicleState().vehicle_physics_rotation = physics_rot;
            VehicleState().vehicle_render_position  = physics_pos;
            VehicleState().vehicle_render_rotation  = physics_rot;
            GetEntity()->SetPositionAndRotation(physics_pos, physics_rot);

            // update wheel visuals
            if (VehicleState().vehicle_sim_mode == VehicleSimMode::Cheap)
            {
                UpdateCheapWheelTransforms();
            }
            else
            {
                UpdateWheelTransforms();
            }

            // tick the car (input, camera, sounds, telemetry)
            if (VehicleState().car)
            {
                VehicleState().car->Tick();
            }
        }
        else
        {
            if (VehicleState().vehicle_distance_paused)
            {
                lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
                GetVehicleSimulation()->set_simulation_enabled(true);
                VehicleState().vehicle_distance_paused = false;
            }
            for (int i = 0; i < 4; ++i)
                if (VehicleState().tire_visuals[i]) UpdateTireDeformation(i, false);

            // editor mode: sync entity -> physx, reset velocities
            VehicleState().wheel_offsets_synced      = false;

            VehicleState().vehicle_physics_position  = GetEntity()->GetPosition();
            VehicleState().vehicle_physics_rotation  = GetEntity()->GetRotation();
            VehicleState().vehicle_render_position   = VehicleState().vehicle_physics_position;
            VehicleState().vehicle_render_rotation   = VehicleState().vehicle_physics_rotation;

            // the assembly is built where the car was created, moving only the chassis would leave it there for play
            GetVehicleSimulation()->set_assembly_pose(to_px_transform(GetEntity()->GetPosition(), GetEntity()->GetRotation()));

            // still tick so play stop can restore skeleton body visibility and m_was_playing
            if (VehicleState().car)
            {
                VehicleState().car->Tick();
            }
        }
    }

    void CarPhysics::TickAllVehiclesSubstep(float dt)
    {
        static vector<CarPhysics*> vehicles;
        static vector<car::Simulation*> probe_sims;
        vehicles.clear();
        {
            lock_guard<mutex> lock(active_vehicles_mutex);
            vehicles = active_vehicles;
        }
        if (vehicles.empty())
        {
            return;
        }

        probe_sims.clear();
        PxScene* scene = nullptr;
        for (CarPhysics* car : vehicles)
        {
            if (!car || !car->m_vehicle)
            {
                continue;
            }
            auto& state = car->VehicleState();
            car::Simulation* sim = state.vehicle_simulation.get();
            if (!state.vehicle_simulation_active || state.vehicle_distance_paused || !sim || !sim->get_body() || sim->dyno.mounted)
            {
                // The explicit, distance or dyno pause now owns reactivation.
                state.vehicle_entity_paused = false;
                continue;
            }
            // Disabled entities skip Tick, but custom multibody actors remain in the scene.
            // Resolve inherited activity here before any car probes or applies forces.
            if (state.vehicle_sim_mode == VehicleSimMode::Full && !car->GetEntity()->GetActive())
            {
                sim->set_simulation_enabled(false);
                state.vehicle_entity_paused = true;
                continue;
            }
            if (state.vehicle_entity_paused)
            {
                sim->set_simulation_enabled(true);
                state.vehicle_entity_paused = false;
            }
            if (state.vehicle_sim_mode != VehicleSimMode::Full)
            {
                continue;
            }
            if (!state.wheel_offsets_synced)
            {
                car->SyncWheelOffsetsFromEntities();
                state.wheel_offsets_synced = true;
            }
            sim->surface_resolver       = classify_ground_actor;
            sim->water_resolver         = resolve_water_depth;
            sim->soil_resolver          = resolve_soil;
            sim->static_collision_revision = PhysicsWorld::GetBatchRevision();
            if (!scene)
            {
                scene = sim->get_body()->getScene();
            }
            probe_sims.push_back(sim);
        }

        if (scene && probe_sims.size() > 1)
        {
            // Sleeping vehicles only invalidate cached probes here. Their
            // periodic support checks still run in TickVehicleSubstep.
            erase_if(probe_sims, [](car::Simulation* sim)
            {
                if (!sim->is_sleeping()) return false;
                sim->invalidate_precomputed_probes();
                return true;
            });
            if (probe_sims.size() == 1)
            {
                probe_sims.front()->precompute_suspension_probes(scene, dt);
            }
            else if (!probe_sims.empty())
            {
                // A wheel over a junction can cost much more than one on open road.
                // Share those sweeps across the pool and join before applying any forces.
                const bool per_wheel = probe_sims.size() >= 4;
                const uint32_t jobs = static_cast<uint32_t>(probe_sims.size()) * (per_wheel ? car::wheel_count : 1);
                ThreadPool::ParallelLoop([scene, dt, per_wheel](uint32_t start, uint32_t end)
                {
                    for (uint32_t i = start; i < end; ++i)
                    {
                        if (per_wheel)
                            probe_sims[i / car::wheel_count]->precompute_suspension_probes(scene, dt, i % car::wheel_count);
                        else
                            probe_sims[i]->precompute_suspension_probes(scene, dt);
                    }
                }, jobs);
            }
        }

        for (CarPhysics* car : vehicles)
        {
            if (car && car->m_vehicle)
            {
                car->TickVehicleSubstep(dt);
            }
        }
    }

    void CarPhysics::TickVehicleSubstep(float dt)
    {
        if (!VehicleState().vehicle_simulation_active || VehicleState().vehicle_distance_paused || VehicleState().vehicle_entity_paused || !GetVehicleSimulation() || !GetVehicleSimulation()->get_body())
        {
            return;
        }

        // Derive parking from ownership every physics step, including spawn,
        // reset and driver exit. Traffic and external controllers own their inputs.
        VehicleState().vehicle_simulation->set_parked(IsParked());

        if (VehicleState().vehicle_sim_mode == VehicleSimMode::Cheap)
        {
            TickVehicleCheapSubstep(dt);
            return;
        }

        // sync wheel offsets once at start of play
        if (!VehicleState().wheel_offsets_synced)
        {
            SyncWheelOffsetsFromEntities();
            VehicleState().wheel_offsets_synced = true;
        }

        // Classify each contact before its force is evaluated in this substep.
        VehicleState().vehicle_simulation->surface_resolver       = classify_ground_actor;
        VehicleState().vehicle_simulation->water_resolver         = resolve_water_depth;
        VehicleState().vehicle_simulation->soil_resolver          = resolve_soil;
        const auto& environment = World::GetEnvironment();
        if (!VehicleState().vehicle_simulation->environment_enabled)
        {
            for (int i = 0; i < 4; ++i)
            {
                auto& wheel = VehicleState().vehicle_simulation->get_wheel_state(i);
                wheel.thermal = {};
                wheel.thermal.reset_temperature(environment.air_temperature);
                wheel.brake_temp = environment.air_temperature;
            }
        }
        VehicleState().vehicle_simulation->environment_enabled = true;
        VehicleState().vehicle_simulation->ambient_temperature = environment.air_temperature;
        VehicleState().vehicle_simulation->road_temperature = environment.road_temperature;
        VehicleState().vehicle_simulation->ambient_pressure = environment.pressure;
        VehicleState().vehicle_simulation->air_density = environment.air_density;
        const auto wind = World::SampleWind(GetEntity()->GetPosition(), static_cast<float>(Timer::GetSimTimeSec()));
        VehicleState().vehicle_simulation->wind_velocity = PxVec3(wind.x, wind.y, wind.z);
        VehicleState().vehicle_simulation->tick(dt);
        car_water::tick(*VehicleState().vehicle_simulation, VehicleState().water, GetEntity()->GetObjectId(), dt);
        StampTerrainDeformation(dt);
    }

    void CarPhysics::StampTerrainDeformation(float dt)
    {
        car::Simulation* simulation = VehicleState().vehicle_simulation.get();
        const bool enabled          = TerrainDeformation::IsEnabled();
        const PxVec3 origin         = simulation->get_scene_origin();
        const car::config& cfg      = simulation->get_config();
        const auto& multibody       = simulation->get_multibody_state();
        for (int i = 0; i < 4; ++i)
        {
            car::wheel& w = simulation->get_wheel_state(i);
            if (!enabled || !w.grounded || !is_deformable_ground(w.contact_actor))
            {
                VehicleState().rut_previous_valid[i] = false;
                continue;
            }

            const PxVec3 contact = w.contact_point + origin;
            const Vector3 position(contact.x, contact.y, contact.z);
            if (!VehicleState().rut_previous_valid[i])
            {
                VehicleState().rut_previous[i]       = position;
                VehicleState().rut_previous_valid[i] = true;
            }

            PxVec3 axis = PxVec3(1.0f, 0.0f, 0.0f);
            if (const PxRigidDynamic* wheel_actor = multibody.corners[i].wheel_body)
            {
                axis = wheel_actor->getGlobalPose().q.rotate(axis);
            }
            else if (const PxRigidDynamic* body = simulation->get_body())
            {
                axis = body->getGlobalPose().q.rotate(axis);
            }
            const PxVec3 forward = axis.cross(w.contact_normal);

            TerrainDeformationStamp stamp;
            stamp.position_previous = VehicleState().rut_previous[i];
            stamp.position          = position;
            stamp.forward           = Vector3(forward.x, forward.y, forward.z);
            stamp.normal            = Vector3(w.contact_normal.x, w.contact_normal.y, w.contact_normal.z);
            stamp.width             = cfg.wheel_width_for(i);
            stamp.load              = w.tire_load;
            stamp.patches           = w.patches;
            stamp.row_count         = w.row_count;
            stamp.tread_speed       = w.angular_velocity * cfg.wheel_radius_for(i);
            stamp.dt                = dt;
            TerrainDeformation::Stamp(stamp);

            VehicleState().rut_previous[i] = position;
        }
    }

    void CarPhysics::TickVehicleCheapSubstep(float dt)
    {
        PxRigidDynamic* body = VehicleState().vehicle_simulation->get_body();
        if (!body || dt <= 0.0f)
        {
            return;
        }

        // pedals land in input_target, cheap mode still needs the smooth copy into input
        VehicleState().vehicle_simulation->update_input(dt);

        // cheap cars are held at ride height, gravity would sink the chassis hull into the road
        body->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, true);

        const car::car_preset& spec = VehicleState().vehicle_simulation->get_spec();
        const float wheelbase = std::max(spec.wheelbase > 0.0f ? spec.wheelbase : 2.7f, 1.5f);
        const float max_steer = std::clamp(
            spec.max_steer_angle > 0.0f ? spec.max_steer_angle : 0.6f,
            0.25f,
            0.9f
        );
        const float wheel_radius = std::max(
            (spec.front_wheel_radius + spec.rear_wheel_radius) * 0.5f,
            0.2f
        );
        const float ride_height = VehicleState().vehicle_simulation->design_ride_pose().height;
        const float accel = cheap_acceleration;
        const float brake_decel = cheap_braking;
        const float lateral_damp = 10.0f;
        // Road guidance commands net acceleration, including coasting.
        const float drag = VehicleState().vehicle_road_surface ? 0.0f : 0.35f;

        Vector3 position;
        Quaternion rotation;
        from_px_transform(body->getGlobalPose(), position, rotation);

        // snap height to the road so wheels sit on the surface
        Vector3 hit_position;
        const Vector3 ray_origin = position + Vector3::Up * 3.0f;
        if (VehicleState().vehicle_road_surface)
        {
            // Road traffic uses the authored surface even outside streamed collision.
            // Keep chassis pitch/roll aligned to the grade so contact impulses cannot
            // tip the cheap suspension-less body and wedge its nose into the asphalt.
            const Vector3 normal = VehicleState().vehicle_road_normal;
            Vector3 heading = rotation * Vector3::Forward;
            heading.y = -(normal.x * heading.x + normal.z * heading.z) / std::max(normal.y, 0.1f);
            rotation = Quaternion::Lerp(Quaternion::FromLookRotation(heading.Normalized(), normal),
                Quaternion::FromLookRotation(VehicleState().vehicle_road_tangent, normal), std::min(dt * 8.0f, 1.0f));
            const Vector3 offset = position - VehicleState().vehicle_road_position;
            position.y = VehicleState().vehicle_road_position.y - (normal.x * offset.x + normal.z * offset.z) / std::max(normal.y, 0.1f) + ride_height;
            // The lane plane already follows both axles. Probing arbitrary static
            // geometry here made the body climb curbs, rails and adjacent decks.
            set_pose_if_moved(body, to_px_transform(position, rotation));
        }
        else if (PhysicsWorld::RaycastStatic(ray_origin, Vector3::Down, 8.0f, hit_position))
        {
            position.y = hit_position.y + ride_height;
            set_pose_if_moved(body, to_px_transform(position, rotation));
        }

        if (VehicleState().vehicle_simulation->is_parked())
        {
            if (!body->getLinearVelocity().isZero() || !body->getAngularVelocity().isZero())
            {
                body->setLinearVelocity(PxVec3(0.0f));
                body->setAngularVelocity(PxVec3(0.0f));
            }
            VehicleState().cheap_steer_angle = 0.0f;
            VehicleState().cheap_wheel_angular_speed = 0.0f;
            return;
        }

        Vector3 forward = rotation * Vector3::Forward;
        forward.y = 0.0f;
        if (forward.LengthSquared() > 0.0001f)
        {
            forward.Normalize();
        }
        else
        {
            forward = Vector3::Forward;
        }
        Vector3 right = rotation * Vector3::Right;
        right.y = 0.0f;
        if (right.LengthSquared() > 0.0001f)
        {
            right.Normalize();
        }
        else
        {
            right = Vector3::Right;
        }

        PxVec3 px_vel = body->getLinearVelocity();
        Vector3 velocity(px_vel.x, 0.0f, px_vel.z);
        const float forward_speed = Vector3::Dot(velocity, forward);
        const float lateral_speed = Vector3::Dot(velocity, right);

        const float throttle = std::clamp(VehicleState().vehicle_simulation->get_throttle(), 0.0f, 1.0f);
        const float brake = std::clamp(VehicleState().vehicle_simulation->get_brake(), 0.0f, 1.0f);
        const float steer = std::clamp(VehicleState().vehicle_simulation->get_steering(), -1.0f, 1.0f);
        const float handbrake = std::clamp(VehicleState().vehicle_simulation->get_handbrake(), 0.0f, 1.0f);

        float drive = throttle * accel;
        if (VehicleState().vehicle_road_surface)
        {
            // Continue braking below walking speed. Road traffic cannot
            // select reverse, and signed_speed is clamped at rest below.
            drive -= brake * brake_decel;
        }
        else if (fabsf(forward_speed) > 0.5f)
        {
            drive -= brake * brake_decel * (forward_speed >= 0.0f ? 1.0f : -1.0f);
        }
        else if (brake > throttle && VehicleState().vehicle_brake_reverse_enabled)
        {
            // arcade reverse when nearly stopped
            drive = -brake * accel * 0.65f;
        }
        drive -= handbrake * brake_decel * (forward_speed >= 0.0f ? 1.0f : -1.0f) * 0.75f;

        Vector3 planar_velocity = forward * forward_speed + right * lateral_speed;
        planar_velocity += forward * (drive * dt);
        planar_velocity -= right * lateral_speed * std::clamp(lateral_damp * dt, 0.0f, 1.0f);
        planar_velocity *= std::max(1.0f - drag * dt, 0.0f);
        velocity.x = planar_velocity.x;
        velocity.y = 0.0f;
        velocity.z = planar_velocity.z;

        const float signed_speed = Vector3::Dot(velocity, forward);
        const float steer_speed_scale = std::clamp(fabsf(signed_speed) / 12.0f, 0.0f, 1.0f);
        VehicleState().cheap_steer_angle = steer * max_steer * (VehicleState().vehicle_full_steering_lock ? 1.0f : 0.35f + 0.65f * steer_speed_scale);
        float yaw_rate = 0.0f;
        if (fabsf(signed_speed) > 0.2f)
        {
            yaw_rate = (signed_speed / wheelbase) * tanf(VehicleState().cheap_steer_angle);
        }

        if (VehicleState().vehicle_road_surface)
        {
            // Ambient traffic follows the lane even through a tight elbow. Keep
            // dynamic collision response, but remove accumulated lateral drift
            // instead of letting the suspension-less bicycle cut road corners.
            Vector3 lane_forward(VehicleState().vehicle_road_tangent.x, 0.0f, VehicleState().vehicle_road_tangent.z);
            lane_forward.Normalize();
            Vector3 error = VehicleState().vehicle_road_position - position;
            error.y = 0.0f;
            Vector3 correction = (error - lane_forward * Vector3::Dot(error, lane_forward)) * 6.0f;
            if (correction.LengthSquared() > 4.0f) correction = correction.Normalized() * 2.0f;
            velocity = lane_forward * std::max(signed_speed, 0.0f) + correction;
            // Keep the integrated velocity tangent to the lane between road samples.
            const Vector3 normal = VehicleState().vehicle_road_normal;
            velocity.y = -(normal.x * velocity.x + normal.z * velocity.z) / std::max(normal.y, 0.1f);
            yaw_rate = 0.0f; // orientation follows the same graded lane above
        }
        // A car that waits in a queue may sleep. Anything that hits it wakes it and gives it a velocity again.
        const PxVec3 linear_velocity(velocity.x, velocity.y, velocity.z);
        const PxVec3 angular_velocity(0.0f, yaw_rate, 0.0f);
        if (!linear_velocity.isZero() || !angular_velocity.isZero() || !body->getLinearVelocity().isZero() || !body->getAngularVelocity().isZero())
        {
            body->setLinearVelocity(linear_velocity);
            body->setAngularVelocity(angular_velocity);
            body->wakeUp();
        }

        const float roll_speed = (VehicleState().vehicle_road_surface ? std::max(signed_speed, 0.0f) : signed_speed) / std::max(wheel_radius, 0.05f);
        VehicleState().cheap_wheel_angular_speed = roll_speed;
        VehicleState().cheap_wheel_roll += roll_speed * dt;
    }

    void CarPhysics::SetVehiclePreset(const car::car_preset& preset)
    {
        auto* simulation = EnsureVehicleSimulation();
        // A swap must not carry over collision shapes or mass properties
        // from the previous car while the new body is loaded.
        VehicleState().chassis_entity = nullptr;
        VehicleState().chassis_entities_to_exclude.clear();
        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
        if (auto* body = simulation->get_body())
        {
            auto* world_physics = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
            if (!world_physics || !simulation->use_preset_chassis(*world_physics))
            {
                SP_LOG_ERROR("Failed to restore the preset chassis during vehicle swap");
                return;
            }
            tag_actor_shapes(body, 2, simulation->multibody_collision_group());
        }
        simulation->load_car(preset);
    }

    void CarPhysics::SetVehicleSimulationActive(bool active)
    {
        if (physics.GetBodyType() != BodyType::Custom || VehicleState().vehicle_simulation_active == active)
        {
            return;
        }

        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
        car::Simulation* simulation = EnsureVehicleSimulation();
        simulation->set_simulation_enabled(active);
        if (active)
        {
            VehicleState().wheel_offsets_synced = false;

            if (VehicleState().vehicle_sim_mode == VehicleSimMode::Cheap)
            {
                simulation->set_mechanism_simulation_enabled(false);
            }
        }
        VehicleState().vehicle_simulation_active = active;
    }

    void CarPhysics::SetVehicleSimMode(VehicleSimMode mode)
    {
        if (VehicleState().vehicle_sim_mode == mode)
        {
            return;
        }

        // body not ready yet, remember the mode for create
        if (physics.GetBodyType() != BodyType::Custom || !VehicleState().vehicle_simulation || !VehicleState().vehicle_simulation->get_body())
        {
            VehicleState().vehicle_sim_mode = mode;
            return;
        }

        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
        PxRigidDynamic* body = VehicleState().vehicle_simulation->get_body();
        Vector3 position;
        Quaternion rotation;
        from_px_transform(body->getGlobalPose(), position, rotation);
        const Vector3 linear_velocity = physics.GetLinearVelocity();
        Vector3 angular_velocity = Vector3::Zero;
        {
            const PxVec3 px_ang = body->getAngularVelocity();
            angular_velocity = Vector3(px_ang.x, px_ang.y, px_ang.z);
        }

        if (mode == VehicleSimMode::Cheap)
        {
            CaptureCheapWheelRestPoses();
            // clear while mechanisms are still simulated, then disable them
            VehicleState().vehicle_simulation->clear_force_accumulators();
            VehicleState().vehicle_simulation->set_mechanism_simulation_enabled(false);
            body->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, true);
            VehicleState().cheap_wheel_roll = 0.0f;
            VehicleState().cheap_wheel_angular_speed = 0.0f;
            VehicleState().cheap_steer_angle = 0.0f;
            this->physics.SetBodyTransform(position, rotation, false);
            physics.SetLinearVelocity(linear_velocity);
            physics.SetAngularVelocity(angular_velocity);
        }
        else
        {
            // cheap mode leaves mechanism actors frozen at old world poses while the
            // chassis keeps moving, re enabling them without a rebuild detonates constraints
            PxPhysics* physics = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
            PxScene* scene = static_cast<PxScene*>(PhysicsWorld::GetScene());
            if (!VehicleState().vehicle_simulation->ensure_multibody(physics, scene))
            {
                SP_LOG_ERROR("failed to build suspension assembly for full sim mode");
                return;
            }
            body->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, false);
            VehicleState().wheel_offsets_synced = false;
            // rebuild at the current chassis pose with zeroed velocities first
            this->physics.SetBodyTransform(position, rotation, true);
            VehicleState().vehicle_simulation->set_mechanism_simulation_enabled(true);
            // leave velocities zero, restoring cheap chassis speed onto a fresh assembly launches the car
        }

        VehicleState().vehicle_sim_mode = mode;
    }

    void CarPhysics::SetVehicleThrottle(float value)
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return;
        }

        VehicleState().vehicle_simulation->set_throttle(value);
    }

    void CarPhysics::SetVehicleBrake(float value)
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return;
        }

        VehicleState().vehicle_simulation->set_brake(value);
    }

    void CarPhysics::SetVehicleSteering(float value, bool direct_rack)
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return;
        }

        VehicleState().vehicle_simulation->set_steering(value, direct_rack);
    }

    void CarPhysics::SetVehicleHandbrake(float value)
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return;
        }

        VehicleState().vehicle_simulation->set_handbrake(value);
    }

    // Mesh bounds times the entity's own local matrix. The render world box is pinned
    // while a tire is deforming, and a stale box near the origin becomes a multi
    // kilometre chassis offset once the car sits far from the world origin.
    bool wheel_hub_in_vehicle(Entity* vehicle, Entity* wheel, Vector3& hub, Vector3& mesh_center_offset)
    {
        mesh_center_offset = Vector3::Zero;
        if (!vehicle || !wheel)
        {
            return false;
        }

        Vector3 mesh_center = Vector3::Zero;
        if (Render* render = wheel->GetComponent<Render>())
        {
            const Vector3 center = render->GetBoundingBoxMesh().GetCenter();
            if (center.IsFinite())
            {
                mesh_center = center;
            }
        }

        Vector3 point = mesh_center;
        bool reached_vehicle = wheel == vehicle;
        for (Entity* entity = wheel; entity && entity != vehicle; entity = entity->GetParent())
        {
            const Matrix& local = entity->GetLocalMatrix();
            if (!local.IsFinite())
            {
                return false;
            }
            if (entity == wheel)
            {
                // Store the lever arm in wheel axes. The current physical pose supplies
                // steering, spin and the right-hand wheel flip when placing the mesh.
                mesh_center_offset = entity->GetScaleLocal() * mesh_center;
            }
            point = local * point;
            reached_vehicle = entity->GetParent() == vehicle;
        }
        if (!reached_vehicle || !point.IsFinite() || !mesh_center_offset.IsFinite())
        {
            return false;
        }
        if (fabsf(point.x) > 4.0f || fabsf(point.y) > 3.0f || fabsf(point.z) > 6.0f)
        {
            return false;
        }
        hub = point;
        return true;
    }

    void CarPhysics::SetWheelEntity(WheelIndex wheel, Entity* entity)
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            SP_LOG_WARNING("SetWheelEntity only works with Vehicle body type");
            return;
        }

        int index = static_cast<int>(wheel);
        if (index >= 0 && index < static_cast<int>(WheelIndex::Count))
        {
            if (VehicleState().wheel_entities[index] != entity)
            {
                // A model swap can reuse the wheel entity during the same pre-tick.
                // Its queued contact belongs to the old suspension and tire mesh.
                if (!entity && defer_tire_deformation)
                {
                    const uint64_t id = VehicleState().wheel_entities[index]->GetObjectId();
                    std::erase_if(pending_tires, [id](const PendingTire& tire) { return tire.wheel == id; });
                }
                VehicleState().tire_visuals[index].reset();
                VehicleState().prepared_tires[index].reset();
                VehicleState().cheap_wheel_rest_captured[index] = false;
            }
            VehicleState().wheel_entities[index] = entity;
            VehicleState().wheel_calipers[index] = entity ? entity->GetChildByName("brake_caliper") : nullptr;

            // sync the physics wheel offset from the entity position
            if (entity)
            {
                if (!VehicleState().cheap_wheel_rest_captured[index])
                {
                    VehicleState().cheap_wheel_local_pos[index] = entity->GetPositionLocal();
                    VehicleState().cheap_wheel_local_rot[index] = entity->GetRotationLocal();
                    VehicleState().cheap_wheel_rest_captured[index] = true;
                }

                Entity* vehicle_entity = GetEntity();
                Vector3 hub = Vector3::Zero;
                Vector3 center_offset = Vector3::Zero;
                if (wheel_hub_in_vehicle(vehicle_entity, entity, hub, center_offset))
                {
                    VehicleState().wheel_mesh_center_offsets[index] = center_offset;
                    VehicleState().vehicle_simulation->set_wheel_offset(index, hub.x, hub.z);
                }
            }
        }
    }

    Entity* CarPhysics::GetWheelEntity(WheelIndex wheel) const
    {
        int index = static_cast<int>(wheel);
        if (index >= 0 && index < static_cast<int>(WheelIndex::Count))
        {
            return VehicleState().wheel_entities[index];
        }
        return nullptr;
    }

    const RHI_Vertex_PosTexNorTan* CarPhysics::GetTireRestVertices(WheelIndex wheel, uint64_t entity_id) const
    {
        const size_t i = static_cast<size_t>(wheel);
        if (!m_vehicle || i >= std::size(m_vehicle->tire_visuals)) return nullptr;
        const auto& visual = m_vehicle->tire_visuals[i];
        if (visual)
            for (const auto& part : visual->parts)
                if (part.entity_id == entity_id)
                    return part.rest_vertices->data() + part.mesh->GetSubMesh(part.submesh).root.vertex_offset;
        return nullptr;
    }

    void CarPhysics::SetChassisEntity(Entity* entity, const vector<Entity*>& entities_to_exclude)
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            SP_LOG_WARNING("SetChassisEntity only works with Vehicle body type");
            return;
        }

        VehicleState().chassis_entity = entity;
        VehicleState().chassis_entities_to_exclude = entities_to_exclude;
        if (entity)
        {
            // store base position so we can offset from it
            VehicleState().chassis_base_pos = entity->GetPositionLocal();
            SP_LOG_INFO("SetChassisEntity: chassis set to '%s', base_pos=(%.2f, %.2f, %.2f), excluding %zu entities",
                entity->GetObjectName().c_str(), VehicleState().chassis_base_pos.x, VehicleState().chassis_base_pos.y, VehicleState().chassis_base_pos.z, entities_to_exclude.size());

            BuildChassisConvexShapes(entity, entities_to_exclude);

            // re-tag after shape replacement
            if (PxRigidDynamic* body = VehicleState().vehicle_simulation->get_body())
            {
                tag_actor_shapes(body, 2, VehicleState().vehicle_simulation->multibody_collision_group());
            }
        }
        else
        {
            SP_LOG_WARNING("SetChassisEntity: entity is null!");
        }
    }

    namespace
    {
        PxRigidDynamic* resolve_suspension_visual_actor(const ::car::multibody_state& multibody, ::car::suspension_visual_role role, int corner_index, int member_index)
        {
            const int c = std::clamp(corner_index, 0, ::car::wheel_count - 1);
            const ::car::suspension_corner& corner = multibody.corners[c];
            switch (role)
            {
                case ::car::suspension_visual_role::member:
                    return (member_index >= 0 && member_index < corner.member_count) ? corner.members[member_index].actor : nullptr;
                case ::car::suspension_visual_role::upright:              return corner.upright;
                // cars that bring dampers of their own model them inverted, with the tube at the chassis
                case ::car::suspension_visual_role::coilover_tube:        return corner.coilover_unit.rod;
                case ::car::suspension_visual_role::coilover_rod:         return corner.coilover_unit.tube;
                case ::car::suspension_visual_role::rack:                 return multibody.rack;
                case ::car::suspension_visual_role::front_arb_left:       return multibody.front_arb.left_half;
                case ::car::suspension_visual_role::front_arb_right:      return multibody.front_arb.right_half;
                case ::car::suspension_visual_role::front_arb_drop_left:  return multibody.front_arb.left_drop;
                case ::car::suspension_visual_role::front_arb_drop_right: return multibody.front_arb.right_drop;
                case ::car::suspension_visual_role::rear_arb_left:        return multibody.rear_arb.left_half;
                case ::car::suspension_visual_role::rear_arb_right:       return multibody.rear_arb.right_half;
                case ::car::suspension_visual_role::rear_arb_drop_left:   return multibody.rear_arb.left_drop;
                case ::car::suspension_visual_role::rear_arb_drop_right:  return multibody.rear_arb.right_drop;
                default:                                                  return nullptr;
            }
        }
    }

    void CarPhysics::ClearSuspensionVisuals()
    {
        VehicleState().suspension_visuals.clear();
    }

    static void capture_suspension_visual_instance(
        SuspensionVisualInstance& inst,
        const PxTransform& chassis_px,
        const ::car::multibody_state& multibody)
    {
        const ::car::suspension_corner& corner = multibody.corners[inst.corner];
        const Vector3&    vis_pos_c = inst.design_pos_chassis;
        const Quaternion& vis_rot_c = inst.design_rot_chassis;

        if (inst.role == ::car::suspension_visual_role::coilover_spring)
        {
            if (corner.upright)
            {
                const Vector3 top_c = from_px_vec3(corner.chassis_shock_anchor);
                const Vector3 bot_c = from_px_vec3(chassis_px.transformInv(corner.upright->getGlobalPose().transform(corner.upright_shock_anchor)));
                const Vector3 vec   = bot_c - top_c;
                const float   len   = vec.Length();
                if (len > 1e-4f)
                {
                    inst.anchor_a_chassis   = top_c;
                    inst.design_length      = len;
                    inst.design_dir_chassis = vec / len;
                    inst.rest_pos_from_a    = vis_pos_c - top_c;
                    inst.rest_rot_chassis   = vis_rot_c;
                    const Vector3 local_dir = vis_rot_c.Conjugate() * inst.design_dir_chassis;
                    const float ax = fabsf(local_dir.x);
                    const float ay = fabsf(local_dir.y);
                    const float az = fabsf(local_dir.z);
                    inst.scale_axis = (ax >= ay && ax >= az) ? 0 : (ay >= az ? 1 : 2);
                    inst.captured = true;
                }
            }
        }
        else if (inst.role == ::car::suspension_visual_role::halfshaft)
        {
            if (corner.wheel_body)
            {
                const Vector3 hub_c = from_px_vec3(chassis_px.transformInv(corner.wheel_body->getGlobalPose().p));
                const Vector3 vec   = hub_c - vis_pos_c;
                const float   len   = vec.Length();
                if (len > 1e-4f)
                {
                    inst.anchor_a_chassis   = vis_pos_c;
                    inst.design_length      = len;
                    inst.design_dir_chassis = vec / len;
                    inst.rest_rot_chassis   = vis_rot_c;
                    inst.captured           = true;
                }
            }
        }
        else
        {
            if (PxRigidDynamic* actor = resolve_suspension_visual_actor(multibody, inst.role, inst.corner, inst.index))
            {
                const PxTransform actor_local_px = chassis_px.transformInv(actor->getGlobalPose());
                // Already in chassis space. Applying the scene origin here
                // puts suspension members kilometres away after a model swap.
                const Vector3 act_pos_c = from_px_vec3(actor_local_px.p);
                const auto& q = actor_local_px.q;
                const Quaternion act_rot_c(q.x, q.y, q.z, q.w);
                inst.offset_pos = act_rot_c.Conjugate() * (vis_pos_c - act_pos_c);
                inst.offset_rot = (act_rot_c.Conjugate() * vis_rot_c).Normalized();
                inst.captured   = true;
            }
        }
    }

    void CarPhysics::AddSuspensionVisual(Entity* entity, int role_int, int corner_index, int member_index)
    {
        if (!entity || !GetEntity())
        {
            return;
        }

        SuspensionVisualInstance inst;
        inst.entity_id  = entity->GetObjectId();
        inst.role       = static_cast<::car::suspension_visual_role>(role_int);
        inst.corner     = std::clamp(corner_index, 0, ::car::wheel_count - 1);
        inst.index      = member_index;
        inst.rest_scale = entity->GetScaleLocal();

        // Capture visual entity's design pose in vehicle/chassis local coordinates right now while body is untouched.
        const Vector3    veh_pos = GetEntity()->GetPosition();
        const Quaternion veh_rot = GetEntity()->GetRotation();
        const Vector3    vis_pos = entity->GetPosition();
        const Quaternion vis_rot = entity->GetRotation();
        inst.design_pos_chassis = veh_rot.Conjugate() * (vis_pos - veh_pos);
        inst.design_rot_chassis = (veh_rot.Conjugate() * vis_rot).Normalized();

        auto* sim = VehicleState().vehicle_simulation.get();
        if (sim && sim->get_body() && sim->has_multibody())
        {
            lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
            capture_suspension_visual_instance(inst, sim->get_body()->getGlobalPose(), sim->get_multibody_state());
        }

        VehicleState().suspension_visuals.push_back(inst);
    }

    void CarPhysics::UpdateSuspensionVisuals()
    {
        auto& visuals = VehicleState().suspension_visuals;
        if (visuals.empty())
        {
            return;
        }

        auto* sim = VehicleState().vehicle_simulation.get();
        if (!sim || !sim->get_body() || !sim->has_multibody())
        {
            return;
        }

        const PxTransform chassis_px = sim->get_body()->getGlobalPose();
        Vector3    chassis_pos_px;
        Quaternion chassis_rot_px;
        from_px_transform(chassis_px, chassis_pos_px, chassis_rot_px);
        const ::car::multibody_state& multibody = sim->get_multibody_state();

        for (SuspensionVisualInstance& inst : visuals)
        {
            if (!inst.captured)
            {
                capture_suspension_visual_instance(inst, chassis_px, multibody);
                if (!inst.captured)
                {
                    continue;
                }
            }
            Entity* entity = World::GetEntityById(inst.entity_id);
            if (!entity || !entity->IsActive())
            {
                continue;
            }

            const ::car::suspension_corner& corner = multibody.corners[inst.corner];
            if (inst.role == ::car::suspension_visual_role::coilover_spring)
            {
                if (!corner.upright)
                {
                    continue;
                }
                const Vector3 live_top_c = from_px_vec3(corner.chassis_shock_anchor);
                const Vector3 live_bot_c = from_px_vec3(chassis_px.transformInv(corner.upright->getGlobalPose().transform(corner.upright_shock_anchor)));
                const Vector3 live_vec_c = live_bot_c - live_top_c;
                const float   live_len   = live_vec_c.Length();
                if (!std::isfinite(live_len) || live_len < 1e-4f)
                {
                    continue;
                }
                const Vector3    live_dir_c = live_vec_c / live_len;
                const Quaternion delta_q_c  = Quaternion::FromRotation(inst.design_dir_chassis, live_dir_c);
                const Vector3    vis_pos_c  = live_top_c + delta_q_c * inst.rest_pos_from_a;
                const Quaternion vis_rot_c  = (delta_q_c * inst.rest_rot_chassis).Normalized();
                const Vector3    vis_pos_px = chassis_pos_px + chassis_rot_px * vis_pos_c;
                const Quaternion vis_rot_px = (chassis_rot_px * vis_rot_c).Normalized();
                if (!vis_pos_px.IsFinite() || !vis_rot_px.IsFinite())
                {
                    continue;
                }
                entity->SetPositionAndRotation(TransformVehiclePointToRender(vis_pos_px), TransformVehicleRotationToRender(vis_rot_px));
                const float ratio = std::clamp(live_len / inst.design_length, 0.25f, 1.85f);
                Vector3 sc = inst.rest_scale;
                if (inst.scale_axis == 0) sc.x *= ratio;
                else if (inst.scale_axis == 1) sc.y *= ratio;
                else sc.z *= ratio;
                entity->SetScaleLocal(sc);
            }
            else if (inst.role == ::car::suspension_visual_role::halfshaft)
            {
                if (!corner.wheel_body)
                {
                    continue;
                }
                const Vector3 live_hub_c = from_px_vec3(chassis_px.transformInv(corner.wheel_body->getGlobalPose().p));
                const Vector3 live_vec_c = live_hub_c - inst.anchor_a_chassis;
                const float   live_len   = live_vec_c.Length();
                if (!std::isfinite(live_len) || live_len < 1e-4f)
                {
                    continue;
                }
                const Vector3    live_dir_c = live_vec_c / live_len;
                const Quaternion delta_q_c  = Quaternion::FromRotation(inst.design_dir_chassis, live_dir_c);
                const float      spin_sign  = (inst.corner == 1 || inst.corner == 3) ? 1.0f : -1.0f;
                const float      spin_angle = corner.wheel_joint ? corner.wheel_joint->getAngle() * spin_sign : 0.0f;
                const Quaternion spin_q_c   = Quaternion::FromAxisAngle(live_dir_c, spin_angle);
                const Quaternion vis_rot_c  = (spin_q_c * delta_q_c * inst.rest_rot_chassis).Normalized();
                const Vector3    vis_pos_px = chassis_pos_px + chassis_rot_px * inst.anchor_a_chassis;
                const Quaternion vis_rot_px = (chassis_rot_px * vis_rot_c).Normalized();
                if (!vis_pos_px.IsFinite() || !vis_rot_px.IsFinite())
                {
                    continue;
                }
                entity->SetPositionAndRotation(TransformVehiclePointToRender(vis_pos_px), TransformVehicleRotationToRender(vis_rot_px));
            }
            else
            {
                PxRigidDynamic* actor = resolve_suspension_visual_actor(multibody, inst.role, inst.corner, inst.index);
                if (!actor)
                {
                    continue;
                }
                Vector3    act_pos_px;
                Quaternion act_rot_px;
                from_px_transform(actor->getGlobalPose(), act_pos_px, act_rot_px);
                const Vector3    vis_pos_px = act_pos_px + act_rot_px * inst.offset_pos;
                const Quaternion vis_rot_px = (act_rot_px * inst.offset_rot).Normalized();
                if (!vis_pos_px.IsFinite() || !vis_rot_px.IsFinite())
                {
                    continue;
                }
                entity->SetPositionAndRotation(TransformVehiclePointToRender(vis_pos_px), TransformVehicleRotationToRender(vis_rot_px));
            }
        }
    }

    void CarPhysics::BuildChassisConvexShapes(Entity* chassis_entity, const vector<Entity*>& entities_to_exclude)
    {
        SP_PROFILE_CPU();
        if (!VehicleState().vehicle_simulation->get_body() || !chassis_entity)
        {
            return;
        }
        // A borrowed visual shell has no authority over inertia, ground
        // clearance or the aerodynamic dimensions of the recipient.
        const auto* definition = GetCar() ? GetCar()->GetDefinition() : nullptr;
        if (definition && definition->body_is_placeholder) return;

        PxPhysics* physics = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
        if (!physics)
        {
            return;
        }

        // setting the chassis mutates shapes on a body that is already attached to the
        // scene, async load runs this on worker threads so serialize against other physx writes
        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());

        // collect all entities with render components in the hierarchy
        vector<Entity*> mesh_entities;
        mesh_entities.push_back(chassis_entity);
        chassis_entity->GetDescendants(&mesh_entities);

        // helper to check if an entity should be excluded
        auto should_exclude = [&entities_to_exclude](Entity* ent) -> bool
        {
            for (Entity* excluded : entities_to_exclude)
            {
                if (ent == excluded)
                {
                    return true;
                }

                // also check if this entity is a descendant of an excluded entity
                Entity* parent = ent->GetParent();
                while (parent)
                {
                    if (parent == excluded)
                    {
                        return true;
                    }
                    parent = parent->GetParent();
                }
            }
            return false;
        };

        // filter to only entities with render components, excluding specified entities
        vector<pair<Entity*, Render*>> render_entities;
        for (Entity* ent : mesh_entities)
        {
            // skip inactive entities and excluded entities
            if (!ent->GetActive())
            {
                continue;
            }
            if (should_exclude(ent))
            {
                continue;
            }

            // skip flexible whip antennas / cloth flags so they never inflate the rigid chassis hull
            {
                std::string name_lower = ent->GetObjectName();
                std::transform(name_lower.begin(), name_lower.end(), name_lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (name_lower.find("whip") != std::string::npos || name_lower.find("antenna") != std::string::npos || name_lower.find("flag") != std::string::npos)
                {
                    continue;
                }
            }

            if (Render* render = ent->GetComponent<Render>())
            {
                render_entities.push_back({ent, render});
            }
        }

        if (render_entities.empty())
        {
            SP_LOG_WARNING("No render entities found in chassis hierarchy (after exclusions)");
            return;
        }

        SP_LOG_INFO(
            "BuildChassisConvexShapes: collecting verts from %zu mesh entities (excluded %zu)",
            render_entities.size(),
            entities_to_exclude.size()
        );

        const car::config& car_cfg = VehicleState().vehicle_simulation->get_config();
        const float wheel_well_min_y = -car_cfg.suspension_height;
        const float body_floor_min_y = -(car_cfg.suspension_height + 0.18f);
        auto is_in_wheel_well = [&](const Vector3& v)
        {
            for (int i = 0; i < car::wheel_count; ++i)
            {
                const PxVec3 offset = VehicleState().vehicle_simulation->get_wheel_offset(i);
                if (fabsf(v.x - offset.x) <= car_cfg.wheel_width_for(i) * 1.35f &&
                    fabsf(v.z - offset.z) <= car_cfg.wheel_radius_for(i) * 1.45f)
                    return true;
            }
            return false;
        };

        vector<car::chassis_collision::triangle> surface;
        size_t source_vertex_count = 0;
        // Matrix decomposition introduces tiny scale differences with heading.
        // Remove that roundoff so identical traffic cars share the same fit.
        Vector3 actor_scale = GetEntity()->GetScale();
        actor_scale.x = roundf(actor_scale.x * 1000000.0f) / 1000000.0f;
        actor_scale.y = roundf(actor_scale.y * 1000000.0f) / 1000000.0f;
        actor_scale.z = roundf(actor_scale.z * 1000000.0f) / 1000000.0f;
        // Compose in body space. Going through world space loses precision far
        // from the origin and the former path applied chassis scale twice.
        vector<Matrix> mesh_to_body_matrices(render_entities.size());
        vector<uint8_t> mesh_in_body(render_entities.size(), 0);
        generated_cache::Hash source_key;
        source_key.Bytes(&actor_scale, sizeof(actor_scale));
        source_key.Add(car_cfg.suspension_height);
        for (int i = 0; i < car::wheel_count; ++i)
        {
            const PxVec3 offset = VehicleState().vehicle_simulation->get_wheel_offset(i);
            source_key.Bytes(&offset, sizeof(offset));
            source_key.Add(car_cfg.wheel_width_for(i));
            source_key.Add(car_cfg.wheel_radius_for(i));
        }
        generated_cache::Hash clearance_key = source_key;
        for (size_t i = 0; i < render_entities.size(); ++i)
        {
            const auto& [ent, render] = render_entities[i];
            Matrix mesh_to_body = Matrix::Identity;
            Entity* ancestor = ent;
            while (ancestor && ancestor != GetEntity())
            {
                mesh_to_body = mesh_to_body * ancestor->GetLocalMatrix();
                ancestor = ancestor->GetParent();
            }
            if (!ancestor) continue;
            mesh_to_body_matrices[i] = mesh_to_body * Matrix(Vector3::Zero, Quaternion::Identity, actor_scale);
            mesh_in_body[i] = 1;
            const Mesh* mesh = render->GetMesh();
            source_key.Add(mesh ? mesh->GetObjectId() : uint64_t(0));
            source_key.Add(render->GetSubMeshIndex());
            source_key.Add(render->GetIndexCount());
            source_key.Add(render->GetVertexOffset());
            source_key.Bytes(&mesh_to_body_matrices[i], sizeof(Matrix));
        }

        PxCookingParams params(physics->getTolerancesScale());
        params.convexMeshCookingType = PxConvexMeshCookingType::eQUICKHULL;
        params.gaussMapLimit = 32;
        PxInsertionCallback* insertion = PxGetStandaloneInsertionCallback();
        if (!insertion) return;

        auto collect_surface = [&]()
        {
            SP_PROFILE_CPU_START("chassis_collect_geometry");
            vector<uint32_t> indices;
            vector<RHI_Vertex_PosTexNorTan> vertices;
            vector<PxVec3> points;
            vector<uint8_t> point_valid;
            for (size_t entity_index = 0; entity_index < render_entities.size(); ++entity_index)
            {
                Render* render = render_entities[entity_index].second;
                if (!mesh_in_body[entity_index]) continue;
                indices.clear();
                vertices.clear();
                render->GetGeometry(&indices, &vertices);
                if (vertices.empty()) continue;
                const Matrix& mesh_to_body = mesh_to_body_matrices[entity_index];

                points.clear();
                point_valid.clear();
                points.reserve(vertices.size());
                point_valid.reserve(vertices.size());
                for (const auto& vertex : vertices)
                {
                    Vector3 v = Vector3(vertex.pos[0], vertex.pos[1], vertex.pos[2]) * mesh_to_body;
                    // Retain existing suspension/curb clearance independently of hull fitting.
                    if (v.y < wheel_well_min_y && is_in_wheel_well(v)) v.y = wheel_well_min_y;
                    else if (v.y < body_floor_min_y) v.y = body_floor_min_y;
                    points.emplace_back(v.x, v.y, v.z);
                    // Test each transformed vertex once. PxVec3::isFinite invokes
                    // the Windows double classifier for each coordinate; repeating
                    // that for every indexed corner dominated traffic creation.
                    point_valid.push_back(v.IsFinite());
                }
                source_vertex_count += points.size();
                for (size_t i = 0; i + 2 < indices.size(); i += 3)
                {
                    const uint32_t a = indices[i], b = indices[i + 1], c = indices[i + 2];
                    if (a >= points.size() || b >= points.size() || c >= points.size()) continue;
                    if (!point_valid[a] || !point_valid[b] || !point_valid[c]) continue;
                    surface.push_back({points[a], points[b], points[c]});
                }
            }
            SP_PROFILE_CPU_END();
        };

        static car::chassis_collision::cache chassis_cache; // protected by physx_lock
        auto hulls = chassis_cache.get_by_source(source_key.value, params, *insertion);
        // Object ids change with every load. Page checksums already identify the finest
        // surface, only a cluster without pages has to be hashed from its vertices.
        auto stable_source_key = [&]()
        {
            generated_cache::Hash key = clearance_key;
            for (size_t i = 0; i < render_entities.size(); ++i)
            {
                if (!mesh_in_body[i]) continue;
                Render* render = render_entities[i].second;
                Mesh* mesh = render->GetMesh();
                key.Bytes(&mesh_to_body_matrices[i], sizeof(Matrix));
                key.Add(uint8_t(mesh != nullptr));
                if (!mesh) continue;
                const SubMesh& sub = mesh->GetSubMesh(render->GetSubMeshIndex());
                key.Add(sub.root.vertex_count);
                key.Add(sub.root.index_count);
                bool paged = !sub.clusters.empty();
                for (const auto& cluster : sub.clusters)
                {
                    key.Add(cluster.index_count);
                    if (cluster.refinements.empty()) paged = false;
                    else key.Add(cluster.refinements.front().page->checksum);
                }
                if (paged) continue;
                key.Add(generated_cache::HashBytes(mesh->GetVertices().data() + sub.root.vertex_offset, size_t(sub.root.vertex_count) * sizeof(RHI_Vertex_PosTexNorTan)));
                key.Add(generated_cache::HashBytes(mesh->GetIndices().data() + sub.root.index_offset, size_t(sub.root.index_count) * sizeof(uint32_t)));
            }
            return key.value;
        };
        uint64_t file_key = 0;
        if (hulls.empty())
        {
            ScopedTimeBlock block("chassis_source_cache");
            file_key = stable_source_key();
            hulls = chassis_cache.load_source(file_key, params, *insertion, World::GetResourceDirectory());
            if (!hulls.empty()) chassis_cache.remember_source(source_key.value, hulls);
        }
        if (hulls.empty())
        {
            collect_surface();
            if (surface.empty()) return;
            hulls = [&]()
            {
                ScopedTimeBlock block("chassis_fit_or_cache");
                return chassis_cache.get(surface, params, *insertion, World::GetResourceDirectory());
            }();
            if (!hulls.empty())
            {
                chassis_cache.remember_source(source_key.value, hulls);
                car::chassis_collision::cache::save_source(file_key, params, hulls, World::GetResourceDirectory());
            }
        }
        if (hulls.empty())
        {
            SP_LOG_WARNING("BuildChassisConvexShapes: fitting failed, retaining previous chassis");
            return;
        }
        vector<PxConvexMesh*> meshes;
        vector<PxVec3> aero_vertices;
        size_t hull_vertex_count = 0;
        for (const auto& hull : hulls)
        {
            meshes.push_back(hull.get());
            hull_vertex_count += hull->getNbVertices();
            aero_vertices.insert(aero_vertices.end(), hull->getVertices(), hull->getVertices() + hull->getNbVertices());
        }
        const bool attached = [&]()
        {
            ScopedTimeBlock block("chassis_attach");
            return VehicleState().vehicle_simulation->set_chassis(meshes, aero_vertices, physics);
        }();
        if (!attached)
        {
            SP_LOG_ERROR("Failed to set chassis compound");
            return;
        }
        SP_LOG_INFO("BuildChassisConvexShapes: %zu adaptive hulls, %zu collision vertices from %zu source vertices",
            hulls.size(), hull_vertex_count, source_vertex_count);
    }

    void CarPhysics::SetWheelRadius(float radius)
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            SP_LOG_WARNING("SetWheelRadius only works with Vehicle body type");
            return;
        }

        // a bad radius would divide through every tire force, so reject it here and continue with a sane default
        if (!std::isfinite(radius) || radius <= 0.0f)
        {
            SP_LOG_WARNING("SetWheelRadius: refusing non finite or non positive radius %.3f, keeping %.3f", radius, VehicleState().wheel_radius);
            return;
        }

        radius = std::max(radius, 0.05f);

        VehicleState().wheel_radius = radius;

        auto& simulation = *VehicleState().vehicle_simulation;
        car::config& config = simulation.get_config();
        lock_guard<recursive_mutex> physx_lock(PhysicsWorld::GetMutex());
        const float previous_height = simulation.design_ride_pose().height;
        config.front_wheel_radius = radius;
        config.rear_wheel_radius  = radius;

        if (PxRigidDynamic* body = simulation.get_body())
        {
            // Preserve the road elevation when changing wheel size.
            const float correct_body_height = body->getGlobalPose().p.y + (simulation.design_ride_pose().height - previous_height);

            // update body position with correct height
            PxTransform pose = body->getGlobalPose();
            pose.p.y = correct_body_height;
            body->setGlobalPose(pose);

            if (!VehicleState().vehicle_simulation->rebuild_vehicle_geometry())
            {
                SP_LOG_ERROR("failed to rebuild suspension after wheel radius change");
            }

            SP_LOG_INFO("SetWheelRadius: adjusted body height to %.3f for radius %.3f", correct_body_height, radius);
        }
        else
        {
            VehicleState().vehicle_simulation->rebuild_vehicle_geometry();
        }

        SP_LOG_INFO("SetWheelRadius: wheel radius set to %.3f", radius);
    }

    float CarPhysics::GetSuspensionHeight() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_config().suspension_height;
    }

    void CarPhysics::ScaleWheelEntityToDimensions(Entity* wheel_entity, float target_radius, float target_width)
    {
        if (!wheel_entity || !std::isfinite(target_radius) || !std::isfinite(target_width) || target_radius <= 0.0f || target_width <= 0.0f)
        {
            return;
        }

        Render* render = wheel_entity->GetComponent<Render>();
        if (!render)
        {
            return;
        }

        // scale is absolute and derives only from unscaled local mesh bounds
        Vector3 extents = render->GetBoundingBoxMesh().GetExtents();
        if (!extents.IsFinite() || extents.x <= 0.0001f || extents.y <= 0.0001f || extents.z <= 0.0001f)
        {
            return;
        }

        // Wheel assets use X for the axle; preserve the requested front/rear tire widths.
        const float measured_radius = max(extents.y, extents.z);
        const Vector3 scale(target_width / (extents.x * 2.0f), target_radius / measured_radius, target_radius / measured_radius);
        if (!scale.IsFinite() || scale.x <= 0.0f || scale.y <= 0.0f || scale.z <= 0.0f)
        {
            return;
        }

        wheel_entity->SetScaleLocal(scale);
        render->Tick();
    }

    float CarPhysics::GetVehicleThrottle() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_throttle();
    }

    float CarPhysics::GetVehicleBrake() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_brake();
    }

    float CarPhysics::GetVehicleSteering() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_steering();
    }

    float CarPhysics::GetVehicleHandbrake() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_handbrake();
    }

    bool CarPhysics::IsWheelGrounded(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->is_wheel_grounded(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelCompression(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_compression(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelSuspensionForce(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_suspension_force(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelSlipAngle(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_slip_angle(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelSlipRatio(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_slip_ratio(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelTireLoad(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_tire_load(static_cast<int>(wheel));
    }

    Vector3 CarPhysics::GetWheelContactPoint(WheelIndex wheel) const
    {
        int i = static_cast<int>(wheel);
        if (physics.GetBodyType() != BodyType::Custom || i < 0 || i >= car::wheel_count)
        {
            return Vector3::Zero;
        }
        return PhysicsWorld::ToWorldPosition(from_px_vec3(VehicleState().vehicle_simulation->get_wheel_state(i).contact_point));
    }

    Vector3 CarPhysics::GetWheelContactNormal(WheelIndex wheel) const
    {
        int i = static_cast<int>(wheel);
        if (physics.GetBodyType() != BodyType::Custom || i < 0 || i >= car::wheel_count)
        {
            return Vector3::Up;
        }
        return from_px_vec3(VehicleState().vehicle_simulation->get_wheel_state(i).contact_normal);
    }

    float CarPhysics::GetWheelSlipMagnitude(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        int i           = static_cast<int>(wheel);
        float slip_ratio = VehicleState().vehicle_simulation->get_wheel_slip_ratio(i);
        float slip_angle = VehicleState().vehicle_simulation->get_wheel_slip_angle(i);
        return sqrtf(slip_ratio * slip_ratio + slip_angle * slip_angle);
    }

    float CarPhysics::GetWheelWidth(WheelIndex wheel) const
    {
        int i = static_cast<int>(wheel);
        if (physics.GetBodyType() != BodyType::Custom || i < 0 || i >= car::wheel_count)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_config().wheel_width_for(i);
    }

    float CarPhysics::GetWheelFrictionUse(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_friction_use(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelPeakLateralForce(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_peak_lateral_force(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelPeakLongitudinalForce(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_peak_longitudinal_force(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelLateralForce(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_lateral_force(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelLongitudinalForce(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_longitudinal_force(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelAngularVelocity(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_angular_velocity(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelRPM(WheelIndex wheel) const
    {
        // convert angular velocity (rad/s) to RPM
        // rpm = (rad/s) * (60 / 2π) = (rad/s) * 9.5493
        float angular_vel = GetWheelAngularVelocity(wheel);
        return fabsf(angular_vel) * 9.5493f;
    }

    float CarPhysics::GetWheelTemperature(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_temperature(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelTempGripFactor(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 1.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_temp_grip_factor(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelBrakeTemp(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_brake_temp(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelBrakeEfficiency(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 1.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_brake_efficiency(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelSurfaceTemp(WheelIndex wheel, int zone) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_surface_temp(static_cast<int>(wheel), zone);
    }

    float CarPhysics::GetWheelCoreTemp(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_core_temp(static_cast<int>(wheel));
    }

    float CarPhysics::GetTirePressure() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_tire_pressure();
    }

    float CarPhysics::GetTirePressureOptimal() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_tire_pressure_optimal();
    }

    void CarPhysics::SetAbsEnabled(bool enabled)
    {
        if (physics.GetBodyType() == BodyType::Custom)
        {
            VehicleState().vehicle_simulation->set_abs_enabled(enabled);
        }
    }

    bool CarPhysics::GetAbsEnabled() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->get_abs_enabled();
    }

    bool CarPhysics::IsAbsActive(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->is_abs_active(static_cast<int>(wheel));
    }

    bool CarPhysics::IsAbsActiveAny() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->is_abs_active_any();
    }

    float CarPhysics::GetAbsPhase() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_abs_phase();
    }

    void CarPhysics::SetTcEnabled(bool enabled)
    {
        if (physics.GetBodyType() == BodyType::Custom)
        {
            VehicleState().vehicle_simulation->set_tc_enabled(enabled);
        }
    }

    bool CarPhysics::GetTcEnabled() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->get_tc_enabled();
    }

    bool CarPhysics::IsTcActive() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->is_tc_active();
    }

    float CarPhysics::GetTcReduction() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_tc_reduction();
    }

    bool CarPhysics::IsBurnoutActive() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->is_burnout_active();
    }

    void CarPhysics::SetTurboEnabled(bool enabled)
    {
        if (physics.GetBodyType() == BodyType::Custom)
        {
            VehicleState().vehicle_simulation->set_turbo_enabled(enabled);
        }
    }

    bool CarPhysics::GetTurboEnabled() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->get_turbo_enabled();
    }

    float CarPhysics::GetBoostPressure() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_boost_pressure();
    }

    float CarPhysics::GetBoostMaxPressure() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_boost_max_pressure();
    }

    void CarPhysics::SetDrsEnabled(bool enabled)
    {
        if (physics.GetBodyType() == BodyType::Custom)
        {
            VehicleState().vehicle_simulation->set_drs_enabled(enabled);
        }
    }

    bool CarPhysics::GetDrsEnabled() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->get_drs_enabled();
    }

    void CarPhysics::SetDrsActive(bool active)
    {
        if (physics.GetBodyType() == BodyType::Custom)
        {
            VehicleState().vehicle_simulation->set_drs_active(active);
        }
    }

    bool CarPhysics::GetDrsActive() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->get_drs_active();
    }

    void CarPhysics::SetDiffType(int type)
    {
        if (physics.GetBodyType() == BodyType::Custom)
        {
            VehicleState().vehicle_simulation->set_diff_type(type);
        }
    }

    int CarPhysics::GetDiffType() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 2;
        }
        return VehicleState().vehicle_simulation->get_diff_type();
    }

    const char* CarPhysics::GetDiffTypeName() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return "N/A";
        }
        return VehicleState().vehicle_simulation->get_diff_type_name();
    }

    float CarPhysics::GetWheelWear(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_wear(static_cast<int>(wheel));
    }

    float CarPhysics::GetWheelWearGripFactor(WheelIndex wheel) const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 1.0f;
        }
        return VehicleState().vehicle_simulation->get_wheel_wear_grip_factor(static_cast<int>(wheel));
    }

    void CarPhysics::ResetTireWear()
    {
        if (physics.GetBodyType() == BodyType::Custom)
        {
            VehicleState().vehicle_simulation->reset_tire_wear();
        }
    }

    void CarPhysics::SetManualTransmission(bool enabled)
    {
        if (physics.GetBodyType() == BodyType::Custom)
        {
            VehicleState().vehicle_simulation->set_manual_transmission(enabled);
        }
    }

    bool CarPhysics::GetManualTransmission() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->get_manual_transmission();
    }

    void CarPhysics::ShiftUp()
    {
        if (physics.GetBodyType() == BodyType::Custom)
        {
            VehicleState().vehicle_simulation->shift_up();
        }
    }

    void CarPhysics::ShiftDown()
    {
        if (physics.GetBodyType() == BodyType::Custom)
        {
            VehicleState().vehicle_simulation->shift_down();
        }
    }

    void CarPhysics::ShiftToNeutral()
    {
        if (physics.GetBodyType() == BodyType::Custom)
        {
            VehicleState().vehicle_simulation->shift_to_neutral();
        }
    }

    int CarPhysics::GetCurrentGear() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 1;
        } // neutral
        return VehicleState().vehicle_simulation->get_current_gear();
    }

    const char* CarPhysics::GetCurrentGearString() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return "N";
        }
        return VehicleState().vehicle_simulation->get_gear_string();
    }

    float CarPhysics::GetEngineRPM() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_current_engine_rpm();
    }

    float CarPhysics::GetEngineTorque() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_engine_torque_current();
    }

    float CarPhysics::GetMotorTorque() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_motor_torque();
    }

    float CarPhysics::GetIdleRPM() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_idle_rpm();
    }

    float CarPhysics::GetRedlineRPM() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return 0.0f;
        }
        return VehicleState().vehicle_simulation->get_redline_rpm();
    }

    bool CarPhysics::IsShifting() const
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return false;
        }
        return VehicleState().vehicle_simulation->get_is_shifting();
    }

    Vector3 CarPhysics::TransformVehiclePointToRender(const Vector3& point) const
    {
        return VehicleState().vehicle_render_position + VehicleState().vehicle_render_rotation * (VehicleState().vehicle_physics_rotation.Conjugate() * (point - VehicleState().vehicle_physics_position));
    }

    Quaternion CarPhysics::TransformVehicleRotationToRender(const Quaternion& rotation) const
    {
        Quaternion result = VehicleState().vehicle_render_rotation * VehicleState().vehicle_physics_rotation.Conjugate() * rotation;
        result.Normalize();
        return result;
    }

    void CarPhysics::SyncWheelOffsetsFromEntities()
    {
        if (physics.GetBodyType() != BodyType::Custom)
        {
            return;
        }

        Entity* vehicle_entity = GetEntity();
        if (!vehicle_entity)
        {
            return;
        }

        PxVec3 previous_offsets[static_cast<int>(WheelIndex::Count)];
        for (int i = 0; i < static_cast<int>(WheelIndex::Count); i++)
        {
            previous_offsets[i] = VehicleState().vehicle_simulation->get_wheel_offset(i);
        }

        for (int i = 0; i < static_cast<int>(WheelIndex::Count); i++)
        {
            Entity* wheel_entity = VehicleState().wheel_entities[i];
            if (!wheel_entity)
            {
                continue;
            }

            if (!wheel_entity->GetMatrix().IsFinite())
            {
                SP_LOG_WARNING("non finite world matrix on wheel '%s' in SyncWheelOffsetsFromEntities, skipping", wheel_entity->GetObjectName().c_str());
                continue;
            }

            Vector3 hub = Vector3::Zero;
            Vector3 center_offset = Vector3::Zero;
            if (!wheel_hub_in_vehicle(vehicle_entity, wheel_entity, hub, center_offset))
            {
                SP_LOG_WARNING("wheel '%s' is not a usable suspension hardpoint, keeping the previous offset", wheel_entity->GetObjectName().c_str());
                continue;
            }

            VehicleState().wheel_mesh_center_offsets[i] = center_offset;
            VehicleState().vehicle_simulation->set_wheel_offset(i, hub.x, hub.z);
        }

        if (VehicleState().vehicle_simulation->has_multibody() && !VehicleState().vehicle_simulation->rebuild_multibody())
        {
            // the old assembly survives a failed rebuild, the wheel offsets must keep matching it
            for (int i = 0; i < static_cast<int>(WheelIndex::Count); i++)
            {
                VehicleState().vehicle_simulation->set_wheel_offset(i, previous_offsets[i].x, previous_offsets[i].z);
            }
            SP_LOG_ERROR("failed to rebuild car suspension after wheel synchronization, keeping the previous wheel offsets");
        }
    }

    void CarPhysics::UpdateWheelTransforms()
    {
        if (physics.GetBodyType() != BodyType::Custom || !Engine::IsFlagSet(EngineMode::Playing))
        {
            return;
        }

        for (int i = 0; i < static_cast<int>(WheelIndex::Count); i++)
        {
            Entity* wheel_entity = VehicleState().wheel_entities[i];
            if (!wheel_entity)
            {
                continue;
            }

            bool is_right_wheel = (i == static_cast<int>(WheelIndex::FrontRight) || i == static_cast<int>(WheelIndex::RearRight));
            const auto& corner = VehicleState().vehicle_simulation->get_multibody_state().corners[i];
            if (!corner.upright || !corner.wheel_joint)
            {
                continue;
            }

            Vector3 wheel_position;
            Quaternion upright_rotation;
            from_px_transform(corner.upright->getGlobalPose(), wheel_position, upright_rotation);
            // The bearing fixes the centre and axle to the upright. Only twist about
            // local X belongs to the rotating mesh, even under load on the joint.
            Quaternion wheel_rotation = upright_rotation * Quaternion::FromAxisAngle(Vector3::Right, corner.wheel_joint->getAngle());
            if (!wheel_position.IsFinite() || !wheel_rotation.IsFinite())
            {
                continue;
            }

            if (is_right_wheel)
            {
                wheel_rotation *= Quaternion::FromAxisAngle(Vector3::Up, math::pi);
            }
            wheel_position = TransformVehiclePointToRender(wheel_position);
            wheel_rotation = TransformVehicleRotationToRender(wheel_rotation);
            wheel_position -= wheel_rotation * VehicleState().wheel_mesh_center_offsets[i];
            wheel_entity->SetPositionAndRotation(wheel_position, wheel_rotation);

            const Vector3 axle = upright_rotation * Vector3::Right;
            const Vector3 angular = axle * from_px_vec3(corner.wheel_body->getAngularVelocity()).Dot(axle);
            const Vector3 angular_render = TransformVehicleRotationToRender(Quaternion::Identity) * angular;
            SetWheelMotionBlur(i, angular_render);
            Entity* caliper = VehicleState().wheel_calipers[i];
            // Editor mode restores the assembly but the last contact samples
            // are still from the previous Play. Only the first physics substep
            // syncs these wheels and measures contacts for the new pose.
            if (VehicleState().wheel_offsets_synced)
                pending_tires.push_back({GetEntity()->GetObjectId(), wheel_entity->GetObjectId(), i});

            // The caliper shares the axle origin and scale, but follows the upright,
            // not the spinning wheel body. This also retains steering and camber.
            if (caliper)
            {
                if (is_right_wheel)
                    upright_rotation *= Quaternion::FromAxisAngle(Vector3::Up, math::pi);
                caliper->SetRotation(TransformVehicleRotationToRender(upright_rotation));
            }
        }
        UpdateSuspensionVisuals();
        if (!defer_tire_deformation) FlushTireDeformationBatch();
    }

    void CarPhysics::BeginTireDeformationBatch()
    {
        pending_tires.clear();
        defer_tire_deformation = true;
    }

    // Capture the same ordered rubber and lettering surfaces at grid setup
    // and first contact. Keep all scene reads on the owner thread.
    static std::vector<Render*> tire_surfaces(Entity* wheel)
    {
        std::vector<Entity*> entities = {wheel};
        wheel->GetDescendants(&entities);
        std::vector<Render*> surfaces;
        for (Entity* entity : entities)
        {
            Render* render = entity->GetComponent<Render>();
            if (!render || !render->HasGeometry() || !render->GetMaterial()) continue;
            const std::string& material = render->GetMaterial()->GetObjectName();
            if (material.find("rubber") != std::string::npos || material.find("sidewall") != std::string::npos)
                surfaces.push_back(render);
        }
        return surfaces;
    }

    static std::unique_ptr<TireVisualState> make_tire_parts(const std::vector<Render*>& surfaces)
    {
        if (surfaces.empty()) return {};
        auto pending = std::make_unique<TireVisualState>();
        pending->parts.reserve(surfaces.size());
        for (Render* render : surfaces)
        {
            TireVisualState::Part part;
            part.entity_id = render->GetEntity()->GetObjectId();
            part.source = std::static_pointer_cast<Mesh>(render->GetMesh()->shared_from_this());
            part.submesh = render->GetSubMeshIndex();
            for (const auto& other : pending->parts)
                if (other.source == part.source)
                {
                    part.mesh = other.mesh;
                    break;
                }
            if (!part.mesh)
            {
                // A private resident mesh keeps cage indices independent of streaming.
                part.mesh = std::make_shared<Mesh>();
                part.mesh->SetDynamic(true);
                part.mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessSkipCache), true);
                part.mesh->ReserveSubMeshes(part.source->GetSubMeshCount());
            }
            pending->parts.push_back(std::move(part));
        }
        return pending;
    }

    static bool matches_prepared_tire(const TireVisualState& visual, const std::vector<Render*>& surfaces)
    {
        if (surfaces.size() != visual.parts.size()) return false;
        for (size_t i = 0; i < surfaces.size(); ++i)
        {
            const auto& part = visual.parts[i];
            const Render* render = surfaces[i];
            if (part.entity_id != render->GetEntity()->GetObjectId() || part.source.get() != render->GetMesh() ||
                part.submesh != render->GetSubMeshIndex() || part.mesh->GetSubMeshCount() != part.source->GetSubMeshCount() ||
                part.source_hash != part.source->GetGeometryHash(part.submesh))
                return false;
        }
        return true;
    }

    // Each wheel owns its destination meshes. Only the source geometry is
    // shared, and ReadGeometry synchronizes access to its resident buffers.
    static bool prepare_tire_geometry(TireVisualState& visual)
    {
        SP_PROFILE_CPU();
        for (auto& part : visual.parts)
        {
            if (!part.rest_vertices)
            {
                // Preserve the original submesh IDs and insertion order. Rubber
                // and lettering can share a mesh but rims keep their source.
                std::vector<bool> copied(part.mesh->GetSubMeshCount(), false);
                for (const auto& surface : visual.parts)
                {
                    if (surface.mesh != part.mesh) continue;
                    const uint32_t i = surface.submesh;
                    if (i >= copied.size()) return false;
                    if (copied[i]) continue;
                    std::vector<RHI_Vertex_PosTexNorTan> vertices;
                    std::vector<uint32_t> indices;
                    if (!part.source->ReadGeometry(i, &indices, &vertices)) return false;
                    part.mesh->AddResidentGeometry(vertices, indices, i);
                    copied[i] = true;
                }
                auto rest = std::make_shared<const std::vector<RHI_Vertex_PosTexNorTan>>(part.mesh->GetVertices());
                for (auto& surface : visual.parts)
                    if (surface.mesh == part.mesh) surface.rest_vertices = rest;
            }

            const auto& source_vertices = *part.rest_vertices;
            const auto& surface = part.mesh->GetSubMesh(part.submesh).root;
            constexpr uint32_t block_size = TireVisualState::Part::upload_block_size;
            part.dirty_blocks.resize((source_vertices.size() + block_size - 1) / block_size);
            part.vertices.reserve(surface.vertex_count);
            for (uint32_t j = 0; j < surface.vertex_count; ++j)
            {
                const uint32_t index = surface.vertex_offset + j;
                const auto& vertex = source_vertices[index];
                const Vector3 p = vertex.get_position(), n = vertex.get_normal();
                Vector3 t = vertex.get_tangent();
                if (t.LengthSquared() < 0.1f) t = n.Cross(std::abs(n.y) < 0.9f ? Vector3::Up : Vector3::Right).Normalized();
                const Vector3 b = n.Cross(t).Normalized();
                auto& bound = part.vertices.emplace_back();
                bound.vertex_index = index;
                bound.position = p;
                bound.tangent = t;
                bound.bitangent = b;
            }
        }
        return true;
    }

    void CarPhysics::PrewarmTireGeometry()
    {
        auto& state = VehicleState();
        if (state.vehicle_sim_mode != VehicleSimMode::Full || !state.vehicle_simulation) return;
        SP_PROFILE_CPU();
        // No scene edits, GPU uploads or cage state until a loaded tire is in range.
        std::vector<int> missing;
        for (int i = 0; i < static_cast<int>(WheelIndex::Count); ++i)
        {
            if (!state.wheel_entities[i] || state.tire_visuals[i] || state.prepared_tires[i]) continue;
            state.prepared_tires[i] = make_tire_parts(tire_surfaces(state.wheel_entities[i]));
            if (state.prepared_tires[i]) missing.push_back(i);
        }
        if (missing.empty()) return;
        ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
        {
            for (uint32_t i = first; i < last; ++i)
            {
                auto& tire = state.prepared_tires[missing[i]];
                for (auto& part : tire->parts)
                    part.source_hash = part.source->GetGeometryHash(part.submesh);
                if (std::any_of(tire->parts.begin(), tire->parts.end(), [](const auto& part) { return !part.source_hash; }) ||
                    !prepare_tire_geometry(*tire))
                    tire.reset();
            }
        }, static_cast<uint32_t>(missing.size()));
    }

    static bool build_tire_bindings(TireVisualState& visual)
    {
        SP_PROFILE_CPU();
        if (!visual.parts.front().rest_vertices && !prepare_tire_geometry(visual)) return false;
        // The wheel frame is sampled at first contact exactly as for an unprepared tire.
        for (auto& part : visual.parts)
        {
            constexpr uint32_t block_size = TireVisualState::Part::upload_block_size;
            const Vector3 origin = part.to_wheel * Vector3::Zero;
            std::vector<TireVisualState::BoundVertex> bindings;
            bindings.swap(part.vertices);
            for (auto& bound : bindings)
            {
                const Vector3 wheel_position = part.to_wheel * bound.position;
                visual.cage.include_contact_vertex(wheel_position);
                bound.weights = visual.cage.bind(wheel_position, part.to_wheel * bound.tangent - origin, part.to_wheel * bound.bitangent - origin);

                const uint16_t cell = bound.weights.nodes[0];
                ++part.cell_offsets[cell + 1];
                // Source indices increase monotonically, including within each cell.
                auto& blocks = part.cell_blocks[cell];
                const uint32_t block = bound.vertex_index / block_size;
                if (blocks.empty() || blocks.back() != block) blocks.push_back(block);
            }

            // Stable counting sort over the fixed cage cells. Move an index per
            // vertex during grouping and copy the large derivative weights once.
            for (size_t cell = 1; cell < part.cell_offsets.size(); ++cell)
                part.cell_offsets[cell] += part.cell_offsets[cell - 1];
            auto cursor = part.cell_offsets;
            std::vector<uint32_t> order(bindings.size());
            for (uint32_t j = 0; j < bindings.size(); ++j)
                order[cursor[bindings[j].weights.nodes[0]]++] = j;
            part.vertices.reserve(bindings.size());
            for (uint32_t j : order) part.vertices.push_back(bindings[j]);
        }
        return true;
    }

    static void publish_tire_meshes(TireVisualState& visual)
    {
        SP_PROFILE_CPU();
        for (auto& part : visual.parts)
        {
            part.mesh->CreateGpuBuffers();
            part.mesh->SetResourceFilePath(part.source->GetResourceFilePath());
            if (Entity* entity = World::GetEntityById(part.entity_id))
                if (Render* render = entity->GetComponent<Render>())
                {
                    render->SetOwnedMesh(part.mesh, part.submesh);
                    render->SetAllowBlasUpdate(true);
                }
        }
    }

    void CarPhysics::FlushTireDeformationBatch()
    {
        defer_tire_deformation = false;
        if (pending_tires.empty()) return;
        SP_PROFILE_CPU_START("tire_deformation_all_wheels");
        struct Work { CarPhysics* car; int index; bool parallel; TireDeformationBatch batch; bool ready = false; };
        std::vector<Work> work;
        work.reserve(pending_tires.size());
        for (const PendingTire& pending : pending_tires)
        {
            Entity* entity = World::GetEntityById(pending.car);
            Physics* physics = entity ? entity->GetComponent<Physics>() : nullptr;
            if (!physics || physics->GetBodyType() != BodyType::Custom) continue;
            CarPhysics& car = Get(*physics);
            auto& state = car.VehicleState();
            // A car controller can replace the preset during PreTick. Never
            // deform a retired wheel or keep pointers across that callback.
            if (!state.vehicle_simulation || !state.wheel_entities[pending.index] ||
                state.wheel_entities[pending.index]->GetObjectId() != pending.wheel) continue;
            const auto& config = state.vehicle_simulation->get_config();
            const auto& spec = state.vehicle_simulation->get_spec();
            const auto& visual = state.tire_visuals[pending.index];
            const bool parallel = visual && visual->cage.radius == config.wheel_radius_for(pending.index) &&
                visual->cage.width == (pending.index < 2 ? spec.front_wheel_width : spec.rear_wheel_width);
            work.push_back({&car, pending.index, parallel, {}});
        }
        pending_tires.clear();
        if (work.empty())
        {
            SP_PROFILE_CPU_END();
            return;
        }
        SP_PROFILE_CPU_START("tire_prepare_batch");
        // Capture scene bindings on the main thread, then prepare cold wheels
        // alongside existing cages. No GPU or scene publication on workers.
        for (auto& wheel : work)
            if (!wheel.parallel) wheel.car->UpdateTireDeformation(wheel.index, true, &wheel.batch);
        ThreadPool::ParallelLoop([&](uint32_t first, uint32_t last)
        {
            for (uint32_t i = first; i < last; ++i)
            {
                auto& wheel = work[i];
                if (wheel.parallel)
                    wheel.car->UpdateTireDeformation(wheel.index, true, &wheel.batch);
                else if (wheel.batch.pending)
                    wheel.ready = build_tire_bindings(*wheel.batch.pending);
            }
        }, static_cast<uint32_t>(work.size()));
        for (auto& wheel : work)
        {
            if (!wheel.ready) continue;
            publish_tire_meshes(*wheel.batch.pending);
            wheel.car->VehicleState().tire_visuals[wheel.index] = std::move(wheel.batch.pending);
            wheel.car->UpdateTireDeformation(wheel.index, true, &wheel.batch);
        }
        SP_PROFILE_CPU_END();
        TireDeformationBatch batch;
        batch.skin.reserve(256);
        batch.uploads.reserve(32);
        for (auto& wheel : work)
        {
            for (auto& job : wheel.batch.skin) batch.skin.push_back(std::move(job));
            for (auto& upload : wheel.batch.uploads) batch.uploads.push_back(std::move(upload));
        }
        // One dispatch for all nearby cars, not a dispatch/barrier for every
        // material of every wheel. Mesh uploads run only after all jobs join.
        if (!batch.skin.empty())
        {
            SP_PROFILE_CPU_START("tire_mesh_skin_batch");
            std::atomic<uint32_t> next_job{0};
            ThreadPool::ParallelLoop([&](uint32_t, uint32_t)
            {
                uint32_t job;
                while ((job = next_job.fetch_add(1, std::memory_order_relaxed)) < batch.skin.size())
                    batch.skin[job]();
            }, static_cast<uint32_t>(batch.skin.size()));
            SP_PROFILE_CPU_END();
            for (auto& upload : batch.uploads) upload();
        }
        SP_PROFILE_CPU_END();
    }

    static void update_tire_bounds(const TireVisualState::Part& part, Entity* entity, Render* render)
    {
        // The override also selects the deformable meshlet path. Rest-pose
        // cone tests are not conservative for the flattened contact patch.
        const BoundingBox local = part.source->GetSubMesh(part.submesh).root.aabb;
        const BoundingBox world = local * entity->GetMatrix();
        const BoundingBox bounds(world.GetMin() - Vector3(0.12f), world.GetMax() + Vector3(0.12f));
        if (!render->HasBoundingBoxOverride() || !(render->GetBoundingBox() == bounds))
            render->SetBoundingBoxOverride(bounds);
    }

    void CarPhysics::SetWheelMotionBlur(int i, const Vector3& angular_velocity)
    {
        Entity* wheel_entity = VehicleState().wheel_entities[i];
        if (!wheel_entity) return;
        // All mesh parts use the same wheel-space pivot. Compute it once,
        // and reuse traversal storage rather than allocating for every wheel.
        const Vector3 pivot_local = wheel_entity->GetMatrix().Inverted() *
            (wheel_entity->GetPosition() + wheel_entity->GetRotation() * VehicleState().wheel_mesh_center_offsets[i]);
        thread_local vector<Entity*> spinning_parts;
        spinning_parts.clear();
        spinning_parts.push_back(wheel_entity);
        wheel_entity->GetDescendants(&spinning_parts);
        Entity* caliper = VehicleState().wheel_calipers[i];
        for (Entity* part : spinning_parts)
        {
            // the caliper is parented to the wheel but follows the upright, it must not be blurred as spinning
            if (caliper && (part == caliper || part->IsDescendantOf(caliper)))
                continue;
            if (Render* render = part->GetComponent<Render>())
                render->SetMotionBlurAngularVelocity(angular_velocity, pivot_local, wheel_entity->GetObjectId());
        }
    }

    void CarPhysics::RefreshTireBounds()
    {
        // Sequencer can move the wheels after the deformation batch, even
        // with physics paused. Rebase only the world-space overrides.
        for (const auto& visual : VehicleState().tire_visuals)
        {
            if (!visual) continue;
            for (const auto& part : visual->parts)
            {
                Entity* entity = World::GetEntityById(part.entity_id);
                Render* render = entity ? entity->GetComponent<Render>() : nullptr;
                if (render && render->GetMesh() == part.mesh.get())
                    update_tire_bounds(part, entity, render);
            }
        }
    }

    void CarPhysics::UpdateTireDeformation(int wheel_index, bool grounded, TireDeformationBatch* batch)
    {
        SP_PROFILE_CPU();
        Entity* wheel_entity = VehicleState().wheel_entities[wheel_index];
        if (!wheel_entity || !VehicleState().vehicle_simulation) return;
        const auto& state = VehicleState().vehicle_simulation->get_wheel_state(wheel_index);
        const auto& spec = VehicleState().vehicle_simulation->get_spec();
        const auto& cfg = VehicleState().vehicle_simulation->get_config();
        const float radius = cfg.wheel_radius_for(wheel_index);
        const float width = wheel_index < 2 ? spec.front_wheel_width : spec.rear_wheel_width;
        if (radius <= 0 || width <= 0) return;

        // Cheap/distant traffic keeps its undeformed mesh. Only physical tires
        // near the camera need skinning; restore the original if leaving range.
        if (Camera* camera = World::GetCamera())
            grounded &= Vector3::DistanceSquared(camera->GetEntity()->GetPosition(), wheel_entity->GetPosition()) < 18.0f * 18.0f;
        grounded &= state.grounded && state.tire_load > 0;
        auto& visual = VehicleState().tire_visuals[wheel_index];
        if (!visual && !grounded) return;
        const Quaternion rotation = wheel_entity->GetRotation();
        const Vector3 hub = wheel_entity->GetPosition() + rotation * VehicleState().wheel_mesh_center_offsets[wheel_index];
        const Matrix wheel_frame(hub, rotation, Vector3::One);
        Vector3 normal = from_px_vec3(state.contact_normal);
        normal = rotation.Conjugate() * (VehicleState().vehicle_render_rotation * (VehicleState().vehicle_physics_rotation.Conjugate() * normal));
        // Contact points are relative to the rebased PhysX scene; the visual hub is in world space.
        const Vector3 contact_world = PhysicsWorld::ToWorldPosition(from_px_vec3(state.contact_point));
        const Vector3 point = rotation.Conjugate() * (TransformVehiclePointToRender(contact_world) - hub);
        float distance = -normal.Dot(point);
        grounded &= car::prepare_tire_contact_plane(normal, distance, radius, spec.tire_rim_radius);

        // Build immutable bindings once per wheel/size. Never modify cached
        // imported geometry: all four tires and all cars share those resources.
        if (visual && (visual->cage.radius != radius || visual->cage.width != width))
        {
            for (auto& part : visual->parts)
                if (Entity* entity = World::GetEntityById(part.entity_id))
                    if (Render* render = entity->GetComponent<Render>())
                    {
                        render->SetMesh(part.source.get(), part.submesh);
                        render->ClearBoundingBoxOverride();
                        render->SetAllowBlasUpdate(false);
                    }
            visual.reset();
        }
        if (!visual)
        {
            if (!grounded) return;
            const auto surfaces = tire_surfaces(wheel_entity);
            auto pending = std::move(VehicleState().prepared_tires[wheel_index]);
            if (!pending || !matches_prepared_tire(*pending, surfaces))
                pending = make_tire_parts(surfaces);
            if (!pending) return;
            pending->cage.initialize(radius, width, spec.tire_rim_radius);
            const Matrix world_to_wheel = wheel_frame.Inverted();
            for (size_t i = 0; i < surfaces.size(); ++i)
            {
                auto& part = pending->parts[i];
                part.to_wheel = surfaces[i]->GetEntity()->GetMatrix() * world_to_wheel;
                part.from_wheel = part.to_wheel.Inverted();
            }
            if (batch)
            {
                batch->pending = std::move(pending);
                return;
            }
            if (!build_tire_bindings(*pending)) return;
            publish_tire_meshes(*pending);
            visual = std::move(pending);
        }

        // At rest, keep the solved shape until the support plane moves by a
        // tenth of a millimetre. Compare to the last solve so motion accumulates.
        const float peak_loss = car::tread_loss(state.peak_wear());
        const bool upload = std::abs(peak_loss - visual->previous_peak_loss) > 0.0001f || !visual->has_shape || grounded != visual->deformed || (grounded &&
            ((normal - visual->previous_normal).LengthSquared() > 1e-6f ||
             std::abs(distance - visual->previous_distance) > 0.0001f ||
             std::abs(state.pressure_bar - visual->previous_pressure) > 0.001f ||
             std::abs(spec.tire_vertical_stiffness - visual->previous_reference_stiffness) > 1.0f));
        const auto previous_cells = visual->active_cells;
        if (upload)
        {
            SP_PROFILE_CPU_START("tire_cage_solve");
            // The mesh and the physics probes sample the same tread phase.
            // Retain sparse uploads for losses below the contact tolerance.
            std::array<float, car::tire_cage::sectors> loss{};
            if (grounded && peak_loss > 0.0001f)
            {
                // Right wheel meshes face outward via a half turn about Y.
                const float sign = wheel_index % 2 ? -1.0f : 1.0f;
                for (int sector = 0; sector < car::tire_cage::sectors; ++sector)
                {
                    const float phase = sign * (math::pi - sector * (math::pi_2 / car::tire_cage::sectors));
                    const float depth = car::tread_loss(state.wear_at(phase));
                    if (depth > 0.0001f) loss[sector] = depth;
                }
            }
            visual->cage.solve(normal, distance, grounded, state.pressure_bar, spec.tire_vertical_stiffness, loss.data());
            visual->previous_peak_loss = peak_loss;
            SP_PROFILE_CPU_END();
            visual->previous_normal = normal;
            visual->previous_distance = distance;
            visual->previous_pressure = state.pressure_bar;
            visual->previous_reference_stiffness = spec.tire_vertical_stiffness;
            visual->has_shape = true;
            visual->active_cells.fill(false);
            for (int band = 0; band < car::tire_cage::bands - 1; ++band)
                for (int lane = 0; lane < car::tire_cage::lanes - 1; ++lane)
                    for (int a = 0; a < car::tire_cage::sectors; ++a)
                        visual->active_cells[car::tire_cage::index(band, lane, a)] =
                            visual->cage.active_sectors[a] || visual->cage.active_sectors[(a + 1) % car::tire_cage::sectors];
        }
        for (auto& part : visual->parts)
        {
            Entity* entity = World::GetEntityById(part.entity_id);
            Render* render = entity ? entity->GetComponent<Render>() : nullptr;
            if (!render || render->GetMesh() != part.mesh.get()) continue;
            update_tire_bounds(part, entity, render);
            if (upload)
            {
                auto& vertices = part.mesh->GetVertices();
                const auto& original = *part.rest_vertices;
                const Vector3 origin = part.from_wheel * Vector3::Zero;
                const Vector3 wheel_origin = part.to_wheel * Vector3::Zero;
                const Vector3 plane_normal(
                    normal.Dot(part.to_wheel * Vector3::Right - wheel_origin),
                    normal.Dot(part.to_wheel * Vector3::Up - wheel_origin),
                    normal.Dot(part.to_wheel * Vector3::Forward - wheel_origin));
                const float plane_distance = normal.Dot(wheel_origin) + distance;
                const Vector3 contact_direction = part.from_wheel * normal - origin;
                SP_PROFILE_CPU_START("tire_mesh_prepare");
                // Only contact sectors need a displacement transform. Clear the others
                // because a vertex can interpolate across the patch boundary.
                auto& local_displacement = part.local_displacement;
                auto& dirty_cells = part.dirty_cells;
                uint32_t dirty_count = 0;
                std::fill(part.dirty_blocks.begin(), part.dirty_blocks.end(), 0);
                for (uint16_t cell = 0; cell < car::tire_cage::node_count; ++cell)
                {
                    local_displacement[cell] = visual->cage.active_sectors[cell % car::tire_cage::sectors]
                        ? part.from_wheel * visual->cage.displacement[cell] - origin : Vector3::Zero;
                    if ((visual->active_cells[cell] || previous_cells[cell]) &&
                        part.cell_offsets[cell] != part.cell_offsets[cell + 1])
                    {
                        dirty_cells[dirty_count++] = cell;
                        for (uint32_t block : part.cell_blocks[cell]) part.dirty_blocks[block] = 1;
                    }
                }
                auto skin_range = [&part, &vertices, &original, &local_displacement,
                    visual_ptr = visual.get(), grounded, plane_normal, plane_distance, contact_direction](uint32_t begin, uint32_t end)
                {
                    for (uint32_t j = begin; j < end; ++j)
                    {
                        const auto& bound = part.vertices[j];
                        auto& vertex = vertices[bound.vertex_index];
                        if (!visual_ptr->active_cells[bound.weights.nodes[0]])
                        {
                            vertex = original[bound.vertex_index];
                            continue;
                        }
                        Vector3 p = bound.position, t = bound.tangent, b = bound.bitangent;
                        car::tire_cage::skin(local_displacement, bound.weights, p, t, b);
                        // Contact belongs to actual rubber vertices, not to the
                        // enclosing cage. Resolve interpolation error against
                        // the same physical support plane, including its tangent
                        // derivative, so a rounded tread cannot penetrate it.
                        if (grounded) car::project_tire_vertex(p, t, b, plane_normal, plane_distance, contact_direction);
                        vertex.set_position(p);
                        const Vector3 n = t.Cross(b);
                        // Octahedral packing is scale invariant; no square roots needed.
                        vertex.set_normal(n.LengthSquared() > 1e-12f ? n : original[bound.vertex_index].get_normal());
                        vertex.set_tangent(t.LengthSquared() > 1e-12f ? t : original[bound.vertex_index].get_tangent());
                    }
                };
                // Combine adjacent vertex ranges before splitting work across wheels.
                for (uint32_t c = 0; c < dirty_count;)
                {
                    const uint16_t cell = dirty_cells[c++];
                    const uint32_t begin = part.cell_offsets[cell];
                    uint32_t last = part.cell_offsets[cell + 1];
                    while (c < dirty_count && part.cell_offsets[dirty_cells[c]] == last)
                        last = part.cell_offsets[dirty_cells[c++] + 1];
                    for (uint32_t first = begin; first < last; first += 1024)
                    {
                        const uint32_t end = std::min(first + 1024, last);
                        if (batch) batch->skin.push_back([skin_range, first, end]() { skin_range(first, end); });
                        else skin_range(first, end);
                    }
                }
                SP_PROFILE_CPU_END();
                auto upload_ranges = [&part, &vertices, render, dirty_count]()
                {
                    // Merge adjacent dirty blocks into uploads. This includes arcs
                    // leaving contact, whose vertices were restored above.
                    for (uint32_t block = 0; block < part.dirty_blocks.size();)
                    {
                        if (!part.dirty_blocks[block]) { ++block; continue; }
                        const uint32_t first = block++;
                        while (block < part.dirty_blocks.size() && part.dirty_blocks[block]) ++block;
                        const uint32_t begin = first * TireVisualState::Part::upload_block_size;
                        const uint32_t end = std::min(block * TireVisualState::Part::upload_block_size,
                            static_cast<uint32_t>(vertices.size()));
                        const auto& surface = part.mesh->GetSubMesh(part.submesh).root;
                        const uint32_t first_vertex = std::max(begin, surface.vertex_offset);
                        const uint32_t last_vertex = std::min(end, surface.vertex_offset + surface.vertex_count);
                        if (last_vertex > first_vertex)
                            part.mesh->UploadVertexRange(first_vertex, last_vertex - first_vertex);
                    }
                    if (dirty_count) render->SetNeedsBlasRefit(true);
                };
                if (batch && dirty_count) batch->uploads.push_back(upload_ranges);
                else upload_ranges();
            }

        }
        visual->deformed = grounded;
    }

    void CarPhysics::CaptureCheapWheelRestPoses()
    {
        for (int i = 0; i < static_cast<int>(WheelIndex::Count); i++)
        {
            Entity* wheel_entity = VehicleState().wheel_entities[i];
            if (!wheel_entity)
            {
                continue;
            }
            if (!VehicleState().cheap_wheel_rest_captured[i])
            {
                VehicleState().cheap_wheel_local_pos[i] = wheel_entity->GetPositionLocal();
                VehicleState().cheap_wheel_local_rot[i] = wheel_entity->GetRotationLocal();
                VehicleState().cheap_wheel_rest_captured[i] = true;
            }
        }
    }

    void CarPhysics::UpdateTrafficWheels(float speed, float curvature, float delta_time)
    {
        if (VehicleState().vehicle_simulation_active || physics.GetBodyType() != BodyType::Custom) return;
        const auto& preset = EnsureVehicleSimulation()->get_spec();
        const float radius = std::max((preset.front_wheel_radius + preset.rear_wheel_radius) * 0.5f, 0.2f);
        VehicleState().cheap_wheel_angular_speed = speed / radius;
        VehicleState().cheap_wheel_roll = fmodf(VehicleState().cheap_wheel_roll + speed * delta_time / radius, math::pi * 2.0f);
        VehicleState().cheap_steer_angle = std::clamp(atanf(curvature * preset.wheelbase), -preset.max_steer_angle, preset.max_steer_angle);
        UpdateCheapWheelTransforms();
    }

    void CarPhysics::UpdateCheapWheelTransforms()
    {
        // traffic also drives in the editor, on its lane and without simulation
        if (physics.GetBodyType() != BodyType::Custom || (VehicleState().vehicle_simulation_active && !Engine::IsFlagSet(EngineMode::Playing)))
        {
            return;
        }

        CaptureCheapWheelRestPoses();

        Entity* vehicle_entity = GetEntity();
        if (!vehicle_entity)
        {
            return;
        }

        const Vector3 vehicle_position = vehicle_entity->GetPosition();
        const Quaternion vehicle_rotation = vehicle_entity->GetRotation();
        Vector3 car_right = vehicle_rotation * Vector3::Right;
        Vector3 car_up = vehicle_rotation * Vector3::Up;
        if (car_right.LengthSquared() > 0.0001f)
        {
            car_right.Normalize();
        }
        if (car_up.LengthSquared() > 0.0001f)
        {
            car_up.Normalize();
        }

        const Quaternion spin = Quaternion::FromAxisAngle(car_right, VehicleState().cheap_wheel_roll);
        const Quaternion steer_q = Quaternion::FromAxisAngle(car_up, VehicleState().cheap_steer_angle);

        for (int i = 0; i < static_cast<int>(WheelIndex::Count); i++)
        {
            Entity* wheel_entity = VehicleState().wheel_entities[i];
            if (!wheel_entity || !VehicleState().cheap_wheel_rest_captured[i])
            {
                continue;
            }

            const bool is_front =
                i == static_cast<int>(WheelIndex::FrontLeft) ||
                i == static_cast<int>(WheelIndex::FrontRight);
            const Quaternion base = vehicle_rotation * VehicleState().cheap_wheel_local_rot[i];
            Quaternion wheel_rotation = (is_front ? steer_q : Quaternion::Identity) * spin * base;
            const Vector3 rest_hub = VehicleState().cheap_wheel_local_pos[i] +
                VehicleState().cheap_wheel_local_rot[i] * VehicleState().wheel_mesh_center_offsets[i];
            Vector3 wheel_position = vehicle_position + vehicle_rotation * rest_hub;
            wheel_position -= wheel_rotation * VehicleState().wheel_mesh_center_offsets[i];
            if (!wheel_position.IsFinite() || !wheel_rotation.IsFinite())
            {
                continue;
            }
            wheel_entity->SetPositionAndRotation(wheel_position, wheel_rotation);
            const Vector3 axis = (is_front ? steer_q : Quaternion::Identity) * car_right;
            // All mesh parts use the same wheel-space pivot. Compute it once,
            // and reuse traversal storage rather than allocating for every wheel.
            const Vector3 pivot_local = wheel_entity->GetMatrix().Inverted() *
                (wheel_position + wheel_rotation * VehicleState().wheel_mesh_center_offsets[i]);
            thread_local vector<Entity*> spinning_parts;
            spinning_parts.clear();
            spinning_parts.push_back(wheel_entity);
            wheel_entity->GetDescendants(&spinning_parts);
            Entity* caliper = VehicleState().wheel_calipers[i];
            for (Entity* part : spinning_parts)
            {
                if (caliper && (part == caliper || part->IsDescendantOf(caliper)))
                    continue;
                if (Render* render = part->GetComponent<Render>())
                    render->SetMotionBlurAngularVelocity(axis * VehicleState().cheap_wheel_angular_speed, pivot_local, wheel_entity->GetObjectId());
            }
            if (caliper)
                caliper->SetRotation((is_front ? steer_q : Quaternion::Identity) * base);
            if (VehicleState().tire_visuals[i]) UpdateTireDeformation(i, false);
        }
    }

    void* CarPhysics::Create()
    {
        PxPhysics* physics = static_cast<PxPhysics*>(PhysicsWorld::GetPhysics());
        PxScene* scene     = static_cast<PxScene*>(PhysicsWorld::GetScene());

        EnsureVehicleSimulation();
        if (VehicleState().vehicle_sim_mode == VehicleSimMode::Full)
        {
            PhysicsWorld::RebaseOrigin(GetEntity()->GetPosition());
        }
        car::setup_params params;
        params.physics = physics;
        params.scene   = scene;
        params.create_mechanisms = VehicleState().vehicle_sim_mode == VehicleSimMode::Full;

        if (VehicleState().vehicle_simulation->setup(params))
        {
            const Vector3 origin = PhysicsWorld::GetOrigin();
            VehicleState().vehicle_simulation->shift_origin(PxVec3(origin.x, origin.y, origin.z) - VehicleState().vehicle_simulation->get_scene_origin());
            PxRigidDynamic* body = VehicleState().vehicle_simulation->get_body();

            Vector3 pos = PhysicsWorld::ToPhysicsPosition(GetEntity()->GetPosition());
            PxTransform current_pose = body->getGlobalPose();
            // Preserve the loaded pitch established by Simulation::setup.
            current_pose.p.x = pos.x;
            current_pose.p.z = pos.z;
            body->setGlobalPose(current_pose);
            if (params.create_mechanisms)
            {
                if (!VehicleState().vehicle_simulation->rebuild_multibody(false))
                {
                    SP_LOG_ERROR("failed to place car suspension assembly");
                }
            }
            if (VehicleState().chassis_entity)
            {
                BuildChassisConvexShapes(VehicleState().chassis_entity, VehicleState().chassis_entities_to_exclude);
            }
            body->userData = reinterpret_cast<void*>(GetEntity());
            tag_actor_shapes(body, 2, VehicleState().vehicle_simulation->multibody_collision_group());
            if (!VehicleState().vehicle_simulation_active)
            {
                VehicleState().vehicle_simulation->set_simulation_enabled(false);
            }
            else if (VehicleState().vehicle_sim_mode == VehicleSimMode::Cheap)
            {
                VehicleState().vehicle_simulation->set_mechanism_simulation_enabled(false);
                body->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, true);
            }

            // run the vehicle force model in lockstep with the fixed physics step
            register_active_vehicle(this);
        }
        else
        {
            SP_LOG_ERROR("failed to create vehicle physics body");
        }

        return GetVehicleSimulation()->get_body();
    }
    void CarPhysics::Remove()
    {
        unregister_active_vehicle(this);
        if (!m_vehicle) return;
        if (VehicleState().vehicle_simulation && VehicleState().vehicle_simulation->get_body())
        {
            PhysicsWorld::RemoveActor(
                VehicleState().vehicle_simulation->get_body()
            );
            VehicleState().vehicle_simulation->destroy();
        }

    }
    void CarPhysics::ShiftOrigin(const Vector3& shift)
    {
        if (VehicleState().vehicle_simulation) VehicleState().vehicle_simulation->shift_origin(to_px_vec3(shift));
    }
    bool CarPhysics::SetTransform(const Vector3& position, const Quaternion& rotation, bool rebuild_vehicle)
    {
        if (!m_vehicle) return false;
        m_vehicle->vehicle_physics_position = position;
        m_vehicle->vehicle_physics_rotation = rotation;
        m_vehicle->vehicle_render_position = position;
        m_vehicle->vehicle_render_rotation = rotation;
        // for vehicles, use the simulation body directly
        PxRigidDynamic* vehicle_body = VehicleState().vehicle_simulation ? VehicleState().vehicle_simulation->get_body() : nullptr;
        if (physics.GetBodyType() == BodyType::Custom && vehicle_body)
        {
            if (VehicleState().vehicle_sim_mode == VehicleSimMode::Full)
            {
                PhysicsWorld::RebaseOrigin(position);
            }
            PxTransform pose = to_px_transform(position, rotation);
            // A model change recalculates inertia before rebuilding the suspension.
            // Keep its actors together with the chassis during the spawn lift.
            VehicleState().vehicle_simulation->set_assembly_pose(pose);

            // reset wheel angular velocities
            for (int i = 0; i < 4; i++)
            {
                VehicleState().vehicle_simulation->set_wheel_angular_velocity(i, 0.0f);
            }

            if (rebuild_vehicle)
            {
                auto& state = VehicleState();
                auto& simulation = *state.vehicle_simulation;
                if (simulation.has_multibody() && !simulation.rebuild_multibody(false))
                {
                    SP_LOG_ERROR("failed to rebuild suspension after vehicle reset");
                }
                // Both physics modes need a fresh drivetrain. This also records the reset.
                simulation.reset_drivetrain_transients();
                simulation.reset_wheel_thermals();
                state.cheap_wheel_roll = state.cheap_wheel_angular_speed = state.cheap_steer_angle = 0.0f;
                state.water = {};
            }
            else
                VehicleState().vehicle_simulation->record_reset();
            VehicleState().vehicle_simulation->clear_force_accumulators();
            return true;
        }

        return false;
    }
    CarPhysics::~CarPhysics() { Remove(); }
    CarPhysics& CarPhysics::Get(const Physics& owner)
    {
        return static_cast<CarPhysics&>(owner.EnsureCustomBody());
    }
    void CarPhysics::Initialize()
    {
        Physics::SetBodyFactory([](Physics& owner) -> unique_ptr<PhysicsBody> { return make_unique<CarPhysics>(owner); });
        RegisterVehicleContacts();
    }
}
