/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "../../car/car_physics.h"
#include "../../profiling/profiler.h"
#include "traffic.h"
#include "../roads/road_race.h"
#include "camera.h"
#include "../traffic/road_traffic_world.h"
#include "physics.h"
#include "spline.h"
#include "../../car/car.h"
#include "../../car/car_presets.h"
#include "../../core/engine.h"
#include "../../core/thread_pool.h"
#include "../../core/timer.h"
#include "../../file_system/file_system.h"
#include "../../geometry/mesh.h"
#include "../../physics/physics_world.h"
#include "../../resource/resource_cache.h"
#include "../entity.h"
#include "../world.h"
#include "../roads/street_fit.h"
#include "../traffic/traffic_furniture.h"
#include "../traffic/traffic_indicators.h"
#include "../traffic/traffic_population.h"
#include "terrain.h"
#include "../../../third_party/pugixml/pugixml.hpp"
#include <unordered_set>

using namespace std;
using namespace spartan::math;

namespace spartan
{
    namespace
    {
        constexpr float gravity = 9.81f;
        constexpr float sensor_height = 1.0f;
        constexpr float visit_cell_size = 18.0f;
        constexpr float spawn_separation = 12.0f;
        constexpr float decision_interval = 0.1f;
        constexpr float embody_distance = 500.0f; // a car nearer than this gets a body
        constexpr float disembody_distance = 620.0f;
        constexpr float pop_distance = 120.0f; // nearer than this an unlit car doesn't appear in front of the player
        constexpr float aware_distance = 750.0f; // up to here everyone keeps to the rules, seen or not

        constexpr float steering_samples[] = { -1.0f, -0.72f, -0.48f, -0.3f, -0.18f, -0.08f, 0.0f, 0.08f, 0.18f, 0.3f, 0.48f, 0.72f, 1.0f };

        Physics* find_physics(Entity* entity)
        {
            for (Entity* current = entity; current; current = current->GetParent())
            {
                if (Physics* physics = current->GetComponent<Physics>())
                {
                    return physics;
                }
            }
            return nullptr;
        }

        Vector3 planar(Vector3 value)
        {
            value.y = 0.0f;
            if (!std::isfinite(value.x) || !std::isfinite(value.z))
            {
                return Vector3::Zero;
            }
            return value;
        }

        Vector3 horizontal(Vector3 value)
        {
            value = planar(value);
            if (value.LengthSquared() > 0.0001f)
            {
                value.Normalize();
            }
            return value;
        }

        float signed_angle(const Vector3& from, const Vector3& to)
        {
            return atan2f(Vector3::Dot(Vector3::Cross(from, to), Vector3::Up), Vector3::Dot(from, to));
        }

        float positive_or(float value, float fallback)
        {
            return std::isfinite(value) && value > 0.0f ? value : fallback;
        }

        // Whoever is looking at the traffic. A long lens brings a car closer just like flying up to it does.
        struct Viewer
        {
            Vector3 focus = Vector3::Zero; // the player or the car in view, the camera can be elsewhere
            Vector3 eye   = Vector3::Zero;
            Camera* camera = nullptr;
            float zoom     = 1.0f;

            Viewer(const Vector3& position) : focus(position), eye(position), camera(World::GetCamera())
            {
                if (camera)
                {
                    eye  = camera->GetEntity()->GetPosition();
                    zoom = std::clamp(1.0f / tanf(std::max(camera->GetFovHorizontalRad(), 0.02f) * 0.5f), 1.0f, 12.0f); // 1 at 90 degrees
                }
            }

            bool Sees(const Vector3& position, float radius) const
            {
                return camera && camera->IsInViewFrustum(BoundingBox(position - Vector3(radius), position + Vector3(radius)));
            }

            // how far away something looks
            float Distance(const Vector3& position, float radius = 0.0f) const
            {
                const float from_eye = std::max((position - eye).Length() - radius, 0.0f);
                const float straight = std::min(from_eye, std::max((position - focus).Length() - radius, 0.0f));
                return zoom > 1.1f && from_eye / zoom < straight && Sees(position, std::max(radius, 4.0f)) ? from_eye / zoom : straight;
            }

            // The lower the sooner it gets a body. What is behind the camera can wait, unless it is so near that a turn of the head shows it.
            float Priority(const Vector3& position) const
            {
                const float distance = Distance(position);
                return distance < 120.0f || Sees(position, 4.0f) ? distance : 120.0f + (distance - 120.0f) * 2.0f;
            }
        };

        // The lane is a polyline. Use the axle contact points for grade and
        // heading so the chassis doesn't pitch or yaw in steps at each vertex.
        road_traffic::Pose road_pose(const road_traffic::Path& path, float distance, float wheelbase)
        {
            auto pose = path.Sample(distance);
            const float half = std::min({wheelbase * 0.5f, distance, path.Length() - distance});
            if (half > 0.05f)
            {
                const Vector3 rear = path.Sample(distance - half).position;
                const Vector3 front = path.Sample(distance + half).position;
                const Vector3 chord = front - rear;
                if (planar(chord).LengthSquared() > 0.01f)
                {
                    pose.tangent = chord.Normalized();
                    pose.position.y = (rear.y + front.y) * 0.5f;
                }
            }
            return pose;
        }

        // A speed envelope for constant braking, with a short response time.
        // Both simulation modes use the same limits and release the brake from
        // rest with a ramp instead of applying full throttle on a green light.
        float road_acceleration(float speed, float target, float distance, float previous, float dt, float caution = 1.0f)
        {
            constexpr float braking = 2.5f;
            constexpr float response = 0.3f;
            const float stop_speed = sqrtf(2.0f * braking * std::max(distance - 0.06f, 0.0f));
            const float approach = (stop_speed - speed) / response - braking;
            const float demand = std::min(approach, (target - speed) * 2.0f);
            // Allow sudden braking if a player cuts in, or an exit gets blocked.
            const float fall = demand < -3.5f ? 8.0f : 7.0f * dt;
            return std::clamp(previous + std::clamp(demand - previous, -fall, 4.0f * dt / caution), -7.0f, 2.0f / caution);
        }
    }

    Traffic::Traffic(Entity* entity) : Component(entity)
    {
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_bounds_min, Vector3);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_bounds_max, Vector3);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_car_file, string);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_car_prefab, string);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_car_count, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_simulation_frequency, float);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_physics_radius, float);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_physics_exit_radius, float);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_follow_roads, bool);
        m_rolling.spline_speed = 10.0f;
    }

    Traffic::~Traffic()
    {
        Stop();
        if (m_furniture) m_furniture->Clear();
        if (m_population) Renderer::SetDistantCars({});
    }

    bool Traffic::PrepareWorld()
    {
        if (m_preload_state && !m_preload_state->completed.load(std::memory_order_acquire)) return false;
        if (m_follow_roads) BuildRoadNetwork();
        return true;
    }

    void Traffic::Start()
    {
        // destroy live cars but keep a warm car mesh preload from world load
        const vector<Car*> cars = Car::GetAll();
        for (Driver& driver : m_drivers)
        {
            if (driver.car && find(cars.begin(), cars.end(), driver.car) != cars.end())
            {
                driver.car->SetThrottle(0.0f);
                driver.car->SetBrake(1.0f);
                driver.car->SetSteering(0.0f);
                driver.car->Destroy();
            }
            driver.car = nullptr;
            driver.entity = nullptr;
            driver.physics = nullptr;
            Disembody(driver);
        }
        m_drivers.clear();
        m_next_spawn_index = 0;
        if (m_follow_roads && (m_road_network->edges.empty() || m_road_network_revision != Spline::GetRoadNetworkRevision()))
        {
            BuildRoadNetwork();
        }
        BeginSpawn();
    }

    void Traffic::Stop()
    {
        if (m_preload_state && !m_preload_state->succeeded.load(memory_order_acquire))
        {
            // never spin wait on the main thread, the shared state keeps the worker safe until it finishes
            m_preload_state->cancelled.store(true, memory_order_release);
            m_preload_state.reset();
        }
        m_next_spawn_index = 0;
        m_spawning = false;
        m_car_path.clear();

        const vector<Car*> cars = Car::GetAll();
        for (Driver& driver : m_drivers)
        {
            if (driver.car && find(cars.begin(), cars.end(), driver.car) != cars.end())
            {
                driver.car->SetThrottle(0.0f);
                driver.car->SetBrake(1.0f);
                driver.car->SetSteering(0.0f);
                driver.car->Destroy();
            }
            driver.car = nullptr;
            driver.entity = nullptr;
            driver.physics = nullptr;
            Disembody(driver);
        }
        m_drivers.clear();
    }

    void Traffic::Tick()
    {
        SP_PROFILE_CPU();
        const float delta_time = std::clamp(static_cast<float>(Timer::GetDeltaTimeSec()), 0.0f, 0.1f);
        const bool playing = Engine::IsFlagSet(EngineMode::Playing);
        const bool paused  = playing && Engine::IsFlagSet(EngineMode::Paused);
        if (!m_follow_roads && (!playing || paused))
        {
            return;
        }

        // The same traffic runs in play, in the editor and under a paused camera, every light is a car wherever one looks from.
        if (!playing)
        {
            m_signal_time += m_furniture ? 0.0 : delta_time;
            if (!m_spawning && !World::IsLoadingFromFile())
            {
                BeginSpawn();
            }
        }
        if (!paused)
        {
            UpdateSignals(delta_time);
        }
        UpdateVehicles(delta_time, paused);
        UpdateBodies(delta_time);
        SpawnNext();
        UpdateLights();
        if (paused)
        {
            for (Driver& driver : m_drivers)
            {
                if (driver.car && driver.vehicle != road_traffic::invalid)
                {
                    driver.car->TickLamps(delta_time, driver.brake);
                }
            }
            return;
        }
        if (m_drivers.empty())
        {
            return;
        }

        const vector<Car*> cars = Car::GetAll();
        static vector<Car*> sorted_cars;
        sorted_cars = cars;
        std::sort(sorted_cars.begin(), sorted_cars.end());
        Camera* camera = World::GetCamera();
        Vector3 player_position;
        Vector3 player_velocity;
        const bool has_player = GetPlayerState(player_position, player_velocity);
        const Viewer viewer(player_position);

        // Traffic must leave room for every racer, even when the camera
        // follows a different car. Take one snapshot for the whole pool.
        auto half_axis = [](const Car* car)
        {
            if (!car || !car->GetRootEntity())
                return Vector3::Zero;
            const car::car_definition* definition = car->GetDefinition();
            const float span = definition ? definition->performance.length - definition->performance.width : 2.8f;
            return horizontal(car->GetRootEntity()->GetForward()) * std::max(0.5f * span, 0.0f);
        };
        // Pack a stable snapshot once. No driver sees a mix of old and new
        // poses, and proximity tests only touch this compact array.
        auto& road_users = m_road_users;
        road_users.clear();
        road_users.reserve(cars.size() + 1);
        const Car* viewed = Car::GetViewed();
        if (has_player && playing) // nobody stands on the road in the editor, only a camera
            road_users.push_back({player_position, player_velocity, half_axis(viewed), viewed ? 1.0f : 0.45f});
        for (Car* car : cars)
        {
            if (!car || car == viewed || !car->GetAiDriver())
                continue;
            Entity* root = car->GetRootEntity();
            if (root && root->IsActive())
            {
                Physics* body = root->GetComponent<Physics>();
                road_users.push_back({root->GetPosition(), body ? planar(body->GetLinearVelocity()) : Vector3::Zero, half_axis(car)});
            }
        }

        // Limit simultaneous collision-enabled traffic vehicles to the nearest 8 cars and pace
        // activations to 1 per frame so dense traffic jams never spike PhysX simulation.
        constexpr uint32_t max_active_physics_cars = 8;
        static vector<pair<float, size_t>> physics_candidates;
        static vector<uint8_t> physics_desired;
        physics_candidates.clear();
        physics_desired.assign(m_drivers.size(), 0);
        for (size_t i = 0; i < m_drivers.size(); ++i)
        {
            Driver& driver = m_drivers[i];
            if (!driver.car || !std::binary_search(sorted_cars.begin(), sorted_cars.end(), driver.car))
            {
                driver.car = nullptr;
                driver.entity = nullptr;
                driver.physics = nullptr;
                Disembody(driver);
                continue;
            }
            if (!driver.entity || !driver.physics || driver.entity->GetComponent<Physics>() != driver.physics)
            {
                driver.car = nullptr;
                driver.entity = nullptr;
                driver.physics = nullptr;
                Disembody(driver);
                continue;
            }
            if (m_follow_roads)
            {
                if (driver.vehicle == road_traffic::invalid) continue; // a spare body
                PrepareRoute(driver, delta_time);
                const Vector3 forward = driver.entity->GetForward();
                const float span = std::max(0.0f, driver.limits.half_length - driver.limits.half_width);
                road_users.push_back({driver.entity->GetPosition(), forward * driver.spline_speed,
                    forward * span, driver.limits.half_width, &driver});
            }
            if (has_player && playing) // physics doesn't step in the editor
            {
                if (driver.physics_cooldown > 0.0f)
                {
                    driver.physics_cooldown = std::max(0.0f, driver.physics_cooldown - delta_time);
                }
                Vector3 offset = driver.entity->GetPosition() - player_position;
                offset.y = 0.0f;
                const float radius = driver.physics_active ? m_physics_exit_radius : m_physics_radius;
                const float dist_sq = offset.LengthSquared();
                if (dist_sq <= radius * radius)
                {
                    // Apply strong distance hysteresis (-20 m) to already-active physics cars so
                    // vehicles near the 8-car boundary never ping-pong between spline and PhysX.
                    const float score = sqrtf(dist_sq) - (driver.physics_active ? 20.0f : 0.0f);
                    physics_candidates.emplace_back(score, i);
                }
            }
        }
        if (m_population && has_player)
        {
            // the cars further out have no body yet, the ones that have one still queue behind them
            m_population->Around([&](const Vector3& center, float radius) { return viewer.Distance(center, radius) < aware_distance; },
                [&](size_t, const road_traffic::Population::Vehicle& other)
            {
                road_users.push_back({other.position, other.forward * other.speed, other.forward * 1.35f, 0.95f, other.speed < 2.0f ? &m_waiting : &m_rolling});
            });
        }
        if (physics_candidates.size() > max_active_physics_cars)
        {
            std::nth_element(physics_candidates.begin(), physics_candidates.begin() + max_active_physics_cars, physics_candidates.end());
            physics_candidates.resize(max_active_physics_cars);
        }
        for (const auto& [score, idx] : physics_candidates)
        {
            physics_desired[idx] = 1;
        }

        if (m_follow_roads) ControlJunctions(delta_time, road_users);
        uint32_t activations_this_frame = 0;
        for (size_t i = 0; i < m_drivers.size(); ++i)
        {
            Driver& driver = m_drivers[i];
            if (!driver.car || !driver.entity || !driver.physics || (m_follow_roads && driver.vehicle == road_traffic::invalid))
            {
                continue;
            }

            const bool want_physics = physics_desired[i] != 0;
            if (!want_physics && driver.physics_active && driver.physics_cooldown <= 0.0f)
            {
                SetPhysicsActive(driver, false);
                driver.physics_cooldown = 2.0f;
            }
            else if (want_physics && !driver.physics_active && driver.physics_cooldown <= 0.0f && activations_this_frame < 1)
            {
                SetPhysicsActive(driver, true);
                driver.physics_cooldown = 2.0f;
                ++activations_this_frame;
            }

            if (m_follow_roads)
            {
                driver.road_elapsed += delta_time;
                const Vector3 center = driver.entity->GetPosition();
                const float cam_dist = (center - viewer.eye).Length() / viewer.zoom;
                const float cam_dist_sq = cam_dist * cam_dist;
                // Batch pose updates on distant, offscreen spline cars. Moving one chassis
                // also updates every mesh in its hierarchy.
                if (!driver.physics_active && camera && driver.road_elapsed < 0.14f)
                {
                    if (cam_dist_sq > 60.0f * 60.0f)
                    {
                        const uint64_t interval = cam_dist_sq > 200.0f * 200.0f ? 8ull : 4ull;
                        const Vector3 extent(10.0f);
                        if ((World::GetWorkCounterTick() + driver.entity->GetObjectId()) % interval != 0 &&
                            !camera->IsInViewFrustum(BoundingBox(center - extent, center + extent)))
                            continue;
                    }
                }
                UpdateRoadDriver(driver, driver.physics_active ? delta_time : driver.road_elapsed, road_users, cam_dist_sq);
                driver.road_elapsed = 0.0f;
                continue;
            }

            if (!driver.physics_active)
            {
                UpdateSplineDriver(driver, delta_time);
                continue;
            }

            UpdateTelemetry(driver, delta_time);
            driver.decision_time += delta_time;
            if (driver.decision_time >= decision_interval)
            {
                const float elapsed = driver.decision_time;
                driver.decision_time = 0.0f;
                PlanDriver(driver, elapsed);
            }
            ControlDriver(driver, delta_time);
            if (driver.diagnostic_time > 0.0f)
            {
                driver.diagnostic_time = std::max(driver.diagnostic_time - delta_time, 0.0f);
                driver.diagnostic_interval += delta_time;
                if (driver.diagnostic_interval >= 0.25f)
                {
                    driver.diagnostic_interval = 0.0f;
                    SP_LOG_INFO("traffic_ai %s speed=%.2f spline=%.2f target=%.2f clearance=%.2f traversable=%d blocked=%d throttle=%.2f brake=%.2f plan_steer=%.2f command_steer=%.2f applied_steer=%.2f grip=%.2f load=%.2f grounded=%.2f recovery=%u gear=%d", driver.entity->GetObjectName().c_str(), driver.telemetry.speed, driver.spline_speed, driver.plan.target_speed, driver.plan.clearance, driver.plan.traversable ? 1 : 0, driver.plan.blocked ? 1 : 0, driver.throttle, driver.brake, driver.plan.steering, driver.steering, CarPhysics::Get(*driver.physics).GetVehicleSteering(), driver.telemetry.grip, driver.telemetry.load_factor, driver.telemetry.grounded_ratio, static_cast<uint32_t>(driver.recovery), CarPhysics::Get(*driver.physics).GetCurrentGear());
                }
            }
        }
    }

    void Traffic::BeginSpawn()
    {
        m_random_state = 0x6d2b79f5;
        m_next_spawn_index = 0;
        m_spawning = true;
        m_drivers.reserve(GetBodyCount());

        string car_file = m_car_file;
        m_car_fit.clear();
        pugi::xml_document prefab;
        if (!m_car_prefab.empty() && prefab.load_file(m_car_prefab.c_str()))
        {
            pugi::xml_node root    = prefab.child("Prefab");
            pugi::xml_node factory = root.child("prefab");
            if (string(factory.attribute("type").as_string()) == "car" && factory.attribute("file"))
            {
                car_file = factory.attribute("file").as_string();

                // overrides on the car's own parts ("vehicle/<part>") carry the fit, the rig attached elsewhere is left out
                const string vehicle = "vehicle/";
                for (pugi::xml_node override_node = root.child("prefab_override"); override_node; override_node = override_node.next_sibling("prefab_override"))
                {
                    const string path = override_node.attribute("path").as_string();
                    if (path.rfind(vehicle, 0) != 0 || !override_node.attribute("position"))
                    {
                        continue;
                    }

                    PartFit fit;
                    fit.path = path.substr(vehicle.size());
                    stringstream(override_node.attribute("position").as_string()) >> fit.position.x >> fit.position.y >> fit.position.z;
                    stringstream(override_node.attribute("rotation").as_string("0 0 0 1")) >> fit.rotation.x >> fit.rotation.y >> fit.rotation.z >> fit.rotation.w;
                    stringstream(override_node.attribute("scale").as_string("1 1 1")) >> fit.scale.x >> fit.scale.y >> fit.scale.z;
                    m_car_fit.push_back(fit);
                }
            }
            else
            {
                SP_LOG_ERROR("Traffic: %s is not a car prefab, spawning the car file %s", m_car_prefab.c_str(), m_car_file.c_str());
            }
        }

        m_car_path = car_file;
        if (!car_file.empty() && !World::GetFilePath().empty())
        {
            const string relative_path = FileSystem::GetDirectoryFromFilePath(World::GetFilePath()) + car_file;
            if (FileSystem::Exists(relative_path))
            {
                m_car_path = relative_path;
            }
        }

        if (m_car_count == 0)
        {
            return;
        }

        // Keep preloaded resources across Play/Stop, including a fresh fleet's
        // paints when the script changes them without changing its car files.
        if (m_preload_state && !m_preload_state->cancelled.load(std::memory_order_acquire))
        {
            if (m_preload_state->car_path == m_car_path)
            {
                if (!m_car_path.empty()) return;
                const auto& fleet = world_systems::GetConfig().traffic_fleet;
                const auto& loaded = m_preload_state->fleet;
                if (equal(fleet.begin(), fleet.end(), loaded.begin(), loaded.end(), [](const auto& a, const auto& b) {
                    return a.file == b.file && a.red == b.red && a.green == b.green && a.blue == b.blue &&
                        a.metallic == b.metallic && a.indicators == b.indicators;
                })) return;
            }
            m_preload_state->cancelled.store(true, memory_order_release);
        }

        m_preload_state = std::make_shared<PreloadState>();
        const std::shared_ptr<PreloadState> state = m_preload_state;
        const string car_path = m_car_path;
        state->car_path = car_path;
        if (car_path.empty())
        {
            // Keep the exact order and paints that correspond to the meshes being preloaded.
            state->fleet = world_systems::GetConfig().traffic_fleet;
            if (state->fleet.empty())
            {
                SP_LOG_WARNING("Traffic needs a car file, a prefab or a fleet configured by the world script");
                m_preload_state.reset();
                return;
            }
        }
        ThreadPool::AddTask([state, car_path]()
        {
            World::EntityBatch entity_batch;
            auto preload = [&](const string& path)
            {
                if (state->cancelled.load(std::memory_order_acquire))
                    return false;

                const car::car_definition* definition = car::load_car_file(path);
                if (!definition)
                    return false;

                car::load_car_directory(FileSystem::GetDirectoryFromFilePath(path));
                const uint32_t flags = Mesh::GetDefaultFlags() & ~static_cast<uint32_t>(MeshFlags::PostProcessOptimize);
                auto load = [flags](const string& model)
                {
                    const shared_ptr<Mesh> mesh = model.empty() ? nullptr : ResourceCache::Load<Mesh>(model, flags);
                    Car::HideModelTemplate(mesh.get());
                    return model.empty() || mesh;
                };
                return load(definition->body_model) && load(definition->wheel_model);
            };

            bool succeeded = true;
            if (car_path.empty())
            {
                unordered_set<string> loaded;
                for (const auto& vehicle : state->fleet)
                    if (loaded.insert(vehicle.file).second)
                        succeeded &= preload(vehicle.file);
            }
            else
            {
                succeeded = preload(car_path);
            }

            entity_batch.Commit();
            state->succeeded.store(succeeded, std::memory_order_release);
            state->completed.store(true, std::memory_order_release);
        });
    }

    void Traffic::SpawnNext()
    {
        if (m_next_spawn_index >= GetBodyCount() || !m_preload_state || !m_preload_state->completed.load(std::memory_order_acquire))
        {
            return;
        }

        if (!m_preload_state->succeeded.load(std::memory_order_acquire))
        {
            SP_LOG_ERROR("Traffic failed to preload %s", m_car_path.empty() ? "the world fleet" : m_car_path.c_str());
            m_preload_state.reset();
            return;
        }

        if (SpawnCar(m_next_spawn_index)) m_next_spawn_index++;
    }

    bool Traffic::SpawnCar(uint32_t index)
    {
        SP_PROFILE_CPU();
        Vector3 position;
        Quaternion rotation;
        Driver driver;
        size_t vehicle = road_traffic::invalid;
        if (m_follow_roads)
        {
            // a body for whoever is nearest without one
            for (const auto& [range, id] : FindVehicles())
            {
                if (HasRoom(id))
                {
                    vehicle = id;
                    break;
                }
            }
            if (vehicle == road_traffic::invalid)
            {
                return false;
            }
            position = m_population->Get(vehicle).position;
            rotation = Quaternion::FromLookRotation(m_population->Get(vehicle).forward);
        }
        else if (!FindSpawnPosition(index, position, rotation))
        {
            SP_LOG_WARNING("Traffic could not find a safe spawn for car %u", index);
            return false;
        }

        Car::Config config;
        config.position = position;
        config.car_file = m_car_path;
        config.drivable = true;
        config.vehicle_sim_mode = VehicleSimMode::Cheap;
        const auto& fleet = m_preload_state->fleet;
        if (!fleet.empty())
        {
            const auto& vehicle = fleet[index % fleet.size()];
            config.car_file = vehicle.file;
            config.paint_color = Color(vehicle.red, vehicle.green, vehicle.blue, 1.0f);
            config.paint_preset = vehicle.metallic ? MaterialPaintPreset::Metallic : MaterialPaintPreset::GlossSolid;
        }

        // no edit of the world, the street tools would go over the whole island again for every car
        const World::RuntimeScope runtime;
        Car* car = Car::Create(config);
        if (!car)
        {
            return false;
        }

        Entity* entity = car->GetRootEntity();
        Physics* physics = entity ? entity->GetComponent<Physics>() : nullptr;
        if (!entity || !physics)
        {
            car->Destroy();
            return false;
        }

        for (const PartFit& fit : m_car_fit)
        {
            Entity* part = entity->GetDescendantByPath(fit.path);
            if (part && part->IsPrefabTransformOverrideEnabled())
            {
                part->SetPositionLocal(fit.position);
                part->SetRotationLocal(fit.rotation);
                part->SetScaleLocal(fit.scale);
            }
        }

        entity->SetObjectName("traffic_car_" + to_string(index + 1));
        entity->SetTransient(true);
        vector<Entity*> parts;
        entity->GetDescendants(&parts);
        for (Entity* part : parts)
        {
            part->SetTransient(true);
        }
        if (m_follow_roads) position.y += car->GetRootHeight();
        entity->SetPosition(position);
        entity->SetRotation(rotation);
        physics->SetBodyTransform(position, rotation);
        CarPhysics::Get(*physics).SetVehicleSimulationFrequency(m_simulation_frequency);
        CarPhysics::Get(*physics).SetManualTransmission(false);
        if (m_follow_roads)
        {
            CarPhysics::Get(*physics).SetVehicleBrakeReverseEnabled(false);
            CarPhysics::Get(*physics).SetVehicleFullSteeringLock(true);
        }
        car->SetExternallyControlled(true);

        driver.car = car;
        driver.entity = entity;
        driver.physics = physics;
        driver.collision_group = CarPhysics::Get(*physics).GetVehicleCollisionGroup();
        driver.cruise_speed = 15.0f + static_cast<float>((index * 17) % 9) * 1.25f;
        driver.caution = 0.85f + static_cast<float>((index * 13) % 7) * 0.05f;
        driver.persistence = 0.7f + static_cast<float>((index * 11) % 8) * 0.08f;
        driver.exploration = 0.8f + static_cast<float>((index * 19) % 9) * 0.08f;
        driver.decision_time = decision_interval * static_cast<float>(index % 20) / 20.0f;
        driver.last_position = position;
        driver.spline_speed = driver.cruise_speed;
        if (m_follow_roads && !fleet.empty())
        {
            driver.indicator = road_traffic::AttachIndicators(car->GetBodyEntity(), fleet[index % fleet.size()]);
        }
        InitializeLimits(driver);
        physics->SetLinearVelocity(horizontal(entity->GetForward()) * std::min(driver.cruise_speed, 10.0f));
        m_drivers.push_back(std::move(driver));
        if (m_follow_roads)
        {
            Embody(m_drivers.back(), vehicle);
        }
        return true;
    }

    const road_traffic::Path* Traffic::GetRoadPath(const Car* car, float& progress) const
    {
        for (const Driver& driver : m_drivers)
        {
            if (driver.car == car && driver.road_path.points.size() > 1)
            {
                progress = driver.road_progress;
                return &driver.road_path;
            }
        }
        return nullptr;
    }

    void Traffic::BuildRoadNetwork()
    {
        using namespace road_traffic;
        m_road_network = GetVehicleNetwork();
        const auto& rules = world_systems::GetConfig().traffic_rules;
        vector<JunctionDeck> decks;
        if (!rules.directory.empty())
        {
            unordered_set<uint64_t> visited;
            for (const auto& edge : m_road_network->edges)
            {
                if (!visited.insert(edge.road).second) continue;
                Entity* road = World::GetEntityById(edge.road);
                Spline* spline = road ? road->GetComponent<Spline>() : nullptr;
                if (!spline) continue;
                const Matrix& transform = road->GetMatrix();
                for (const auto& patch : spline->GetJunctionPatches())
                {
                    auto& deck = decks.emplace_back();
                    deck.center = transform * patch.center;
                    deck.boundary.reserve(patch.boundary.size());
                    for (const auto& point : patch.boundary)
                    {
                        deck.boundary.push_back(transform * point);
                        deck.radius = std::max(deck.radius, (deck.boundary.back() - deck.center).Length());
                    }
                }
            }
        }
        m_plan.Build(*m_road_network, rules, decks);
        SP_ASSERT(m_drivers.empty()); // they hold vehicles of the old roads
        if (!m_population) m_population = make_unique<Population>();
        m_population->Build(m_road_network, m_plan, rules, m_car_count);
        if (m_furniture)
        {
            m_furniture->Clear();
            m_furniture.reset();
        }
        if (!rules.directory.empty())
        {
            m_furniture = make_unique<Furniture>();
            Terrain* terrain = Terrain::FindActive();
            uint32_t counts[7]{};
            unordered_set<size_t> signal_junctions;
            auto on_road = [&](const Vector3& point)
            {
                for (const auto& edge : m_road_network->edges)
                {
                    const auto& points = edge.lane.points;
                    const float reach = edge.lane.Length() + edge.width;
                    if (points.empty() || (points.front() - point).LengthSquared() > reach * reach) continue;
                    for (size_t k = 1; k < points.size(); ++k)
                    {
                        Vector3 span = points[k] - points[k - 1], delta = point - points[k - 1];
                        if (fabsf(delta.y) > 4.0f) continue;
                        span.y = delta.y = 0.0f;
                        const float t = clamp(delta.Dot(span) / max(span.LengthSquared(), 0.00001f), 0.0f, 1.0f);
                        // half a lane either side, the opposite lane is an edge of its own
                        const float clearance = edge.width * 0.5f - road_cross_section::TrafficOffset(edge.width) + 0.6f;
                        if ((delta - span * t).LengthSquared() < clearance * clearance) return true;
                    }
                }
                return false;
            };
            for (size_t i = 0; i < m_plan.lanes.size(); ++i)
            {
                const auto& lane = m_plan.lanes[i];
                if (lane.control == Control::Left || lane.control == Control::Right)
                {
                    // Two roads that join at a sharp angle are a bend, a driver has no direction to choose. A chevron
                    // board stands straight ahead on the outside. Along a single road the road's own markers do this.
                    const auto& edge = m_road_network->edges[i];
                    const auto& next = m_road_network->edges[lane.exits.front()];
                    if (next.road == edge.road) continue;
                    const Vector3 forward = Flat(edge.lane.Sample(edge.lane.Length()).tangent);
                    const float across = fabsf(forward.Cross(Flat(next.lane.Sample(0).tangent)).y);
                    Entity* road = World::GetEntityById(next.road);
                    const Spline* spline = road ? road->GetComponent<Spline>() : nullptr;
                    const float walk = spline && spline->GetSidewalkEnabled() ? spline->GetSidewalkWidth() : 0.0f;
                    Vector3 board = m_road_network->nodes[edge.to].position + forward * ((next.width * 0.5f + walk + 1.5f) / max(across, 0.6f));
                    float ground = board.y;
                    if (terrain && terrain->SampleHeight(board.x, board.z, ground))
                    {
                        if (ground - board.y > 1.0f) continue;
                        board.y = max(board.y, ground);
                    }
                    if (street_fit::fronts.Near(board) || on_road(board)) continue;
                    m_furniture->Add(board, OffSquare(forward, lane.control == Control::Right ? 1.0f : -1.0f), static_cast<size_t>(lane.control), invalid);
                    ++counts[static_cast<size_t>(lane.control)];
                    continue;
                }
                if (!lane.place || lane.control == Control::None || lane.control == Control::Priority) continue;
                Vector3 pole = lane.pole;
                float ground = pole.y;
                if (terrain && terrain->SampleHeight(pole.x, pole.z, ground) && fabsf(ground - pole.y) < 1.5f)
                    pole.y = ground;
                const size_t model = static_cast<size_t>(lane.control);
                if (lane.group != invalid) signal_junctions.insert(lane.junction);
                m_furniture->Add(pole, lane.group == invalid ? OffSquare(lane.forward) : lane.forward, model, lane.group);
                if (lane.junction != invalid)
                    m_furniture->AddLine(m_road_network->edges[i], lane);
                ++counts[model];
            }
            // Drivers on the open road are warned of traffic lights 150 m ahead, Vienna Convention annex 1.
            // A shorter approach has no room for the sign and no speed to need it.
            for (size_t i = 0; i < m_plan.lanes.size(); ++i)
            {
                const auto& lane = m_plan.lanes[i];
                const auto& edge = m_road_network->edges[i];
                const float at = edge.lane.Length() - lane.setback - 150.0f;
                if (!lane.place || lane.group == invalid || at < 20.0f) continue;
                const auto pose = edge.lane.Sample(at);
                const Vector3 forward = Flat(pose.tangent);
                // far enough out to stand behind a guardrail
                Vector3 pole = pose.position + Vector3(forward.z, 0, -forward.x) * (edge.width * 0.5f + 1.8f - road_cross_section::TrafficOffset(edge.width));
                if (street_fit::fronts.Near(pole)) continue;
                float ground = pole.y;
                if (terrain && terrain->SampleHeight(pole.x, pole.z, ground) && fabsf(ground - pole.y) < 1.5f)
                    pole.y = max(pole.y, ground);
                m_furniture->Add(pole, OffSquare(forward), Furniture::signals_ahead, invalid);
            }
            m_furniture->Publish(rules.directory);
            m_signals.fill(Control::None);
            m_signal_time = 0;
            UpdateSignals(0);
            SP_LOG_INFO("Traffic controls: %u signalized junctions, %u heads, %u stops, %u yields, %u left, %u right",
                static_cast<uint32_t>(signal_junctions.size()), counts[0], counts[3], counts[4], counts[5], counts[6]);
        }
        m_road_network_revision = Spline::GetRoadNetworkRevision();
    }

    void Traffic::UpdateSignals(float delta_time)
    {
        if (!m_furniture) return;
        m_signal_time += delta_time;
        for (size_t group = 0; group < m_signals.size(); ++group)
        {
            const auto color = road_traffic::Signal(world_systems::GetConfig().traffic_rules, group, m_signal_time);
            if (m_signals[group] != color)
            {
                m_signals[group] = color;
                m_furniture->SetSignal(group, static_cast<size_t>(color));
            }
        }
    }

    void Traffic::UpdateVehicles(float delta_time, bool paused)
    {
        if (!m_population || m_population->IsEmpty() || World::IsLoadingFromFile()) return;
        SP_PROFILE_CPU();
        const float daylight = World::GetDaylightIlluminance();
        if (!paused)
        {
            m_dark     = daylight < (m_dark ? 2500.0f : 1500.0f);
            m_darkness = std::clamp(m_darkness + (m_dark ? delta_time : -delta_time) / 12.0f, 0.0f, 1.0f);
        }

        Vector3 focus, velocity;
        GetPlayerState(focus, velocity);
        const Viewer viewer(focus);
        auto watch = [&](const Vector3& center, float radius)
        {
            // by day the ones without a body can't be seen
            return viewer.Distance(center, radius) < aware_distance || (m_darkness > 0.0f && viewer.Sees(center, radius));
        };
        if (paused)
        {
            m_population->Look(watch);
            return;
        }
        m_population->Tick(delta_time, m_signal_time, world_systems::GetConfig().traffic_rules, watch);
    }

    void Traffic::UpdateLights()
    {
        if (!m_population || m_population->IsEmpty() || World::IsLoadingFromFile()) return;
        for (Driver& driver : m_drivers)
        {
            const bool on = driver.vehicle != road_traffic::invalid && m_population->IsLit(driver.vehicle, m_darkness);
            if (driver.car && on != driver.headlights)
            {
                driver.headlights = on;
                driver.car->SetHeadlights(on ? CarHeadlights::Low : CarHeadlights::Off);
            }
        }

        static vector<Renderer::DistantCar> lights;
        const bool had_lights = !lights.empty();
        lights.clear();
        if (m_darkness > 0.0f)
        {
            m_population->Draw(lights, m_darkness);
            for (const Driver& driver : m_drivers)
            {
                if (driver.entity && driver.headlights)
                {
                    lights.push_back({driver.entity->GetPosition(), 1.0f, driver.entity->GetForward(), m_population->Get(driver.vehicle).seed * 0.999f + (driver.brake > 0.05f ? 1.0f : 0.0f)});
                }
            }
        }
        if (had_lights || !lights.empty()) Renderer::SetDistantCars(lights);
    }

    // Everyone near enough to need a body, the nearest first. A light that can be seen always gets its car, only a dark one
    // that would pop up right in front of a player waits until nobody looks.
    const vector<pair<float, size_t>>& Traffic::FindVehicles() const
    {
        static vector<pair<float, size_t>> found;
        found.clear();
        Vector3 focus, velocity;
        if (!m_population || !GetPlayerState(focus, velocity)) return found;
        const Viewer viewer(focus);
        const bool shy = Engine::IsPlayingUnpaused() && m_arrival <= 0.0f;
        m_population->Around([&](const Vector3& center, float radius) { return viewer.Distance(center, radius) < embody_distance; },
            [&](size_t id, const road_traffic::Population::Vehicle& vehicle)
        {
            const float range = viewer.Distance(vehicle.position);
            if (shy && range < pop_distance && !m_population->IsLit(id, m_darkness) && viewer.Sees(vehicle.position, 4.0f)) return;
            found.emplace_back(viewer.Priority(vehicle.position), id);
        });
        std::sort(found.begin(), found.end());
        return found;
    }

    uint32_t Traffic::GetBodyCount() const
    {
        const int bodies = m_follow_roads ? world_systems::GetConfig().traffic_rules.bodies : 0;
        return bodies > 0 ? static_cast<uint32_t>(bodies) : m_car_count;
    }

    // whether a body fits where the car is
    bool Traffic::HasRoom(size_t vehicle) const
    {
        const Vector3 position = m_population->Get(vehicle).position;
        const Vector3 forward = m_population->Get(vehicle).forward;
        const vector<Car*> cars = Car::GetAll();
        return std::none_of(cars.begin(), cars.end(), [&](const Car* car)
        {
            const Entity* root = car ? car->GetRootEntity() : nullptr;
            if (!root || !root->GetActive()) return false;
            const Vector3 delta = root->GetPosition() - position;
            if (delta.LengthSquared() >= 12.0f * 12.0f) return false;
            // traffic queues bumper to bumper and passes in the other lane, anyone else gets more room
            const bool traffic = std::any_of(m_drivers.begin(), m_drivers.end(), [&](const Driver& driver) { return driver.car == car; });
            const float along = fabsf(delta.Dot(forward));
            return !traffic || (along < 5.5f && planar(delta - forward * delta.Dot(forward)).Length() < 2.0f);
        });
    }

    // The car drives on exactly where it was, at the same speed and to the same place, now with a body.
    void Traffic::Embody(Driver& driver, size_t vehicle)
    {
        const road_traffic::Population::Vehicle source = m_population->Get(vehicle);
        SetPhysicsActive(driver, false);
        driver.vehicle = vehicle;
        driver.road_edge = source.edge;
        driver.road_path = m_plan.Lane(*m_road_network, source.edge);
        driver.road_progress = std::min(source.progress, driver.road_path.Length());
        driver.legs.assign(1, {source.edge, 0.0f});
        driver.crossings.clear();
        driver.past_line = source.committed;
        driver.approach_width = m_road_network->edges[source.edge].width;

        // its habits stay the same in every body
        const uint32_t traits = static_cast<uint32_t>(source.seed * 16777216.0f) * 2654435761u;
        driver.caution = 0.86f + ((traits >> 8) & 255) * (0.30f / 255);
        driver.lane_bias = ((traits >> 16) & 255) * (0.30f / 255) - 0.15f;
        driver.cruise_speed = (13.0f + (traits >> 24) * (1.6f / 255)) / driver.caution;
        driver.spline_speed = std::min(source.speed, driver.cruise_speed);
        driver.brake = 0.0f;
        driver.road_offset = 0.0f;
        driver.road_shift = 0.0f;
        driver.road_acceleration = 0.0f;
        driver.passing = {};
        driver.reaction = 0.0f;
        driver.corner_station = -100.0f;
        driver.blink_direction = 0;
        if (driver.indicator) road_traffic::FlashIndicators(driver.indicator, 0, false);
        driver.stalled_time = 0.0f;
        driver.physics_cooldown = 0.0f;
        driver.transition_time = 2.0f;
        driver.road_elapsed = 0.0f;
        m_population->Claim(vehicle, static_cast<size_t>(&driver - m_drivers.data()));

        // in the middle of a junction, the way across is part of the path once the route is known
        const float lane = driver.road_path.Length();
        if (source.progress > lane)
        {
            PrepareRoute(driver, 0.0f);
            if (driver.legs.size() > 1)
            {
                const float begin    = driver.legs[0].begin + lane;
                const float across   = std::clamp((source.progress - lane) / source.link, 0.0f, 0.98f);
                driver.road_progress = begin + (driver.legs[1].begin - begin) * across;
            }
        }

        const auto pose = road_pose(driver.road_path, driver.road_progress, driver.limits.wheelbase);
        const Vector3 position = pose.position + Vector3::Up * driver.limits.ride_height;
        const Quaternion rotation = Quaternion::FromLookRotation(pose.tangent);
        driver.last_position = position;
        driver.entity->SetActive(true);
        driver.entity->SetPositionAndRotation(position, rotation);
        driver.physics->SetBodyTransform(position, rotation);
    }

    // Nobody is near any more, the car goes on without its body, which waits for the next one.
    void Traffic::Disembody(Driver& driver)
    {
        if (driver.vehicle == road_traffic::invalid) return;
        if (m_population && driver.vehicle < m_population->GetCount()) m_population->Release(driver.vehicle);
        driver.vehicle = road_traffic::invalid;
        driver.released = Timer::GetTimeSec();
        driver.crossings.clear();
        if (!driver.entity) return;
        SetPhysicsActive(driver, false);
        driver.entity->SetActive(false);
    }

    void Traffic::UpdateBodies(float delta_time)
    {
        m_body_timer += delta_time;
        Vector3 focus, velocity;
        if (!m_population || m_body_timer < 0.1f || !GetPlayerState(focus, velocity)) return;
        const Viewer viewer(focus);

        // whoever flies in or was just put somewhere finds the street as it is, there was nobody to see it empty
        const bool moved = (viewer.eye - m_last_eye).Length() > 60.0f * m_body_timer;
        m_arrival        = moved ? 2.0f : std::max(m_arrival - m_body_timer, 0.0f);
        m_last_eye       = viewer.eye;
        m_body_timer     = 0.0f;

        auto range  = [&](const Driver& driver) { return viewer.Distance(driver.entity->GetPosition()); };
        auto unseen = [&](const Driver& driver) { return !viewer.Sees(driver.entity->GetPosition(), 4.0f); };
        for (Driver& driver : m_drivers)
        {
            if (driver.vehicle == road_traffic::invalid || !driver.entity) continue;
            // in the dark its lights stay, by day it has to be out of sight or a speck
            const float distance = range(driver);
            if (road_race::Reserves(driver.entity->GetPosition()) ||
                (distance > disembody_distance && (m_darkness >= 1.0f || distance > 1200.0f || unseen(driver))))
            {
                Disembody(driver);
            }
        }

        // The pool grows in SpawnNext, once it is complete its bodies go around.
        if (m_next_spawn_index < GetBodyCount()) return;
        int handed = 0;
        for (const auto& [distance, vehicle] : FindVehicles())
        {
            if (handed == 8) break;
            if (!HasRoom(vehicle)) continue;

            // the body it had before, or the one that has been free for the longest so that the others keep theirs
            Driver* body = nullptr;
            const size_t before = m_population->Get(vehicle).body;
            const bool same = before < m_drivers.size() && m_drivers[before].entity && m_drivers[before].vehicle == road_traffic::invalid;
            if (same)
            {
                body = &m_drivers[before];
            }
            Driver* farthest = nullptr;
            float reach = distance + 80.0f;
            for (Driver& driver : m_drivers)
            {
                if (body == &driver || !driver.entity || !driver.physics) continue;
                if (driver.vehicle == road_traffic::invalid)
                {
                    if (!body || (!same && driver.released < body->released)) body = &driver;
                }
                else if (const float other = viewer.Priority(driver.entity->GetPosition()); other > reach && (other > 300.0f || unseen(driver)))
                {
                    reach = other;
                    farthest = &driver;
                }
            }
            if (!body && farthest)
            {
                Disembody(*farthest);
                body = farthest;
            }
            if (!body) break;
            Embody(*body, vehicle);
            handed++;
        }
    }

    void Traffic::PrepareRoute(Driver& driver, float delta_time)
    {
        if (driver.road_edge >= m_road_network->edges.size() || driver.road_path.points.size() < 2) return;
        auto& path = driver.road_path;
        if (driver.physics_active)
        {
            // Lane following only uses planar speed. The free-driving planner also
            // reads wheel loads, slip, torque and acceleration from UpdateTelemetry.
            const Vector3 velocity = driver.physics->GetLinearVelocity();
            driver.spline_speed = velocity.IsFinite() ? planar(velocity).Length() : 0.0f;
            driver.previous_speed = driver.spline_speed;
            driver.road_progress = path.Project(driver.entity->GetPosition(), std::max(0.0f, driver.road_progress - 4.0f),
                std::min(path.Length(), driver.road_progress + std::max(driver.spline_speed * delta_time * 3.0f, 12.0f)), true);
        }
        std::erase_if(driver.crossings, [&](const auto& turn) { return driver.road_progress > turn.clear; });
        // Include enough of the next trip for a full stop, even when several
        // short blocks fit inside the braking distance.
        if (path.Length() - driver.road_progress < 95.0f)
        {
            const float before = driver.road_progress;
            path.DiscardBehind(driver.road_progress);
            for (auto& leg : driver.legs) leg.begin -= before - driver.road_progress;
            driver.corner_station -= before - driver.road_progress;
            for (auto& turn : driver.crossings)
            {
                turn.stop -= before - driver.road_progress;
                turn.clear -= before - driver.road_progress;
            }
            for (int i = 0; i < 16 && path.Length() - driver.road_progress < 95.0f; ++i)
            {
                // the first turn is already decided, the ones after it follow from where the car is going
                const size_t decided = m_population->Get(driver.vehicle).next;
                const size_t next = driver.legs.size() == 1 && decided != road_traffic::invalid ? decided : m_population->Continue(driver.vehicle, driver.road_edge);
                const auto& incoming = m_road_network->edges[driver.road_edge];
                const auto& plan = m_plan.lanes[driver.road_edge];
                driver.approach_width = path.Length() - driver.road_progress > incoming.lane.Length()
                    ? std::min(driver.approach_width, incoming.width) : incoming.width;
                const float stop = path.Length() - plan.LineSetback() - driver.limits.half_length - 0.6f;
                const bool past_line = std::exchange(driver.past_line, false);
                m_road_network->AppendJunction(path, driver.road_edge, next, true);
                if (plan.junction != road_traffic::invalid || plan.control == road_traffic::Control::Right ||
                    plan.control == road_traffic::Control::Left)
                {
                    const auto& outgoing = m_road_network->edges[next];
                    const auto& departure = m_plan.lanes[outgoing.reverse];
                    const float clear = path.Length() + departure.setback + driver.limits.half_length;
                    auto& turn = driver.crossings.emplace_back(driver.road_edge, next, stop, clear);
                    turn.committed = past_line;
                    const float bend = incoming.lane.Sample(incoming.lane.Length()).tangent.Cross(outgoing.lane.Sample(0).tangent).y;
                    turn.direction = plan.control == road_traffic::Control::Left ? -1 :
                        plan.control == road_traffic::Control::Right ? 1 : bend < -0.48f ? -1 : bend > 0.48f ? 1 : 0;
                }
                driver.legs.push_back({next, path.Length()});
                for (const auto& point : m_plan.Lane(*m_road_network, next).points) path.Add(point);
                driver.road_edge = next;
            }
        }
        while (driver.legs.size() > 1 && driver.legs[1].begin <= driver.road_progress)
        {
            driver.legs.erase(driver.legs.begin());
        }

        // The others have to know where it is, and it drives on from there once nobody is near.
        const auto& leg = driver.legs.front();
        const float along = driver.road_progress - leg.begin, length = m_plan.Lane(*m_road_network, leg.edge).Length();
        const bool turning = driver.legs.size() > 1;
        m_population->Place(driver.vehicle, leg.edge, along, turning ? driver.legs[1].edge : road_traffic::invalid,
            turning ? (along - length) / std::max(driver.legs[1].begin - leg.begin - length, 0.1f) : 0.0f, driver.spline_speed);
        // Fail closed at an isolated or unusable endpoint. Never wrap a car
        // to the start or feed a zero-length lookahead into steering.
        driver.stop_distance = std::max(0.0f, path.Length() - driver.road_progress - 3.0f);
    }

    void Traffic::ControlJunctions(float delta_time, const vector<RoadUser>& road_users)
    {
        using namespace road_traffic;
        const auto& rules = world_systems::GetConfig().traffic_rules;
        const auto& edges = m_road_network->edges;
        struct Request
        {
            Driver* driver;
            Crossing* turn;
            size_t junction;
            float distance;
            float arrival;
            int priority;
        };
        static vector<Request> requests;
        requests.clear();
        requests.reserve(m_drivers.size());
        for (Driver& driver : m_drivers)
        {
            if (!driver.entity) continue;
            bool requested = false;
            for (Crossing& turn : driver.crossings)
            {
                const auto& arm = m_plan.lanes[turn.incoming];
                if (arm.junction == invalid) continue; // signed elbow, no competing approaches
                const float distance = turn.stop - driver.road_progress;
                const float speed = driver.spline_speed;
                if (turn.committed)
                {
                    // Keep occupying this junction until the tail has cleared,
                    // even on red or while approaching another nearby stop.
                    requests.push_back({&driver, &turn, arm.junction, distance, 0, -1});
                    continue;
                }
                const auto control = arm.group == invalid ? arm.control : m_signals[arm.group];
                if (turn.MustStop(control, distance, speed, delta_time, rules.stop_hold))
                {
                    driver.stop_distance = std::min(driver.stop_distance, distance);
                    break;
                }
                // Request only the next junction but keep looking for stops
                // within braking distance on the next block.
                if (requested) continue;
                requested = true;
                const float arrival = distance / std::max(speed, 2.0f);
                if (arrival < 4.5f)
                {
                    // Opposing left turns give way to through movements.
                    const bool left = turn.direction < 0;
                    const bool minor = control == Control::Yield || control == Control::Stop;
                    requests.push_back({&driver, &turn, arm.junction, distance, arrival, (minor ? 2 : 0) + (left ? 1 : 0)});
                }
            }
        }

        // Stable tie breaking avoids two courteous drivers repeatedly
        // surrendering to each other. Only arbitrate the local fleet.
        std::sort(requests.begin(), requests.end(), [](const Request& a, const Request& b)
        {
            return tie(a.junction, a.priority, a.arrival, a.driver) < tie(b.junction, b.priority, b.arrival, b.driver);
        });
        for (auto it = requests.begin(); it != requests.end(); ++it)
        {
            Driver& driver = *it->driver;
            Crossing& turn = *it->turn;
            if (turn.committed) continue;
            bool wait = false;
            for (auto other = it; other != requests.begin();)
            {
                --other;
                if (other->junction != it->junction) break;
                const Crossing& prior = *other->turn;
                if (prior.incoming == turn.incoming) continue; // ordinary following
                if (edges[prior.incoming].reverse == turn.outgoing && edges[turn.incoming].reverse == prior.outgoing)
                    continue; // separated opposing lanes
                if (prior.committed || other->arrival < it->arrival + 2.8f)
                {
                    wait = true;
                    break;
                }
            }

            // Do not enter a blocked box. Check space for a whole car on
            // the receiving lane and account for unregulated player/racer
            // motion through the crossing at the expected time of arrival.
            const auto& lane = edges[turn.outgoing].lane;
            const auto exit = lane.Sample(4.0f);
            auto blocked = [&](const Vector3& position)
            {
                const Vector3 delta = position - exit.position;
                return fabsf(delta.y) < 3.0f && fabsf(delta.Dot(exit.tangent)) < 5.5f &&
                    fabsf(delta.Dot(Vector3::Up.Cross(exit.tangent))) < 2.2f;
            };
            for (const auto& user : road_users)
            {
                if (wait) break;
                if (user.owner == &driver) continue;
                if ((!user.owner || user.owner->spline_speed < 2.0f) && blocked(user.position))
                {
                    wait = true;
                    break;
                }
                if (user.owner) continue;
                const Vector3 center = m_road_network->nodes[it->junction].position;
                const float closest = std::clamp((center - user.position).Dot(user.velocity) /
                    std::max(0.01f, user.velocity.LengthSquared()), 0.0f, 3.0f);
                const float radius = std::max(edges[turn.incoming].width, edges[turn.outgoing].width) * 0.5f + 1.5f;
                if (closest + 1.0f > it->arrival && (user.position + user.velocity * closest - center).LengthSquared() < radius * radius)
                    wait = true;
            }
            if (wait)
                driver.stop_distance = std::min(driver.stop_distance, it->distance);
            else if (driver.reaction <= 0 && it->distance <= std::max(0.3f, driver.spline_speed * 0.25f))
                turn.committed = true;
        }
    }

    void Traffic::UpdateRoadDriver(Driver& driver, float delta_time, const vector<RoadUser>& road_users, float camera_distance_sq)
    {
        if (driver.road_path.points.size() < 2) return;
        const auto& path = driver.road_path;
        const auto current = road_pose(path, driver.road_progress, driver.limits.wheelbase);
        const float lookahead = std::clamp(3.0f + driver.spline_speed * 0.35f, 3.0f, 8.0f);
        auto target = path.Sample(driver.road_progress + lookahead);
        // An outer traffic lane can clip a rail end or fallen tree on
        // the island. Check the physical road before steering into it.
        // Keep the correction until the rear axle has passed the object.
        const auto& edge = m_road_network->edges[driver.road_edge];
        const float edge_length = m_plan.Lane(*m_road_network, driver.road_edge).Length();
        auto clearance = [&](float shift)
        {
            const Vector3 box(driver.limits.half_width + 0.35f, 0.3f, 0.1f);
            auto centre = [&](float d)
            {
                const auto pose = path.Sample(driver.road_progress + d);
                return pose.position + Vector3::Up.Cross(pose.tangent) * shift + Vector3::Up * 0.6f;
            };
            // A pass has already validated a long straight. Cover 63 m in
            // that lane with the same six sweeps used on a 33 m bend.
            const float stride = shift < -3.0f ? 11.0f : 6.0f;
            Vector3 from = centre(-3.0f);
            for (int i = 1; i <= 6; ++i)
            {
                const float d = stride * i - 3.0f;
                const Vector3 to = centre(d);
                PhysicsRaycastHit hit;
                if (PhysicsWorld::BoxCastStatic(from, to - from, box, (to - from).Length(), hit) && hit.normal.y < 0.65f)
                    return d - stride + hit.distance;
                from = to;
            }
            return 1000.0f;
        };
        driver.decision_time += delta_time;
        if (driver.physics_active && driver.decision_time >= 0.2f &&
            (driver.decision_time * driver.spline_speed >= 2.0f || driver.decision_time >= 0.85f))
        {
            driver.decision_time = 0.0f;
            const float width = path.Length() - driver.road_progress > edge_length
                ? std::min(driver.approach_width, edge.width) : edge.width;
            const float room = road_cross_section::TrafficOffset(width) - driver.limits.half_width - 0.4f;
            const float offset = -std::clamp(room, 0.0f, 1.8f);
            const float gap = clearance(0.0f);
            driver.passing.outer_clear = gap >= 35.0f;
            // A driver yielding at an angled junction can stop with its
            // nose in our safety margin. At walking speed use spare room
            // on our side, but never steer around a queue in our own lane.
            const bool waiting = std::any_of(road_users.begin(), road_users.end(), [&](const RoadUser& car)
            {
                if (car.owner) return false;
                const Vector3 delta = car.position - current.position;
                const Vector3 right = Vector3::Up.Cross(current.tangent);
                const float along = delta.Dot(current.tangent);
                const float side = delta.Dot(right);
                const float nose = fabsf(car.half_axis.Dot(right));
                return (driver.spline_speed < 2.0f || driver.road_offset < 0.0f) && car.velocity.LengthSquared() < 0.25f
                    && fabsf(delta.y) < 3.0f && along > -5.0f && along < 10.0f && nose > 0.4f
                    && side > 2.0f && side < 2.9f + nose && side - offset > 2.8f + nose;
            });
            const bool move_in = offset < 0.0f && (gap < 35.0f || waiting) && clearance(offset) > std::min(gap, 35.0f) + 6.0f;
            if (!move_in)
                driver.road_offset = 0.0f;
            else if (driver.road_offset < 0.0f)
                driver.road_offset = std::max(driver.road_offset, offset);
            else
            {
                // Leave a racer already passing on the inside room to finish.
                const bool alongside = std::any_of(road_users.begin(), road_users.end(), [&](const RoadUser& car)
                {
                    if (car.owner == &driver) return false;
                    const Vector3 delta = car.position - current.position;
                    const float side = delta.Dot(Vector3::Up.Cross(current.tangent));
                    const float gap = delta.Dot(current.tangent);
                    const float gain = car.velocity.Dot(current.tangent) - driver.spline_speed;
                    return fabsf(delta.y) < 3.0f && side < -1.0f && side > offset - 2.7f
                        && gap < 6.0f && gap + std::max(gain, 0.0f) > -6.0f;
                });
                if (!alongside)
                    driver.road_offset = offset;
            }
        }
        // The simplified chassis corrects lateral drift against the supplied
        // road position. Give it the same line as the steering controller.
        if (!driver.physics_active)
            driver.road_offset = 0.0f;
        driver.passing.Update(delta_time, driver, current, edge.width, edge_length, road_users, clearance);
        const float shift = driver.road_shift;
        const float drift = driver.passing.lateral_speed / std::max(5.0f, driver.spline_speed);
        const Vector3 right = Vector3::Up.Cross(current.tangent);
        const Vector3 lane = current.position + right * shift;
        if (driver.physics_active)
            CarPhysics::Get(*driver.physics).SetVehicleRoadSurface(lane, (current.tangent + right * drift).Normalized());
        target.position += Vector3::Up.Cross(target.tangent) * (shift + drift * lookahead);

        // The bend limit is a function of distance, not time. Stopped cars
        // reuse it indefinitely. Sample out to the full cruising braking range.
        if (fabsf(driver.road_progress - driver.corner_station) >= 1.5f)
        {
            driver.corner_station = driver.road_progress;
            driver.corner_limit_sq = driver.cruise_speed * driver.cruise_speed;
            size_t back = std::clamp(static_cast<size_t>(std::upper_bound(path.distances.begin(), path.distances.end(),
                driver.road_progress + 1.0f) - path.distances.begin()), size_t(1), path.points.size() - 1);
            size_t front = back;
            auto tangent = [&](float distance, size_t& end)
            {
                while (end + 1 < path.points.size() && path.distances[end] <= distance) ++end;
                const Vector3 step = path.points[end] - path.points[end - 1];
                return step / (path.distances[end] - path.distances[end - 1]);
            };
            const float lateral = 2.45f / driver.caution;
            for (float ahead = 3.0f; ahead <= 72.0f; ahead += 3.0f)
            {
                const float braking = 4.0f * std::max(ahead - 6.5f, 0.0f);
                if (braking >= driver.corner_limit_sq) break;
                const Vector3 a = tangent(driver.road_progress + ahead - 2.0f, back);
                const Vector3 b = tangent(driver.road_progress + ahead + 2.0f, front);
                const float bend_sq = planar(b - a).LengthSquared();
                if (bend_sq > 0.0001f)
                    driver.corner_limit_sq = std::min(driver.corner_limit_sq, 4.0f * lateral / sqrtf(bend_sq) + braking);
            }
        }
        float target_speed = std::min(sqrtf(driver.corner_limit_sq), driver.passing.speed_limit);
        // Project traffic on the actual route, including the planned turn.
        // Look far enough ahead to stop behind a queue at cruising speed.
        float stop_distance = driver.stop_distance;
        const float speed = driver.spline_speed;
        const float extent = 16.0f + speed * speed / 5.0f;
        const Vector3 position = driver.entity->GetPosition();
        const float radius_sq = (extent + 5.0f) * (extent + 5.0f);
        const float headway = 1.35f * driver.caution;
        const float buffer = 1.35f * driver.caution;
        auto avoid = [&](const RoadUser& other, const Vector3& obstacle)
        {
            if ((obstacle - position).LengthSquared() > radius_sq) return;
            const float d = path.Project(obstacle, driver.road_progress, std::min(path.Length(), driver.road_progress + extent));
            const float gap = d - driver.road_progress;
            if (gap < 0.5f) return;
            const auto contact = path.Sample(d);
            const Vector3 across = Vector3::Up.Cross(contact.tangent);
            const Vector3 separation = obstacle - contact.position - across * shift;
            // Include the angled tail of a merging car, but exclude the nose
            // of a car waiting at the stop line on an adjoining road.
            const float along = other.half_axis.Dot(contact.tangent);
            const float tail = !other.owner || along > 0.5f ? fabsf(other.half_axis.Dot(across)) : 0.0f;
            const float margin = other.owner ? 0.15f : 0.7f;
            const float clearance = driver.limits.half_width + other.width + margin + tail;
            if (fabsf(separation.y) >= 3.0f || planar(separation).LengthSquared() >= clearance * clearance) return;

            const float lead = std::max(0.0f, other.velocity.Dot(contact.tangent));
            const float room = gap - driver.limits.half_length - other.width - fabsf(along) - buffer;
            target_speed = std::min(target_speed, std::max(0.0f, lead + (room - lead * headway) * 0.5f));
            stop_distance = std::min(stop_distance, room + lead * lead / 5.0f);
        };
        for (const RoadUser& other : road_users)
        {
            if (other.owner == &driver) continue;
            avoid(other, other.position);
            if (other.owner) continue;
            // Check predicted cut-ins and crossing traffic without any casts.
            // A car moving away in a neighbouring lane costs no extra projection.
            const Vector3 delta = other.position - position;
            if (fabsf(delta.y) >= 3.0f) continue;
            const float side = delta.Dot(right);
            const float across = other.velocity.Dot(right);
            if (side * across >= 0.0f || fabsf(across) < 0.35f) continue;
            const float t = std::min(-side / across, 1.25f);
            const float arrival_gap = delta.Dot(current.tangent) + (other.velocity.Dot(current.tangent) - speed) * t;
            if (arrival_gap > -4.0f && arrival_gap < 10.0f + speed * headway)
                avoid(other, other.position + other.velocity * t);
        }

        // Start a queue in a wave after a light changes. Only delay departure
        // from rest, never the response to braking traffic.
        const bool held = stop_distance <= 0.25f && speed < 0.3f;
        if (held)
            driver.reaction = 0.22f + 1.25f * (driver.caution - 0.86f);
        else
            driver.reaction = std::max(0.0f, driver.reaction - delta_time);
        const bool stopped = held || (driver.reaction > 0 && speed < 0.3f);
        driver.road_acceleration = stopped ? 0.0f :
            road_acceleration(speed, target_speed, stop_distance, driver.road_acceleration, delta_time, driver.caution);
        driver.throttle = std::max(0.0f, driver.road_acceleration / CarPhysics::cheap_acceleration);
        driver.brake = stopped ? 1.0f : std::max(0.0f, -driver.road_acceleration / CarPhysics::cheap_braking);

        const Vector3 relative = target.position - position;
        const float curvature = 2.0f * Vector3::Dot(horizontal(driver.entity->GetRight()), relative) / std::max(planar(relative).LengthSquared(), 1.0f);
        if (driver.indicator)
        {
            int direction = driver.passing.indicator;
            if (!direction && !driver.crossings.empty())
            {
                const auto& turn = driver.crossings.front();
                const float distance = turn.stop - driver.road_progress;
                // Signal before braking and keep flashing through a queue.
                // Do not signal a later turn before clearing the first.
                if (distance < std::clamp(speed * 3.0f, 24.0f, 45.0f) ||
                    (driver.blink_direction == turn.direction && distance < 48.0f))
                    direction = turn.direction;
            }
            if (camera_distance_sq > 125.0f * 125.0f) direction = 0;
            if (direction || driver.blink_direction)
            {
                constexpr float cycle = 0.66f;
                const bool was_lit = driver.blink_time < cycle * 0.5f;
                driver.blink_time = direction == driver.blink_direction ? driver.blink_time + delta_time : 0.0f;
                if (driver.blink_time >= cycle) driver.blink_time -= cycle;
                const bool lit = driver.blink_time < cycle * 0.5f;
                if (lit != was_lit || driver.blink_direction != direction)
                    road_traffic::FlashIndicators(driver.indicator, direction, lit);
                driver.blink_direction = direction;
            }
        }
        driver.car->TickTrafficBody(delta_time, driver.road_acceleration, speed, curvature, camera_distance_sq);
        if (driver.physics_active)
        {
            driver.steering = std::clamp(atanf(curvature * driver.limits.wheelbase) / driver.limits.max_steer_angle, -1.0f, 1.0f);
            driver.car->SetSteering(driver.steering);
            driver.car->SetThrottle(driver.throttle);
            driver.car->SetBrake(driver.brake);
            driver.car->SetHandbrake(0.0f);

            // A chassis wedged on a road seam can report wheel speed without
            // advancing. Measure progress on the ground and ignore normal queues.
            if (driver.road_acceleration < 1.0f || planar(position - driver.last_position).LengthSquared() > 0.25f * 0.25f)
            {
                driver.stalled_time = 0.0f;
                driver.last_position = position;
            }
            else if ((driver.stalled_time += delta_time) > 3.0f)
            {
                // Rejoin the lane using the usual spline handoff for a short
                // distance. Keep the same path, headway and acceleration limits.
                const float clearance_sq = 6.0f * 6.0f;
                const bool clear = std::none_of(road_users.begin(), road_users.end(), [&](const RoadUser& other)
                    {
                        return other.owner != &driver && (position - other.position).LengthSquared() < clearance_sq;
                    });
                if (clear)
                {
                    SetPhysicsActive(driver, false);
                    // At 2 m/s^2 from rest allow the rear of the car to pass
                    // the seam before re-enabling the dynamic chassis.
                    driver.physics_cooldown = 3.0f;
                }
                driver.stalled_time = 0.0f;
            }
        }
        else
        {
            driver.car->TickLamps(delta_time, driver.brake);
            // A stationary queue needs lamps and decisions but no transform
            // propagation through the body and four wheel hierarchies.
            if (stopped && speed == 0.0f && driver.transition_time >= 1.0f) return;
            driver.spline_speed = stopped ? 0.0f : std::max(0.0f, speed + driver.road_acceleration * delta_time);
            const float travel = 0.5f * (speed + driver.spline_speed) * delta_time;
            const float step = std::min(travel, std::max(stop_distance, 0.0f));
            if (step < travel) driver.spline_speed = 0.0f;
            driver.road_progress = std::min(driver.road_progress + step, path.Length());
            const auto pose = road_pose(path, driver.road_progress, driver.limits.wheelbase);
            const Vector3 ride = Vector3::Up * driver.limits.ride_height;
            Vector3 root = pose.position + Vector3::Up.Cross(pose.tangent) * shift + ride;
            Quaternion rotation = Quaternion::FromLookRotation(pose.tangent + Vector3::Up.Cross(pose.tangent) * drift);
            // Decay only the handoff error. Blending towards a moving target
            // lost several metres of travel, then jumped forward after 2 s.
            driver.transition_time += delta_time;
            if (driver.transition_time < 1.0f)
            {
                const float retained = expf(-7.0f * delta_time);
                root += (position - lane - ride) * retained;
                rotation = Quaternion::Lerp(rotation, driver.entity->GetRotation(), retained * (1.0f - driver.transition_time));
            }
            driver.entity->SetPositionAndRotation(root, rotation);
            CarPhysics::Get(*driver.physics).UpdateTrafficWheels(driver.spline_speed, curvature, delta_time);
        }
    }

    void Traffic::InitializeLimits(Driver& driver)
    {
        const car::car_definition* definition = driver.car ? driver.car->GetDefinition() : nullptr;
        if (!definition)
        {
            return;
        }

        const car::car_preset& preset = definition->performance;
        VehicleLimits& limits = driver.limits;
        limits.ride_height = positive_or(driver.car->GetRootHeight(), limits.ride_height);
        limits.mass = std::max(positive_or(preset.mass, limits.mass), 300.0f);
        limits.wheelbase = std::max(positive_or(preset.wheelbase, limits.wheelbase), 1.5f);
        limits.half_width = std::max(positive_or(preset.width, limits.half_width * 2.0f) * 0.5f, 0.7f);
        limits.half_length = std::max(positive_or(preset.length, limits.half_length * 2.0f) * 0.5f, limits.wheelbase * 0.5f);
        limits.wheel_radius = std::max(positive_or((preset.front_wheel_radius + preset.rear_wheel_radius) * 0.5f, limits.wheel_radius), 0.2f);
        limits.max_steer_angle = std::clamp(positive_or(preset.max_steer_angle, limits.max_steer_angle), 0.25f, 0.9f);
        limits.lateral_acceleration = std::clamp(positive_or(preset.tire_friction, 0.8f) * gravity, 4.0f, 16.0f);

        float highest_forward_ratio = 0.0f;
        for (int gear = 2; gear < std::clamp(preset.gear_count, 2, car::max_gears); gear++)
        {
            highest_forward_ratio = std::max(highest_forward_ratio, positive_or(fabsf(preset.overall_ratio(gear)), 0.0f));
        }
        const float final_drive = std::max(positive_or(preset.final_drive, 1.0f), 0.1f);
        const float drivetrain_efficiency = std::clamp(positive_or(preset.drivetrain_efficiency, 0.8f), 0.2f, 1.0f);
        const float engine_drive_torque = positive_or(preset.engine_peak_torque, 0.0f) * highest_forward_ratio;
        const float electric_drive_torque = preset.electric_enabled ? positive_or(preset.electric_motor_torque, 0.0f) * final_drive : 0.0f;
        const float drive_torque = (engine_drive_torque + electric_drive_torque) * drivetrain_efficiency;
        limits.acceleration = std::clamp(drive_torque / (limits.wheel_radius * limits.mass), 1.0f, limits.lateral_acceleration);
        limits.braking = std::clamp(positive_or(preset.brake_force, limits.mass * limits.braking) / limits.mass, 3.0f, limits.lateral_acceleration * 1.15f);
        limits.drag_factor = std::max(0.5f * 1.225f * positive_or(preset.drag_coeff, 0.0f) * positive_or(preset.frontal_area, 0.0f) / limits.mass, 0.0f);
    }

    void Traffic::UpdateTelemetry(Driver& driver, float delta_time)
    {
        Telemetry& telemetry = driver.telemetry;
        telemetry.velocity = driver.physics->GetLinearVelocity();
        if (!std::isfinite(telemetry.velocity.x) || !std::isfinite(telemetry.velocity.y) || !std::isfinite(telemetry.velocity.z))
        {
            telemetry.velocity = Vector3::Zero;
        }
        const Vector3 horizontal_velocity = planar(telemetry.velocity);
        telemetry.speed = horizontal_velocity.Length();
        const Vector3 forward = horizontal(driver.entity->GetForward());
        const Vector3 right = horizontal(driver.entity->GetRight());
        telemetry.forward_speed = Vector3::Dot(telemetry.velocity, forward);
        telemetry.lateral_speed = Vector3::Dot(telemetry.velocity, right);
        telemetry.acceleration = delta_time > 0.0001f ? (telemetry.speed - driver.previous_speed) / delta_time : 0.0f;
        driver.previous_speed = telemetry.speed;
        telemetry.abs_active = CarPhysics::Get(*driver.physics).IsAbsActiveAny();
        telemetry.tc_active = CarPhysics::Get(*driver.physics).IsTcActive();
        telemetry.drive_acceleration = driver.limits.acceleration;
        const car::car_definition* definition = driver.car->GetDefinition();
        if (definition)
        {
            const car::car_preset& preset = definition->performance;
            const int gear = CarPhysics::Get(*driver.physics).GetCurrentGear();
            if (gear >= 2 && gear < std::clamp(preset.gear_count, 2, car::max_gears))
            {
                const float final_drive = std::max(positive_or(preset.final_drive, 1.0f), 0.1f);
                const float engine_axle_torque = positive_or(CarPhysics::Get(*driver.physics).GetEngineTorque(), 0.0f) * positive_or(fabsf(preset.overall_ratio(gear)), 0.0f);
                const float electric_axle_torque = preset.electric_enabled ? positive_or(preset.electric_motor_torque, 0.0f) * final_drive : 0.0f;
                const float wheel_force = (engine_axle_torque + electric_axle_torque) * std::clamp(positive_or(preset.drivetrain_efficiency, 0.8f), 0.2f, 1.0f) / driver.limits.wheel_radius;
                telemetry.drive_acceleration = std::clamp(wheel_force / driver.limits.mass, 0.5f, driver.limits.lateral_acceleration);
            }
        }

        if (CarPhysics::Get(*driver.physics).GetVehicleSimMode() == VehicleSimMode::Cheap)
        {
            telemetry.slip = 0.0f;
            telemetry.grip = 1.0f;
            telemetry.load_factor = 1.0f;
            telemetry.grounded_ratio = 1.0f;
            telemetry.drive_acceleration = driver.limits.acceleration;
        }
        else
        {
            float slip = 0.0f;
            float grip = 0.0f;
            float tire_load = 0.0f;
            uint32_t grounded = 0;
            for (uint32_t i = 0; i < static_cast<uint32_t>(WheelIndex::Count); i++)
            {
                const WheelIndex wheel = static_cast<WheelIndex>(i);
                if (CarPhysics::Get(*driver.physics).IsWheelGrounded(wheel))
                {
                    grounded++;
                }
                slip += positive_or(CarPhysics::Get(*driver.physics).GetWheelSlipMagnitude(wheel), 0.0f);
                grip += positive_or(CarPhysics::Get(*driver.physics).GetWheelTempGripFactor(wheel) * CarPhysics::Get(*driver.physics).GetWheelWearGripFactor(wheel), 0.35f);
                tire_load += positive_or(CarPhysics::Get(*driver.physics).GetWheelTireLoad(wheel), 0.0f);
            }
            const bool has_wheel_telemetry = grounded > 0 || tire_load > driver.limits.mass * gravity * 0.05f;
            telemetry.slip = has_wheel_telemetry ? slip * 0.25f : 0.0f;
            telemetry.grip = has_wheel_telemetry ? std::clamp(grip * 0.25f, 0.35f, 1.2f) : 1.0f;
            telemetry.load_factor = has_wheel_telemetry ? std::clamp(tire_load / (driver.limits.mass * gravity), 0.45f, 1.15f) : 1.0f;
            telemetry.grounded_ratio = has_wheel_telemetry ? static_cast<float>(grounded) * 0.25f : 1.0f;
        }
        if (driver.throttle > 0.35f && telemetry.grounded_ratio > 0.5f)
        {
            const float measured_response = std::clamp(telemetry.acceleration / std::max(telemetry.drive_acceleration * driver.throttle, 0.1f), 0.35f, 1.25f);
            telemetry.response_factor += (measured_response - telemetry.response_factor) * std::clamp(delta_time * 0.8f, 0.0f, 1.0f);
        }
        telemetry.drive_acceleration *= telemetry.response_factor;
    }

    bool Traffic::GetPlayerState(Vector3& position, Vector3& velocity) const
    {
        // The chase camera is behind a spectated vehicle. Traffic needs
        // the vehicle's actual position and velocity to maintain headway.
        if (Car* car = Car::GetViewed(); car && car->GetRootEntity())
        {
            position = car->GetRootEntity()->GetPosition();
            Physics* physics = car->GetRootEntity()->GetComponent<Physics>();
            velocity = physics ? planar(physics->GetLinearVelocity()) : Vector3::Zero;
            return true;
        }

        if (Camera* camera=World::GetCamera())
        {
            position=camera->GetEntity()->GetPosition();velocity=Vector3::Zero;
            return true;
        }
        return false;
    }

    void Traffic::SetPhysicsActive(Driver& driver, bool active)
    {
        if (driver.physics_active == active || !driver.car || !driver.entity || !driver.physics)
        {
            return;
        }

        if (!active)
        {
            Vector3 velocity = driver.physics->GetLinearVelocity();
            velocity.y = 0.0f;
            const float planar_speed = velocity.IsFinite() ? velocity.Length() : 0.0f;
            driver.spline_speed = std::clamp(planar_speed, m_follow_roads ? 0.0f : 2.0f, driver.cruise_speed);
            driver.throttle = 0.0f;
            driver.brake = 0.0f;
            driver.steering = 0.0f;
            driver.car->SetThrottle(0.0f);
            driver.car->SetBrake(0.0f);
            driver.car->SetSteering(0.0f);
            driver.car->SetHandbrake(0.0f);
            CarPhysics::Get(*driver.physics).SetVehicleSimulationActive(false);
            driver.spline_duration = 0.0f;
            driver.transition_time = 0.0f;
        }
        else
        {
            CarPhysics::Get(*driver.physics).SetVehicleSimulationActive(true);
            Vector3 spawn_position = driver.entity->GetPosition();
            Vector3 ground;
            // The spline chassis already has the physical ride height and
            // grade. Wake it exactly where it was drawn, preserving its climb.
            if (!m_follow_roads && SampleGround(spawn_position, ground))
            {
                // match cheap ride height, wheel radius plus suspension height above road
                float ride = std::max(driver.limits.wheel_radius, 0.2f) + 0.3f;
                if (driver.car && driver.car->GetDefinition())
                {
                    const car::car_preset& preset = driver.car->GetDefinition()->performance;
                    const float preset_radius = std::max(
                        (preset.front_wheel_radius + preset.rear_wheel_radius) * 0.5f,
                        0.2f
                    );
                    ride = preset_radius + std::max(preset.suspension_height, 0.1f);
                }
                spawn_position.y = ground.y + ride;
            }
            driver.physics->SetBodyTransform(spawn_position, driver.entity->GetRotation());
            const Vector3 forward = m_follow_roads ? driver.entity->GetForward() : horizontal(driver.entity->GetForward());
            const float safe_speed = std::isfinite(driver.spline_speed) ? std::clamp(driver.spline_speed, 0.0f, driver.cruise_speed) : 0.0f;
            driver.spline_speed = safe_speed;
            driver.physics->SetLinearVelocity(forward * safe_speed);
            driver.physics->SetAngularVelocity(Vector3::Zero);
            driver.last_position = driver.entity->GetPosition();
            driver.previous_speed = safe_speed;
            driver.throttle = 0.0f;
            driver.brake = 0.0f;
            driver.transition_time = 0.5f;
            driver.diagnostic_time = 0.0f;
            driver.diagnostic_interval = 0.25f;
            driver.stalled_time = 0.0f;
            driver.blocked_time = 0.0f;
            driver.recovery = RecoveryState::None;
            driver.recovery_time = 0.0f;
            driver.decision_time = decision_interval;
        }
        driver.physics_active = active;
    }

    bool Traffic::CreateSpline(Driver& driver)
    {
        Trajectory best;
        for (float steering : steering_samples)
        {
            const Trajectory candidate = EvaluateTrajectory(driver, steering);
            if (candidate.traversable && candidate.score > best.score)
            {
                best = candidate;
            }
        }
        if (!best.traversable || best.point_count < 2)
        {
            driver.spline_duration = 0.0f;
            return false;
        }

        const Vector3 forward = horizontal(driver.entity->GetForward());
        const Vector3 direction = horizontal(best.points[best.point_count - 1] - best.points[best.point_count - 2]);
        const float length = (best.points[best.point_count - 1] - best.points[0]).Length();
        if (!std::isfinite(length) || length < 1.0f || forward.LengthSquared() < 0.5f || direction.LengthSquared() < 0.5f)
        {
            driver.spline_duration = 0.0f;
            return false;
        }
        driver.spline_start = driver.entity->GetPosition();
        driver.spline_end = best.points[best.point_count - 1];
        driver.spline_control_a = driver.spline_start + forward * (length * 0.35f);
        driver.spline_control_b = driver.spline_end - direction * (length * 0.35f);
        Vector3 previous = driver.spline_start;
        float spline_length = 0.0f;
        for (uint32_t i = 1; i <= 8; i++)
        {
            const float t = static_cast<float>(i) / 8.0f;
            const float inverse_t = 1.0f - t;
            Vector3 point = driver.spline_start * (inverse_t * inverse_t * inverse_t) + driver.spline_control_a * (3.0f * inverse_t * inverse_t * t) + driver.spline_control_b * (3.0f * inverse_t * t * t) + driver.spline_end * (t * t * t);
            Vector3 ground;
            if (!SampleGround(point, ground))
            {
                driver.spline_duration = 0.0f;
                return false;
            }
            point.y = ground.y + 1.0f;
            const Vector3 segment = point - previous;
            const float distance = segment.Length();
            Vector3 hit_position;
            float hit_distance = distance;
            Entity* hit_entity = nullptr;
            if (distance > 0.001f && PhysicsWorld::SphereCast(previous + Vector3::Up * sensor_height, segment, driver.limits.half_width * 0.75f, distance, driver.collision_group, hit_position, hit_distance, hit_entity))
            {
                driver.spline_duration = 0.0f;
                return false;
            }
            if (!IsTrafficCorridorClear(driver, previous, point, driver.limits.half_width + 0.8f))
            {
                driver.spline_duration = 0.0f;
                return false;
            }
            spline_length += distance;
            previous = point;
        }
        driver.spline_speed = std::clamp(best.target_speed, 2.0f, driver.cruise_speed);
        driver.spline_duration = spline_length / driver.spline_speed;
        driver.spline_time = 0.0f;
        driver.steering = best.steering;
        return true;
    }

    void Traffic::UpdateSplineDriver(Driver& driver, float delta_time)
    {
        if (driver.spline_duration <= 0.0f || driver.spline_time >= driver.spline_duration)
        {
            if (!CreateSpline(driver))
            {
                return;
            }
        }

        const float next_time = std::min(driver.spline_time + delta_time, driver.spline_duration);
        const float t = driver.spline_duration > 0.0f ? next_time / driver.spline_duration : 1.0f;
        const float inverse_t = 1.0f - t;
        Vector3 position = driver.spline_start * (inverse_t * inverse_t * inverse_t) + driver.spline_control_a * (3.0f * inverse_t * inverse_t * t) + driver.spline_control_b * (3.0f * inverse_t * t * t) + driver.spline_end * (t * t * t);
        Vector3 ground;
        if (!SampleGround(position, ground))
        {
            driver.spline_duration = 0.0f;
            return;
        }
        position.y = ground.y + 1.0f;

        const Vector3 start = driver.entity->GetPosition();
        Vector3 movement = position - start;
        const float distance = movement.Length();
        Vector3 hit_position;
        float hit_distance = distance;
        Entity* hit_entity = nullptr;
        if (distance > 0.001f && PhysicsWorld::SphereCast(start + Vector3::Up * sensor_height, movement, driver.limits.half_width * 0.75f, distance, driver.collision_group, hit_position, hit_distance, hit_entity))
        {
            driver.spline_duration = 0.0f;
            return;
        }
        if (!IsTrafficCorridorClear(driver, start, position, driver.limits.half_width + 0.8f))
        {
            driver.spline_duration = 0.0f;
            return;
        }

        Vector3 direction = (driver.spline_control_a - driver.spline_start) * (3.0f * inverse_t * inverse_t) + (driver.spline_control_b - driver.spline_control_a) * (6.0f * inverse_t * t) + (driver.spline_end - driver.spline_control_b) * (3.0f * t * t);
        direction = horizontal(direction);
        if (direction.LengthSquared() > 0.5f)
        {
            driver.entity->SetRotation(Quaternion::FromLookRotation(direction));
        }
        driver.entity->SetPosition(position);
        driver.spline_time = next_time;
    }

    void Traffic::PlanDriver(Driver& driver, float delta_time)
    {
        const Vector3 position = driver.entity->GetPosition();
        driver.memory_time += delta_time;
        if (driver.memory_time >= 1.0f)
        {
            driver.memory_time = 0.0f;
            uint16_t& visits = driver.visits[GetVisitKey(position)];
            visits = static_cast<uint16_t>(std::min<uint32_t>(visits + 1, 255));
            if (driver.visits.size() > 2048)
            {
                for (auto it = driver.visits.begin(); it != driver.visits.end();)
                {
                    if (it->second <= 1)
                    {
                        it = driver.visits.erase(it);
                    }
                    else
                    {
                        it->second--;
                        ++it;
                    }
                }
            }
        }

        Vector3 progress_offset = position - driver.last_position;
        progress_offset.y = 0.0f;
        const float progress = progress_offset.Length();
        driver.last_position = position;
        driver.stalled_time = driver.telemetry.speed < 0.8f && progress < 0.1f ? driver.stalled_time + delta_time : 0.0f;

        Trajectory best;
        for (float steering : steering_samples)
        {
            const Trajectory candidate = EvaluateTrajectory(driver, steering);
            if (candidate.score > best.score)
            {
                best = candidate;
            }
        }
        driver.plan = best;
        driver.plan_initialized = true;
        driver.blocked_time = best.traversable ? 0.0f : driver.blocked_time + delta_time;
        if (driver.recovery == RecoveryState::None && (driver.blocked_time > 0.7f || driver.stalled_time > 3.5f))
        {
            driver.recovery = RecoveryState::Brake;
            driver.recovery_time = 0.0f;
            driver.recovery_origin = position;
        }
    }

    void Traffic::ControlDriver(Driver& driver, float delta_time)
    {
        if (driver.recovery != RecoveryState::None)
        {
            UpdateRecovery(driver, delta_time);
            return;
        }
        if (!driver.plan_initialized)
        {
            driver.steering = 0.0f;
            driver.throttle = 0.0f;
            driver.brake = 0.0f;
            driver.car->SetThrottle(0.0f);
            driver.car->SetBrake(0.0f);
            driver.car->SetSteering(0.0f);
            driver.car->SetHandbrake(0.0f);
            return;
        }

        const bool transitioning = driver.transition_time > 0.0f;
        driver.transition_time = std::max(driver.transition_time - delta_time, 0.0f);
        const float speed = driver.telemetry.speed;
        float target_speed = driver.plan.target_speed;
        const float crawl_clearance = driver.limits.half_width * 2.0f + 1.5f;
        if (!driver.plan.traversable && driver.plan.clearance > crawl_clearance)
        {
            target_speed = std::max(target_speed, 3.0f);
        }
        if (transitioning)
        {
            target_speed = std::max(target_speed, std::min(driver.spline_speed, driver.cruise_speed));
        }
        const float available_grip = driver.limits.lateral_acceleration * driver.telemetry.grip * driver.telemetry.load_factor * std::clamp(driver.telemetry.grounded_ratio, 0.3f, 1.0f);
        const float lateral_use = speed * speed * fabsf(driver.plan.curvature);
        const float longitudinal_budget = sqrtf(std::max(1.0f - std::min(lateral_use / std::max(available_grip, 0.1f), 1.0f), 0.0f));
        const float speed_error = target_speed - speed;
        const float drive_acceleration = std::max(driver.telemetry.drive_acceleration, 0.5f);
        const float available_braking = std::max(driver.limits.braking * driver.telemetry.grip * driver.telemetry.load_factor * std::clamp(driver.telemetry.grounded_ratio, 0.3f, 1.0f), 1.0f);
        const float desired_acceleration = std::clamp(speed_error * 0.8f, -available_braking, drive_acceleration);
        const float actuator_acceleration = desired_acceleration + driver.limits.drag_factor * speed * speed;
        float throttle_target = actuator_acceleration > 0.0f ? actuator_acceleration / drive_acceleration : 0.0f;
        float brake_target = actuator_acceleration < 0.0f ? -actuator_acceleration / available_braking : 0.0f;
        throttle_target *= longitudinal_budget;
        if (driver.telemetry.tc_active || driver.telemetry.slip > 0.35f)
        {
            throttle_target *= std::clamp(1.0f - driver.telemetry.slip, 0.15f, 0.7f);
        }
        if (driver.telemetry.abs_active)
        {
            brake_target *= 0.85f;
        }
        if (!transitioning && driver.plan.blocked && driver.plan.clearance > 0.1f)
        {
            const float obstacle_speed = driver.plan.point_count > 0 ? driver.plan.speed_profile[driver.plan.point_count - 1] : 0.0f;
            const float required_deceleration = std::max(speed * speed - obstacle_speed * obstacle_speed, 0.0f) / (2.0f * driver.plan.clearance);
            if (required_deceleration > available_braking)
            {
                throttle_target = 0.0f;
                brake_target = 1.0f;
            }
        }

        const Vector3 forward = horizontal(driver.entity->GetForward());
        for (const Driver& other : m_drivers)
        {
            if (&other == &driver || !other.entity || !other.physics)
            {
                continue;
            }
            Vector3 relative = other.entity->GetPosition() - driver.entity->GetPosition();
            relative.y = 0.0f;
            const float longitudinal = Vector3::Dot(relative, forward);
            const float lateral = fabsf(Vector3::Dot(relative, horizontal(driver.entity->GetRight())));
            const float rear_closing = Vector3::Dot(other.physics->GetLinearVelocity() - driver.telemetry.velocity, forward);
            if (longitudinal < -2.0f && longitudinal > -12.0f && lateral < driver.limits.half_width * 2.5f && rear_closing > 2.0f && driver.plan.traversable)
            {
                brake_target = 0.0f;
                throttle_target = std::max(throttle_target, std::clamp(rear_closing / 8.0f, 0.25f, 0.75f));
            }
        }

        Vector3 velocity_direction = horizontal(driver.telemetry.velocity);
        float stability_correction = 0.0f;
        if (speed > 2.0f && velocity_direction.LengthSquared() > 0.5f)
        {
            const float velocity_angle = signed_angle(forward, velocity_direction);
            stability_correction = std::clamp(-velocity_angle * 0.65f - driver.telemetry.lateral_speed / std::max(speed, 1.0f) * 0.35f, -0.35f, 0.35f);
        }
        const float steering_target = std::clamp(driver.plan.steering + stability_correction, -1.0f, 1.0f);
        const float steering_rate = std::clamp(std::max(4.5f - speed * 0.08f, 0.5f) * delta_time, 0.0f, 0.45f);
        driver.steering += std::clamp(steering_target - driver.steering, -steering_rate, steering_rate);
        const float pedal_blend = 1.0f - expf(-delta_time * 7.0f);
        driver.throttle += (std::clamp(throttle_target, 0.0f, 1.0f) - driver.throttle) * pedal_blend;
        driver.brake += (std::clamp(brake_target, 0.0f, 1.0f) - driver.brake) * pedal_blend;

        driver.car->SetSteering(driver.steering);
        driver.car->SetThrottle(driver.throttle);
        driver.car->SetBrake(driver.brake);
        driver.car->SetHandbrake(0.0f);
    }

    void Traffic::UpdateRecovery(Driver& driver, float delta_time)
    {
        driver.recovery_time += delta_time;
        const float speed = driver.telemetry.speed;
        if (driver.recovery == RecoveryState::Brake)
        {
            driver.throttle = 0.0f;
            driver.brake = 1.0f;
            driver.car->SetThrottle(driver.throttle);
            driver.car->SetBrake(driver.brake);
            driver.car->SetSteering(0.0f);
            driver.car->SetHandbrake(0.0f);
            if (speed < 0.5f || driver.recovery_time > 1.2f)
            {
                Trajectory best_reverse;
                for (float steering : steering_samples)
                {
                    const Trajectory candidate = EvaluateTrajectory(driver, steering, true);
                    if (candidate.score > best_reverse.score)
                    {
                        best_reverse = candidate;
                    }
                }
                driver.recovery_steering = best_reverse.traversable ? best_reverse.steering : (driver.entity->GetObjectId() % 2 == 0 ? -1.0f : 1.0f);
                driver.recovery_heading = -driver.recovery_steering;
                driver.recovery = RecoveryState::ReverseEscape;
                driver.recovery_time = 0.0f;
            }
            return;
        }

        if (driver.recovery == RecoveryState::ReverseEscape)
        {
            const Trajectory reverse = EvaluateTrajectory(driver, driver.recovery_steering, true);
            driver.throttle = 0.0f;
            driver.brake = reverse.traversable ? (CarPhysics::Get(*driver.physics).GetCurrentGear() == 0 ? 0.75f : 1.0f) : 0.0f;
            driver.car->SetThrottle(driver.throttle);
            driver.car->SetBrake(driver.brake);
            driver.car->SetSteering(-driver.recovery_steering);
            driver.car->SetHandbrake(reverse.traversable ? 0.0f : 1.0f);
            Vector3 escaped_offset = driver.entity->GetPosition() - driver.recovery_origin;
            escaped_offset.y = 0.0f;
            const float escaped_distance = escaped_offset.Length();
            if (!reverse.traversable || escaped_distance > 5.0f || driver.recovery_time > 2.8f)
            {
                driver.recovery = RecoveryState::ForwardRealign;
                driver.recovery_time = 0.0f;
            }
            return;
        }

        if (driver.recovery == RecoveryState::ForwardRealign)
        {
            const Trajectory forward = EvaluateTrajectory(driver, driver.recovery_heading);
            driver.throttle = forward.traversable ? 0.35f : 0.0f;
            driver.brake = forward.traversable ? 0.0f : 0.8f;
            driver.car->SetThrottle(driver.throttle);
            driver.car->SetBrake(driver.brake);
            driver.car->SetSteering(driver.recovery_heading);
            driver.car->SetHandbrake(0.0f);
            if ((forward.traversable && speed > 2.0f) || driver.recovery_time > 2.0f)
            {
                driver.recovery = RecoveryState::Cooldown;
                driver.recovery_time = 0.0f;
                driver.blocked_time = 0.0f;
                driver.stalled_time = 0.0f;
                driver.decision_time = decision_interval;
            }
            return;
        }

        driver.car->SetHandbrake(0.0f);
        if (driver.recovery_time > 1.5f)
        {
            driver.recovery = RecoveryState::None;
            driver.recovery_time = 0.0f;
        }
        else
        {
            const float blend = driver.recovery_time / 1.5f;
            driver.throttle = 0.25f * blend;
            driver.brake = 0.0f;
            driver.car->SetThrottle(driver.throttle);
            driver.car->SetBrake(driver.brake);
            driver.car->SetSteering(driver.steering * blend);
        }
    }

    Traffic::Trajectory Traffic::EvaluateTrajectory(const Driver& driver, float steering, bool reverse) const
    {
        Trajectory result;
        result.steering = steering;
        const Vector3 origin = driver.entity->GetPosition();
        const Vector3 forward = horizontal(driver.entity->GetForward()) * (reverse ? -1.0f : 1.0f);
        const Vector3 right = horizontal(driver.entity->GetRight());
        const float speed = driver.physics_active ? driver.telemetry.speed : driver.spline_speed;
        const float preview_length = reverse ? 7.0f : std::clamp(12.0f + speed * 1.1f, 16.0f, 48.0f);
        const float segment_length = preview_length < 22.0f ? 2.0f : 3.0f;
        const uint32_t point_count = std::min(static_cast<uint32_t>(ceilf(preview_length / segment_length)) + 1u, static_cast<uint32_t>(result.points.size()));
        const float steer_angle = steering * driver.limits.max_steer_angle;
        const float curvature = tanf(steer_angle) / driver.limits.wheelbase * (reverse ? -1.0f : 1.0f);
        result.curvature = curvature;
        result.point_count = point_count;
        result.points[0] = origin;
        result.clearance = preview_length;
        uint32_t valid_count = 1;

        Vector3 previous_ground;
        if (!SampleGround(origin, previous_ground))
        {
            return result;
        }

        float heading = 0.0f;
        float slope_penalty = 0.0f;
        float traffic_speed_limit = driver.cruise_speed;
        bool blocked = false;
        bool traffic_blocked = false;
        Vector3 player_position;
        Vector3 player_velocity;
        const bool has_player = GetPlayerState(player_position, player_velocity);
        for (uint32_t i = 1; i < point_count; i++)
        {
            const float step = std::min(segment_length, preview_length - segment_length * static_cast<float>(i - 1));
            const float next_heading = heading + curvature * step;
            const float segment_heading = (heading + next_heading) * 0.5f;
            const Vector3 direction = (forward * cosf(segment_heading) + right * sinf(segment_heading)).Normalized();
            heading = next_heading;
            Vector3 sample = result.points[i - 1] + direction * step;
            if (!IsInsideBounds(sample, driver.limits.half_width + 2.0f))
            {
                blocked = true;
                result.clearance = segment_length * static_cast<float>(i - 1);
                break;
            }

            Vector3 ground;
            if (!SampleGround(sample, ground))
            {
                blocked = true;
                result.clearance = segment_length * static_cast<float>(i - 1);
                break;
            }
            const float rise = fabsf(ground.y - previous_ground.y);
            const Vector3 lateral_direction = Vector3::Cross(Vector3::Up, direction);
            const float edge_offset = driver.limits.half_width * 0.85f;
            Vector3 left_ground;
            Vector3 right_ground;
            if (!SampleGround(sample - lateral_direction * edge_offset, left_ground) || !SampleGround(sample + lateral_direction * edge_offset, right_ground))
            {
                blocked = true;
                result.clearance = segment_length * static_cast<float>(i - 1);
                break;
            }
            const float cross_rise = std::max(fabsf(left_ground.y - ground.y), fabsf(right_ground.y - ground.y));
            if (rise > step * 0.45f || cross_rise > std::max(0.65f, edge_offset * 0.6f))
            {
                blocked = true;
                result.clearance = segment_length * static_cast<float>(i - 1);
                break;
            }
            sample.y = ground.y + 1.0f;
            result.points[i] = sample;
            valid_count = i + 1;

            Vector3 hit_position;
            float hit_distance = step;
            Entity* hit_entity = nullptr;
            const Vector3 cast_start = result.points[i - 1] + Vector3::Up * sensor_height;
            if (PhysicsWorld::SphereCast(cast_start, sample - result.points[i - 1], driver.limits.half_width * 0.8f, step, driver.collision_group, hit_position, hit_distance, hit_entity))
            {
                blocked = true;
                result.clearance = segment_length * static_cast<float>(i - 1) + hit_distance;
                result.points[i] = result.points[i - 1] + (sample - result.points[i - 1]).Normalized() * hit_distance;
                break;
            }

            const float sample_time = segment_length * static_cast<float>(i) / std::max(speed, 3.0f);
            for (const Driver& other : m_drivers)
            {
                if (&other == &driver || !other.entity)
                {
                    continue;
                }
                Vector3 other_velocity = other.physics_active && other.physics ? planar(other.physics->GetLinearVelocity()) : horizontal(other.entity->GetForward()) * other.spline_speed;
                Vector3 predicted_other = other.entity->GetPosition() + other_velocity * sample_time;
                Vector3 separation = predicted_other - sample;
                separation.y = 0.0f;
                const float safe_radius = driver.limits.half_width + other.limits.half_width + 1.0f;
                if (separation.LengthSquared() < safe_radius * safe_radius)
                {
                    const bool deterministic_yield = driver.entity->GetObjectId() > other.entity->GetObjectId();
                    const Vector3 candidate_velocity = direction * speed;
                    const float relative_closing = Vector3::Dot(candidate_velocity - other_velocity, direction);
                    if (deterministic_yield || relative_closing > 0.0f || separation.LengthSquared() < safe_radius * safe_radius * 0.55f)
                    {
                        blocked = true;
                        traffic_blocked = true;
                        result.clearance = segment_length * static_cast<float>(i);
                        traffic_speed_limit = std::max(other_velocity.Length() - 1.0f, 0.0f);
                        break;
                    }
                }
            }
            if (blocked)
            {
                break;
            }

            if (has_player)
            {
                const Vector3 predicted_player = player_position + player_velocity * sample_time;
                Vector3 player_separation = predicted_player - sample;
                player_separation.y = 0.0f;
                const float player_safe_radius = driver.limits.half_width + 2.7f;
                if (player_separation.LengthSquared() < player_safe_radius * player_safe_radius)
                {
                    blocked = true;
                    traffic_blocked = true;
                    result.clearance = segment_length * static_cast<float>(i);
                    traffic_speed_limit = std::max(player_velocity.Length() - 2.0f, 0.0f);
                    break;
                }
            }

            slope_penalty += rise / std::max(step, 0.1f) + cross_rise / std::max(edge_offset, 0.1f) * 0.5f;
            previous_ground = ground;
        }

        result.point_count = valid_count;
        result.blocked = blocked;
        result.traversable = result.clearance > (reverse ? 2.5f : std::max(5.0f, speed * 0.35f)) * driver.caution;
        const float telemetry_grip = driver.telemetry.grip * driver.telemetry.load_factor * std::clamp(driver.telemetry.grounded_ratio, 0.3f, 1.0f);
        const float grip = driver.limits.lateral_acceleration * (driver.physics_active ? telemetry_grip : 1.0f);
        const float corner_speed = fabsf(curvature) > 0.0001f ? sqrtf(std::max(grip / fabsf(curvature), 0.0f)) : driver.cruise_speed;
        const float braking = std::max(driver.limits.braking * (driver.physics_active ? telemetry_grip : 1.0f), 1.0f);
        result.stopping_distance = speed * speed / (2.0f * braking) + speed * 0.35f;

        for (uint32_t i = 0; i < valid_count; i++)
        {
            result.speed_profile[i] = std::min({ driver.cruise_speed, corner_speed, traffic_speed_limit });
        }
        if (blocked)
        {
            result.speed_profile[valid_count - 1] = traffic_blocked ? traffic_speed_limit : 0.0f;
        }
        for (uint32_t i = valid_count - 1; i > 0; i--)
        {
            const float distance = (result.points[i] - result.points[i - 1]).Length();
            result.speed_profile[i - 1] = std::min(result.speed_profile[i - 1], sqrtf(result.speed_profile[i] * result.speed_profile[i] + 2.0f * braking * distance));
        }
        result.speed_profile[0] = std::min(result.speed_profile[0], speed);
        for (uint32_t i = 1; i < valid_count; i++)
        {
            const float distance = (result.points[i] - result.points[i - 1]).Length();
            const float acceleration = driver.physics_active ? driver.telemetry.drive_acceleration : driver.limits.acceleration;
            result.speed_profile[i] = std::min(result.speed_profile[i], sqrtf(result.speed_profile[i - 1] * result.speed_profile[i - 1] + 2.0f * acceleration * distance));
        }
        result.target_speed = valid_count > 1 ? result.speed_profile[1] : 0.0f;

        const uint32_t last_valid = valid_count - 1;
        const float novelty = GetNovelty(driver, result.points[last_valid]);
        const float clearance_score = std::min(result.clearance / preview_length, 1.0f) * 8.0f;
        const float smoothness = 1.0f - std::min(fabsf(steering - driver.steering), 1.0f);
        const float progress_score = Vector3::Dot(result.points[last_valid] - origin, forward) / std::max(preview_length, 1.0f);
        result.score = clearance_score + novelty * driver.exploration * 3.0f + smoothness * driver.persistence * 0.6f + progress_score * 1.5f - slope_penalty * driver.caution;
        if (!result.traversable)
        {
            result.score -= 12.0f;
        }
        return result;
    }

    bool Traffic::IsTrafficCorridorClear(const Driver& driver, const Vector3& start, const Vector3& end, float radius) const
    {
        const Vector3 segment = end - start;
        const float length_squared = segment.LengthSquared();
        Vector3 player_position;
        Vector3 player_velocity;
        if (GetPlayerState(player_position, player_velocity))
        {
            const float t = length_squared > 0.0001f ? std::clamp(Vector3::Dot(player_position - start, segment) / length_squared, 0.0f, 1.0f) : 0.0f;
            Vector3 separation = player_position - (start + segment * t);
            separation.y = 0.0f;
            const float player_radius = radius + 2.7f;
            if (separation.LengthSquared() < player_radius * player_radius)
            {
                return false;
            }
        }
        for (const Driver& other : m_drivers)
        {
            if (&other == &driver || !other.entity)
            {
                continue;
            }
            const Vector3 relative = other.entity->GetPosition() - start;
            const float t = length_squared > 0.0001f ? std::clamp(Vector3::Dot(relative, segment) / length_squared, 0.0f, 1.0f) : 0.0f;
            Vector3 separation = other.entity->GetPosition() - (start + segment * t);
            separation.y = 0.0f;
            const float combined_radius = radius + other.limits.half_width;
            if (separation.LengthSquared() < combined_radius * combined_radius)
            {
                return false;
            }
        }
        return true;
    }

    bool Traffic::FindSpawnPosition(uint32_t index, Vector3& position, Quaternion& rotation)
    {
        const vector<Car*> cars = Car::GetAll();
        auto random_unit = [this]()
        {
            m_random_state = m_random_state * 1664525u + 1013904223u;
            return static_cast<float>(m_random_state & 0x00ffffffu) / static_cast<float>(0x01000000u);
        };

        for (uint32_t attempt = 0; attempt < 768; attempt++)
        {
            Vector3 direction;
            Vector3 candidate;
            Vector3 ground;
            const float x = m_bounds_min.x + (m_bounds_max.x - m_bounds_min.x) * random_unit();
            const float z = m_bounds_min.z + (m_bounds_max.z - m_bounds_min.z) * random_unit();
            if (!SampleGround(Vector3(x, m_bounds_max.y, z), ground))
            {
                continue;
            }
            const float yaw = random_unit() * pi * 2.0f;
            direction = Vector3(sinf(yaw), 0.0f, cosf(yaw));
            candidate = ground;
            candidate.y = ground.y + 1.0f;
            if (!IsInsideBounds(candidate, 4.0f))
            {
                continue;
            }

            bool separated = true;
            for (Car* car : cars)
            {
                Entity* car_entity = car ? car->GetRootEntity() : nullptr;
                if (car_entity && (car_entity->GetPosition() - candidate).LengthSquared() < spawn_separation * spawn_separation)
                {
                    separated = false;
                    break;
                }
            }
            for (const Driver& driver : m_drivers)
            {
                if (driver.entity && (driver.entity->GetPosition() - candidate).LengthSquared() < spawn_separation * spawn_separation)
                {
                    separated = false;
                    break;
                }
            }
            if (!separated)
            {
                continue;
            }

            const Vector3 right(direction.z, 0.0f, -direction.x);
            bool clear = true;
            for (const Vector3& probe_direction : { direction, -direction, right, -right })
            {
                Vector3 probe_ground;
                if (!SampleGround(candidate + probe_direction * 2.5f, probe_ground) || fabsf(probe_ground.y - ground.y) > 1.0f)
                {
                    clear = false;
                    break;
                }

                Vector3 hit_position;
                float hit_distance = 3.0f;
                Entity* hit_entity = nullptr;
                if (PhysicsWorld::SphereCast(candidate + Vector3::Up * sensor_height, probe_direction, 1.0f, 3.0f, 0, hit_position, hit_distance, hit_entity) && hit_distance < 2.5f)
                {
                    clear = false;
                    break;
                }
            }
            if (!clear)
            {
                continue;
            }

            position = candidate;
            rotation = Quaternion::FromLookRotation(direction);
            return true;
        }

        SP_LOG_WARNING("Traffic spawn search exhausted for car %u", index);
        return false;
    }

    bool Traffic::SampleGround(const Vector3& position, Vector3& ground_position) const
    {
        const float height = std::max(position.y, m_bounds_max.y) + 10.0f;
        const Vector3 origin(position.x, height, position.z);
        const float distance = height - m_bounds_min.y + 10.0f;
        if (!PhysicsWorld::RaycastStatic(origin, Vector3::Down, distance, ground_position))
        {
            return false;
        }
        return ground_position.y >= m_bounds_min.y && ground_position.y <= m_bounds_max.y;
    }

    bool Traffic::IsInsideBounds(const Vector3& position, float margin) const
    {
        return position.x >= m_bounds_min.x + margin && position.x <= m_bounds_max.x - margin && position.z >= m_bounds_min.z + margin && position.z <= m_bounds_max.z - margin;
    }

    uint64_t Traffic::GetVisitKey(const Vector3& position) const
    {
        const int32_t x = static_cast<int32_t>(floorf((position.x - m_bounds_min.x) / visit_cell_size));
        const int32_t z = static_cast<int32_t>(floorf((position.z - m_bounds_min.z) / visit_cell_size));
        return (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) | static_cast<uint32_t>(z);
    }

    float Traffic::GetNovelty(const Driver& driver, const Vector3& position) const
    {
        const auto it = driver.visits.find(GetVisitKey(position));
        return it == driver.visits.end() ? 1.0f : 1.0f / (1.0f + static_cast<float>(it->second));
    }

    void Traffic::Save(pugi::xml_node& node)
    {
        node.append_attribute("follow_roads") = m_follow_roads;
        node.append_attribute("car_count") = m_car_count;
        node.append_attribute("car_file") = m_car_file.c_str();
        node.append_attribute("car_prefab") = m_car_prefab.c_str();
        node.append_attribute("bounds_min_x") = m_bounds_min.x;
        node.append_attribute("bounds_min_y") = m_bounds_min.y;
        node.append_attribute("bounds_min_z") = m_bounds_min.z;
        node.append_attribute("bounds_max_x") = m_bounds_max.x;
        node.append_attribute("bounds_max_y") = m_bounds_max.y;
        node.append_attribute("bounds_max_z") = m_bounds_max.z;
        node.append_attribute("simulation_frequency") = m_simulation_frequency;
        node.append_attribute("physics_radius") = m_physics_radius;
        node.append_attribute("physics_exit_radius") = m_physics_exit_radius;
    }

    void Traffic::Load(pugi::xml_node& node)
    {
        m_follow_roads = node.attribute("follow_roads").as_bool(false);
        m_car_count = node.attribute("car_count").as_uint(m_car_count);
        m_car_file = node.attribute("car_file").as_string(m_car_file.c_str());
        m_car_prefab = node.attribute("car_prefab").as_string(m_car_prefab.c_str());
        m_bounds_min.x = node.attribute("bounds_min_x").as_float(m_bounds_min.x);
        m_bounds_min.y = node.attribute("bounds_min_y").as_float(m_bounds_min.y);
        m_bounds_min.z = node.attribute("bounds_min_z").as_float(m_bounds_min.z);
        m_bounds_max.x = node.attribute("bounds_max_x").as_float(m_bounds_max.x);
        m_bounds_max.y = node.attribute("bounds_max_y").as_float(m_bounds_max.y);
        m_bounds_max.z = node.attribute("bounds_max_z").as_float(m_bounds_max.z);
        m_simulation_frequency = std::clamp(node.attribute("simulation_frequency").as_float(m_simulation_frequency), 20.0f, 100.0f);
        m_physics_radius = std::clamp(node.attribute("physics_radius").as_float(m_physics_radius), 20.0f, 300.0f);
        m_physics_exit_radius = std::clamp(node.attribute("physics_exit_radius").as_float(m_physics_exit_radius), m_physics_radius + 5.0f, 350.0f);
        m_car_count = std::min(m_car_count, 64u);

        // The companion script runs after deserialization, before scene preparation.
        // Start preloading as soon as it has had a chance to configure the fleet.
        if (m_car_file.empty() && m_car_prefab.empty() && World::IsDeferringScriptInit())
        {
            World::AddDeferredScriptInit(2, [id = GetEntity()->GetObjectId()]()
            {
                if (Entity* owner = World::GetEntityById(id))
                    if (Traffic* traffic = owner->GetComponent<Traffic>())
                        traffic->BeginSpawn();
            });
        }
        else
        {
            BeginSpawn();
        }
    }
}
