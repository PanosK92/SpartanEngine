/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once
#include "car_physics_types.h"
#include "car_presets.h"
#include "car_water.h"
#include "../math/vector3.h"
#include "../math/quaternion.h"
#include <memory>
#include <vector>
#include <cstdint>
namespace car { class Simulation; }
namespace spartan
{
    class Entity;
    class Car;

    struct SuspensionVisualInstance
    {
        uint64_t                    entity_id          = 0;
        car::suspension_visual_role role               = car::suspension_visual_role::member;
        int                         corner             = 0;
        int                         index              = 0;
        bool                        captured           = false;

        // Design pose in chassis-local space captured once when the body is attached
        math::Vector3               design_pos_chassis = math::Vector3::Zero;
        math::Quaternion            design_rot_chassis = math::Quaternion::Identity;

        // Rigid multibody actor offset: visual_pose_px = actor_pose_px * (offset_pos, offset_rot)
        math::Vector3               offset_pos         = math::Vector3::Zero;
        math::Quaternion            offset_rot         = math::Quaternion::Identity;
        math::Vector3               rest_scale         = math::Vector3::One;

        // Two-anchor segment data for coilover_spring & halfshaft (in chassis space at design pose)
        math::Vector3               anchor_a_chassis   = math::Vector3::Zero;
        math::Vector3               design_dir_chassis = math::Vector3::Up;
        math::Vector3               rest_pos_from_a    = math::Vector3::Zero;
        math::Quaternion            rest_rot_chassis   = math::Quaternion::Identity;
        float                       design_length      = 1.0f;
        int                         scale_axis         = 1;
    };
    // Specialized state lives with the car implementation; no PhysX handles are cloned.
    struct VehiclePhysicsState
    {
        VehiclePhysicsState();
        ~VehiclePhysicsState();
        // vehicle wheel entities and state
        Entity* wheel_entities[static_cast<int>(WheelIndex::Count)] = { nullptr, nullptr, nullptr, nullptr };
        Entity* wheel_calipers[static_cast<int>(WheelIndex::Count)] = {}; // optional axle-centered brake_caliper child
        float wheel_radius   = 0.35f; // wheel radius for spin calculation (default)
        math::Vector3 wheel_mesh_center_offsets[static_cast<int>(WheelIndex::Count)] = {};
        bool wheel_offsets_synced = false;  // flag to ensure wheel offsets are synced from entities once
        const void* wheel_ground_actors[static_cast<int>(WheelIndex::Count)] = {};
        uint8_t wheel_ground_surfaces[static_cast<int>(WheelIndex::Count)] = {};
        // where each tire last pressed into soft ground, map space, a stamp spans the step between
        math::Vector3 rut_previous[static_cast<int>(WheelIndex::Count)] = {};
        bool rut_previous_valid[static_cast<int>(WheelIndex::Count)] = {};
        // the sea against the hull, its buoyancy, drag, flooding and wake
        CarWaterState water;
        bool vehicle_simulation_active = true;
        bool vehicle_distance_paused = false;
        bool vehicle_entity_paused = false;
        bool vehicle_brake_reverse_enabled = true;
        bool vehicle_full_steering_lock = false;
        bool vehicle_road_surface = false;
        math::Vector3 vehicle_road_position = math::Vector3::Zero;
        math::Vector3 vehicle_road_tangent = math::Vector3::Forward;
        math::Vector3 vehicle_road_normal = math::Vector3::Up;
        VehicleSimMode vehicle_sim_mode = VehicleSimMode::Full;
        math::Vector3 cheap_wheel_local_pos[static_cast<int>(WheelIndex::Count)] = {};
        math::Quaternion cheap_wheel_local_rot[static_cast<int>(WheelIndex::Count)];
        bool cheap_wheel_rest_captured[static_cast<int>(WheelIndex::Count)] = {};
        float cheap_wheel_roll = 0.0f;
        float cheap_wheel_angular_speed = 0.0f;
        float cheap_steer_angle = 0.0f;

        // vehicle chassis entity and suspension state
        Entity* chassis_entity          = nullptr;
        std::vector<Entity*> chassis_entities_to_exclude;
        math::Vector3 chassis_base_pos  = math::Vector3::Zero; // base local position of chassis
        float chassis_suspension_offset = 0.0f;                // current suspension offset (smoothed)

        math::Vector3 vehicle_physics_position = math::Vector3::Zero;
        math::Quaternion vehicle_physics_rotation;
        math::Vector3 vehicle_render_position = math::Vector3::Zero;
        math::Quaternion vehicle_render_rotation;

        // car owner (ticked automatically through entity system)
        class Car* car = nullptr;
        std::unique_ptr<car::Simulation> vehicle_simulation;
        float vehicle_simulation_interval = 0.0f;
        float vehicle_simulation_accumulator = 0.0f;

        std::unique_ptr<TireVisualState> tire_visuals[4];
        std::unique_ptr<TireVisualState> prepared_tires[4];
        std::vector<SuspensionVisualInstance> suspension_visuals;
    };
}
