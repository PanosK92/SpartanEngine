/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../../world/components/Component.h"
#include "../../math/Vector3.h"
#include "../../math/Quaternion.h"
#include "../../world/RoadTraffic.h"
#include "../../world/RoadPopulation.h"
#include "../../world/WorldSystems.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace spartan
{
    class Car;
    class Entity;
    class Physics;

    class Traffic : public Component
    {
    public:
        bool StartsEarly() const override { return true; }
        Traffic(Entity* entity);
        ~Traffic() override;

        bool PrepareWorld() override;
        void Start() override;
        void Stop() override;
        void Tick() override;
        void Save(pugi::xml_node& node) override;
        void Load(pugi::xml_node& node) override;

        const road_traffic::Network& GetRoadNetwork() const { return *m_road_network; }
        uint64_t GetRoadNetworkRevision() const { return m_road_network_revision; }
        const road_traffic::Path* GetRoadPath(const Car* car, float& progress) const;

    private:
        enum class RecoveryState
        {
            None,
            Brake,
            ReverseEscape,
            ForwardRealign,
            Cooldown
        };

        struct VehicleLimits
        {
            float mass = 1500.0f;
            float wheelbase = 2.7f;
            float half_width = 1.0f;
            float wheel_radius = 0.34f;
            float max_steer_angle = 0.6f;
            float lateral_acceleration = 8.0f;
            float acceleration = 3.0f;
            float braking = 8.0f;
            float drag_factor = 0.0f;
        };

        struct Telemetry
        {
            math::Vector3 velocity = math::Vector3::Zero;
            float speed = 0.0f;
            float forward_speed = 0.0f;
            float lateral_speed = 0.0f;
            float slip = 0.0f;
            float grip = 1.0f;
            float load_factor = 1.0f;
            float grounded_ratio = 1.0f;
            float acceleration = 0.0f;
            float drive_acceleration = 1.0f;
            float response_factor = 1.0f;
            bool abs_active = false;
            bool tc_active = false;
        };

        struct Trajectory
        {
            float steering = 0.0f;
            float curvature = 0.0f;
            float clearance = 0.0f;
            float target_speed = 0.0f;
            float stopping_distance = 0.0f;
            float score = -1000000.0f;
            uint32_t point_count = 0;
            std::array<math::Vector3, 17> points;
            std::array<float, 17> speed_profile;
            bool blocked = false;
            bool traversable = false;
        };

        struct Driver
        {
            Car* car = nullptr;
            Entity* entity = nullptr;
            Physics* physics = nullptr;
            uint32_t collision_group = 0;
            VehicleLimits limits;
            Telemetry telemetry;
            Trajectory plan;
            float cruise_speed = 10.0f;
            float caution = 1.0f;
            float persistence = 1.0f;
            float exploration = 1.0f;
            float steering = 0.0f;
            float throttle = 0.0f;
            float brake = 0.0f;
            float decision_time = 0.0f;
            float blocked_time = 0.0f;
            float stalled_time = 0.0f;
            float recovery_time = 0.0f;
            float memory_time = 0.0f;
            float spline_time = 0.0f;
            float spline_duration = 0.0f;
            float spline_speed = 0.0f;
            float previous_speed = 0.0f;
            float transition_time = 0.0f;
            float physics_cooldown = 0.0f;
            float diagnostic_time = 0.0f;
            float diagnostic_interval = 0.0f;
            float recovery_steering = 0.0f;
            float recovery_heading = 0.0f;
            math::Vector3 last_position = math::Vector3::Zero;
            math::Vector3 recovery_origin = math::Vector3::Zero;
            math::Vector3 spline_start = math::Vector3::Zero;
            math::Vector3 spline_control_a = math::Vector3::Zero;
            math::Vector3 spline_control_b = math::Vector3::Zero;
            math::Vector3 spline_end = math::Vector3::Zero;
            RecoveryState recovery = RecoveryState::None;
            bool physics_active = true;
            bool plan_initialized = false;
            size_t road_edge = road_traffic::invalid;
            road_traffic::Path road_path;
            float road_elapsed = 0.0f;
            float road_progress = 0.0f;
            float road_offset = 0.0f;
            float approach_width = 0.0f;
            uint32_t route_random = 1;
            std::unordered_map<uint64_t, uint16_t> visits;
        };

        struct PreloadState
        {
            std::string car_path;
            std::vector<world_systems::TrafficVehicle> fleet;
            std::atomic<bool> cancelled = false;
            std::atomic<bool> completed = false;
            std::atomic<bool> succeeded = false;
        };

        void BeginSpawn();
        void BuildRoadNetwork();
        void UpdatePopulation(float delta_time);
        bool FindRoadSpawn(uint32_t index, Driver& driver, math::Vector3& position, math::Quaternion& rotation);
        struct RoadUser
        {
            math::Vector3 position;
            math::Vector3 velocity;
            math::Vector3 half_axis;
        };
        void UpdateRoadDriver(Driver& driver, float delta_time, const std::vector<RoadUser>& road_users);
        void SpawnNext();
        bool SpawnCar(uint32_t index);
        void InitializeLimits(Driver& driver);
        void UpdateTelemetry(Driver& driver, float delta_time);
        void PlanDriver(Driver& driver, float delta_time);
        void ControlDriver(Driver& driver, float delta_time);
        void UpdateRecovery(Driver& driver, float delta_time);
        void UpdateSplineDriver(Driver& driver, float delta_time);
        bool CreateSpline(Driver& driver);
        void SetPhysicsActive(Driver& driver, bool active);
        bool GetPlayerState(math::Vector3& position, math::Vector3& velocity) const;
        Trajectory EvaluateTrajectory(const Driver& driver, float steering, bool reverse = false) const;
        bool IsTrafficCorridorClear(const Driver& driver, const math::Vector3& start, const math::Vector3& end, float radius) const;
        bool FindSpawnPosition(uint32_t index, math::Vector3& position, math::Quaternion& rotation);
        bool SampleGround(const math::Vector3& position, math::Vector3& ground_position) const;
        bool IsInsideBounds(const math::Vector3& position, float margin) const;
        uint64_t GetVisitKey(const math::Vector3& position) const;
        float GetNovelty(const Driver& driver, const math::Vector3& position) const;

        std::vector<Driver> m_drivers;
        std::shared_ptr<const road_traffic::Network> m_road_network = std::make_shared<road_traffic::Network>();
        std::vector<std::vector<size_t>> m_junction_exits;
        uint64_t m_road_network_revision = 0;
        road_traffic::LocalPopulation m_population;
        float m_population_timer = 0.0f;
        float m_recycle_timer = 0.0f;
        bool m_follow_roads = false;
        math::Vector3 m_bounds_min = math::Vector3(-220.0f, -10.0f, -380.0f);
        math::Vector3 m_bounds_max = math::Vector3(380.0f, 80.0f, 260.0f);
        // Empty paths select the fleet supplied by the world's companion script.
        std::string m_car_file;
        std::string m_car_prefab;
        struct PartFit
        {
            std::string path; // below the car root
            math::Vector3 position;
            math::Quaternion rotation;
            math::Vector3 scale;
        };
        std::vector<PartFit> m_car_fit;
        uint32_t m_car_count = 20;
        float m_simulation_frequency = 50.0f;
        float m_physics_radius = 80.0f;
        float m_physics_exit_radius = 100.0f;
        uint32_t m_random_state = 0x6d2b79f5;
        uint32_t m_next_spawn_index = 0;
        std::string m_car_path;
        std::shared_ptr<PreloadState> m_preload_state;
    };
}
